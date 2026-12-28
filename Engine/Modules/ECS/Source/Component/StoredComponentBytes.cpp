#include "ECS/Component/StoredComponentBytes.h"

#include "Component/ComponentLayoutHistory.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/OwnedFieldTable.h"
#include "ECS/Component/SceneKeys.h"
#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

namespace GameEngine::ECS
{
namespace
{
// A layout that a type had until the change that started revision `ReplacedAt`.
struct PastLayout
{
    ComponentLayoutRevision ReplacedAt = 0;
    OwnedFieldTable Table;
    std::size_t Size = 0;
    std::vector<std::uint8_t> Defaults; // of the whole component; empty when the change did not know them
};

// The layout that the last change of a type gave it. The worlds store the type in it also while its module is not
// loaded, when no registry knows the layout.
struct NewestLayout
{
    std::vector<std::string> FieldNames; // Fields' Name views point into it
    std::vector<FieldInfo> Fields;
    std::vector<std::uint8_t> Defaults; // of the whole component
};

std::atomic<ComponentLayoutRevision>& LayoutRevision()
{
    static std::atomic<ComponentLayoutRevision> revision{0};
    return revision;
}

// Per type, oldest first.
FlatMap<ComponentTypeId, std::vector<std::unique_ptr<const PastLayout>>>& PastLayouts()
{
    static FlatMap<ComponentTypeId, std::vector<std::unique_ptr<const PastLayout>>> layouts;
    return layouts;
}

// One for each type that has a past layout.
FlatMap<ComponentTypeId, std::unique_ptr<const NewestLayout>>& NewestLayouts()
{
    static FlatMap<ComponentTypeId, std::unique_ptr<const NewestLayout>> layouts;
    return layouts;
}

// Copies `source` to `fields`, with names that `names` owns. Only the four members that the remap reads: the other
// views of a FieldInfo point into the module that leaves.
void CopyLayoutFields(const std::vector<FieldInfo>& source, std::vector<std::string>& names,
                      std::vector<FieldInfo>& fields)
{
    names.reserve(source.size()); // exact: the views below must not move
    fields.reserve(source.size());
    for (const FieldInfo& field : source)
        fields.push_back({names.emplace_back(field.Name), field.Offset, field.Size, field.Type});
}

// The layout `typeId` had at `revision`; null when it is the one it has now.
const PastLayout* FindPastLayout(ComponentTypeId typeId, ComponentLayoutRevision revision)
{
    const auto* layouts = PastLayouts().Find(typeId);
    if (!layouts)
        return nullptr;
    const auto it = std::find_if(layouts->begin(), layouts->end(),
                                 [revision](const auto& layout) { return layout->ReplacedAt > revision; });
    return it != layouts->end() ? it->get() : nullptr;
}

// The sum makes the order of the field table no part of the layout, as in LayoutsDiffer. SplitMix64 mixes each
// field first: plain FNV sums are equal when two fields swap their offsets.
ComponentLayoutFingerprint Fingerprint(std::span<const FieldInfo> fields, std::size_t size)
{
    std::uint64_t sum = 0;
    for (const FieldInfo& field : fields)
    {
        std::uint64_t hash = Hashing::Fnv1a64(field.Name);
        hash = Hashing::Fnv1a64Value(hash, field.Offset);
        hash = Hashing::Fnv1a64Value(hash, field.Size);
        sum += Hashing::SplitMix64(Hashing::Fnv1a64Value(hash, field.Type));
    }
    return Hashing::Fnv1a64Value(sum, std::uint64_t{size});
}

std::size_t CurrentSize(ComponentTypeId typeId)
{
    const IComponentHandler* handler = ComponentRegistry::GetHandler(typeId);
    return handler ? handler->GetComponentSize() : 0;
}

// The name for a log line. A type whose module is not loaded has the name of its last registration.
std::string NameForLog(ComponentTypeId typeId)
{
    const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(typeId);
    if (!info)
        info = ComponentRegistry::GetPurgedComponentInfo(typeId);
    return info ? info->Name : std::to_string(typeId);
}

bool IsNamed(const StoredRestoreLog& log, ComponentTypeId typeId)
{
    return std::find(log.NamedTypes.begin(), log.NamedTypes.end(), typeId) != log.NamedTypes.end();
}

// Names the fields of `past` that no move of `carried` reads, once for each type of a restore. `isLive` is true when
// the other fields have the values of the live component.
void WarnOfDroppedFields(ComponentTypeId typeId, const PastLayout& past, std::span<const FieldByteMove> carried,
                         bool isLive, StoredRestoreLog& log)
{
    if (IsNamed(log, typeId) || (log.KeepsValuesInScene && !past.Table.Fields.empty()))
        return;
    if (past.Table.Fields.empty())
    {
        // A struct without members has one byte and no value to lose.
        if (past.Size <= 1)
            return;
        log.NamedTypes.push_back(typeId);
        Logger::Log::Warning("[ECS] Component '{}' was restored with its defaults: a reload changed its layout, and the "
                             "stored bytes have no field names. Reflect its fields to keep its values at such a change.",
                             NameForLog(typeId));
        return;
    }
    std::vector<std::string> dropped;
    for (const FieldInfo& field : past.Table.Fields)
        if (std::none_of(carried.begin(), carried.end(),
                         [&field](const FieldByteMove& move) { return move.SrcOffset == field.Offset; }))
            dropped.push_back("'" + std::string(field.Name) + "'");
    if (dropped.empty())
        return;
    log.NamedTypes.push_back(typeId);
    Logger::Log::Warning("[ECS] Component '{}' was restored without the stored value of {}: the value has no field to "
                         "go to, because a reload removed the field or changed its type or size. A changed field keeps "
                         "its {}.",
                         NameForLog(typeId), Join(dropped, ", "), isLive ? "present value" : "default");
}

// The layout in which the worlds store `typeId` while its module is not loaded; null while it is loaded. `typeId` has a
// past layout.
const NewestLayout* LayoutWithoutModule(ComponentTypeId typeId)
{
    return ComponentRegistry::GetHandler(typeId) ? nullptr : NewestLayouts().Find(typeId)->get();
}

std::vector<FieldInfo> CurrentFields(ComponentTypeId typeId, const NewestLayout* withoutModule)
{
    const std::span<const FieldInfo> fields = withoutModule ? std::span<const FieldInfo>(withoutModule->Fields)
                                                            : ComponentFieldRegistry::Get(typeId);
    return {fields.begin(), fields.end()};
}

bool MapToCurrentLayout(ComponentTypeId typeId, const PastLayout& past, std::span<const std::uint8_t>& bytes,
                        std::vector<std::uint8_t>& remapped, StoredRestoreLog* log,
                        std::span<const std::uint8_t> live)
{
    const NewestLayout* newest = LayoutWithoutModule(typeId);
    const std::vector<FieldInfo> fields = CurrentFields(typeId, newest);
    const std::size_t size = newest ? newest->Defaults.size() : CurrentSize(typeId);
    if (!LayoutsDiffer(past.Table.Fields, past.Size, fields, size))
        return true;
    if (!live.empty())
        remapped.assign(live.begin(), live.end());
    else if (newest)
        remapped = newest->Defaults;
    else if (!ComponentFactory::GetDefaultBytes(typeId, remapped))
        remapped.clear();
    if (bytes.size() != past.Size || remapped.size() != size)
    {
        remapped.clear();
        Logger::Log::Warning("[ECS] Stored values of component '{}' were not restored: its layout changed, and the "
                             "stored bytes do not have the size of their layout or the type has no default values now.",
                             NameForLog(typeId));
        return false;
    }
    const std::vector<FieldByteMove> moves = BuildFieldRemap(past.Table.Fields, fields);
    for (const FieldByteMove& move : moves)
        std::memcpy(remapped.data() + move.DstOffset, bytes.data() + move.SrcOffset, move.Size);
    bytes = remapped;
    if (log)
        WarnOfDroppedFields(typeId, past, moves, !live.empty(), *log);
    return true;
}
} // namespace

ComponentLayoutRevision CurrentLayoutRevision()
{
    return LayoutRevision().load(std::memory_order_acquire);
}

void ComponentLayoutHistory::Record(const ComponentLayoutChange& change)
{
    auto past = std::make_unique<PastLayout>(PastLayout{CurrentLayoutRevision() + 1,
                                                        OwnedFieldTable(change.OldFields, change.OldStructs),
                                                        change.OldSize, change.OldDefaults});

    auto newest = std::make_unique<NewestLayout>();
    CopyLayoutFields(change.NewFields, newest->FieldNames, newest->Fields);
    newest->Defaults = change.NewDefaults;
    NewestLayouts().InsertOrAssign(change.Id, std::move(newest));

    auto& layouts = PastLayouts();
    if (!layouts.Contains(change.Id))
        layouts.InsertOrAssign(change.Id, {});
    layouts.Find(change.Id)->push_back(std::move(past));
    LayoutRevision().fetch_add(1, std::memory_order_release);
}

bool StoredBytesInCurrentLayout(ComponentTypeId typeId, ComponentLayoutRevision revision,
                                std::span<const std::uint8_t>& bytes, std::vector<std::uint8_t>& remapped,
                                StoredRestoreLog* log, std::span<const std::uint8_t> live)
{
    remapped.clear();
    if (revision == CurrentLayoutRevision())
        return true;
    const PastLayout* past = FindPastLayout(typeId, revision);
    return !past || MapToCurrentLayout(typeId, *past, bytes, remapped, log, live);
}

std::optional<ComponentLayoutChange> LayoutChangeSince(ComponentTypeId typeId, ComponentLayoutRevision revision)
{
    const PastLayout* past = FindPastLayout(typeId, revision);
    if (!past)
        return std::nullopt;
    ComponentLayoutChange change;
    change.Id = typeId;
    change.OldFields = past->Table.Fields;
    change.OldSize = past->Size;
    change.OldStructs = past->Table.Structs;
    change.OldDefaults = past->Defaults;
    const NewestLayout* newest = LayoutWithoutModule(typeId);
    change.NewFields = CurrentFields(typeId, newest);
    if (newest)
        change.NewDefaults = newest->Defaults;
    else
        (void)ComponentFactory::GetDefaultBytes(typeId, change.NewDefaults);
    change.NewSize = change.NewDefaults.size();
    return change;
}

ComponentLayoutFingerprint LayoutFingerprint(ComponentTypeId typeId)
{
    return Fingerprint(ComponentFieldRegistry::Get(typeId), CurrentSize(typeId));
}

std::optional<KnownComponentLayout> FindKnownLayout(ComponentTypeId typeId, ComponentLayoutFingerprint fingerprint)
{
    if (fingerprint == LayoutFingerprint(typeId))
        return KnownComponentLayout{CurrentLayoutRevision(), CurrentSize(typeId)};
    if (const auto* layouts = PastLayouts().Find(typeId))
        for (const auto& layout : *layouts)
            if (Fingerprint(layout->Table.Fields, layout->Size) == fingerprint)
                return KnownComponentLayout{layout->ReplacedAt - 1, layout->Size};
    return std::nullopt;
}

bool ApplyStoredComponentBytes(World& world, EntityHandle entity, ComponentTypeId typeId,
                               ComponentLayoutRevision revision, const std::vector<std::uint8_t>& stored,
                               StoredRestoreLog& log)
{
    std::span<const std::uint8_t> bytes(stored);
    std::vector<std::uint8_t> remapped;
    std::vector<std::uint8_t> live;
    if (FindPastLayout(typeId, revision))
        (void)world.CaptureComponentBytes(entity, typeId, live);
    if (!StoredBytesInCurrentLayout(typeId, revision, bytes, remapped, &log, live))
        return false;
    if (world.ApplyComponentBytesImmediate(entity, typeId, remapped.empty() ? stored : remapped))
        return true;
    if (!ComponentRegistry::GetHandler(typeId) && !IsNamed(log, typeId))
    {
        log.NamedTypes.push_back(typeId);
        Logger::Log::Warning("[ECS] Stored values of component '{}' were not restored: its module is not loaded. Load "
                             "the module, then restore again.",
                             NameForLog(typeId));
    }
    return false;
}

std::vector<PreservedField> CaptureKeptLines(const World& world, EntityHandle entity, ComponentTypeId typeId)
{
    std::vector<PreservedField> captured;
    const UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    const std::vector<PreservedField>* lines = store ? store->FieldsFor(entity) : nullptr;
    if (!lines)
        return captured;
    for (const PreservedField& line : *lines)
    {
        if (line.TypeId != typeId)
            continue;
        captured.push_back(line);
        captured.back().WasReplaced = IsPreservedFieldSuperseded(world, entity, line);
    }
    return captured;
}

bool EndReplacedLines(World& world, EntityHandle entity, ComponentTypeId typeId)
{
    bool isAnyDropped = false;
    for (const PreservedField& line : CaptureKeptLines(world, entity, typeId))
        if (line.WasReplaced)
            isAnyDropped |= world.GetUnresolvedComponents().DiscardField(entity, typeId, line.Field);
    return isAnyDropped;
}

void RestoreKeptLine(World& world, EntityHandle entity, ComponentLayoutRevision revision, PreservedField line)
{
    if (world.IsValid(entity) && !world.HasComponent(entity, line.TypeId))
        return;
    if (const PastLayout* past = line.AwaitsField ? nullptr : FindPastLayout(line.TypeId, revision))
    {
        const FieldInfo* const field = FieldOfSceneKey(line.Field, past->Table.Fields, past->Table.Structs);
        const std::vector<FieldInfo> current = CurrentFields(line.TypeId, LayoutWithoutModule(line.TypeId));
        // A schema of its own can write a line that no field of the table has: it does not depend on the table.
        if (field && std::none_of(current.begin(), current.end(),
                                  [field](const FieldInfo& next) { return CarriesBytes(*field, next); }))
        {
            if (line.WasReplaced)
                return;
            // Scene::KeepStoredValues reads what is left of the fallback: the bytes of the field, or the text of a line
            // that has the bytes of the whole component.
            if (line.FieldSize == 0)
                line.FallbackBytes.clear();
            line.AwaitsField = true;
            line.FieldSize = 0;
        }
    }
    line.WasReplaced = false; // while the field is there, a comparison with its bytes gives the answer
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    (void)store.DiscardField(entity, line.TypeId, line.Field);
    store.AddField(entity, std::move(line));
}
} // namespace GameEngine::ECS
