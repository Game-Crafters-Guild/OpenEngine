#include "Scene/ComponentLayoutMigration.h"

#include "Components/HierarchyQueries.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/SceneKeys.h"
#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideRecords.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
namespace
{
// The fields of the old layout whose bytes the new one does not take.
std::vector<const ECS::FieldInfo*> LeavingFields(const ECS::ComponentLayoutChange& change)
{
    std::vector<const ECS::FieldInfo*> leaving;
    for (const ECS::FieldInfo& field : change.OldFields)
    {
        if (std::none_of(change.NewFields.begin(), change.NewFields.end(),
                         [&field](const ECS::FieldInfo& next) { return ECS::CarriesBytes(field, next); }))
            leaving.push_back(&field);
    }
    return leaving;
}

bool HasEntityField(const std::vector<ECS::FieldInfo>& fields)
{
    return std::any_of(fields.begin(), fields.end(),
                       [](const ECS::FieldInfo& field) { return field.Type == ECS::FieldTypeId::EntityHandle; });
}

// Whether no write has changed `field`, which `line` belongs to, since the load that could not read the line. `bytes`
// are those of the whole component, and `written` is the line that a save writes for the field, or null.
bool StandsIn(const ECS::PreservedField& line, const ECS::FieldInfo& field, const std::vector<std::uint8_t>& bytes,
              const FieldLine* written)
{
    // A write to another field changes the bytes of the component, and not the text of this one.
    if (line.FieldSize == 0)
        return line.FallbackBytes == bytes || (written && written->Value == line.FallbackText);
    return field.Offset + line.FallbackBytes.size() <= bytes.size() &&
           std::equal(line.FallbackBytes.begin(), line.FallbackBytes.end(), bytes.begin() + field.Offset);
}

// The bytes of `field` in those of a whole component.
std::vector<std::uint8_t> FieldBytes(std::span<const std::uint8_t> component, const ECS::FieldInfo& field)
{
    const auto bytes = component.subspan(field.Offset, field.Size);
    return {bytes.begin(), bytes.end()};
}

// The value of the line `key` of `lines`; empty when there is none.
std::string ValueOf(std::span<const FieldLine> lines, std::string_view key)
{
    const auto found = std::find_if(lines.begin(), lines.end(),
                                    [key](const FieldLine& line) { return EqualsIgnoreCase(line.Key, key); });
    return found != lines.end() ? found->Value : std::string();
}

// Whether the bytes of `field`, one of change.OldFields, can name an entity: they have no meaning in another world.
bool NamesAnEntity(const ECS::ComponentLayoutChange& change, const ECS::FieldInfo& field)
{
    // An array element can hold an array of another struct.
    return field.Type == ECS::FieldTypeId::EntityHandle ||
           (field.ElementStruct != 0 &&
            std::any_of(change.OldStructs.begin(), change.OldStructs.end(),
                        [](const ECS::StructTable& table) { return HasEntityField(table.Fields); }));
}

// `fields` can name a field more than once.
void WarnOfLostValues(std::string_view component, std::vector<std::string> fields)
{
    std::sort(fields.begin(), fields.end());
    fields.erase(std::unique(fields.begin(), fields.end()), fields.end());
    Logger::Log::Warning("Scene: '{}' was left without the stored value of '{}': a reload took the field away or "
                         "changed its type or size, and no scene line can keep the value. The scene file has the value "
                         "of the last save until you save again.",
                         component, Join(fields, "', '"));
}

// Keeps the values of the leaving fields of one component in one world, as lines.
class LeavingValueKeeper
{
  public:
    LeavingValueKeeper(ECS::World& world, const ECS::ComponentLayoutChange& change, std::string_view component,
                       std::vector<const ECS::FieldInfo*> leaving);

    // At a reload, while every world has the old layout: keeps the values of each entity. Returns their number.
    std::size_t Keep();
    // After a restore of `stored`, which has the old layout and the type of the change: puts the stored values in the
    // place of the present lines. True when a component has one of the fields with another type or size.
    bool KeepStored(std::span<const ECS::StoredComponent> stored);

  private:
    // The entity of the prefab that a member of an instance comes from.
    struct TemplatePart
    {
        ECS::EntityHandle Entity; // in the library's world
        const PrefabTemplate* Prefab = nullptr;
        const PrefabInstanceMembers* Instance = nullptr; // null when the prefab has no value for the member
        std::size_t Index = 0;                           // of the member in *Instance
    };
    struct PlacedInstance
    {
        const PrefabTemplate* Prefab = nullptr;
        PrefabInstanceMembers Members;
    };

    std::vector<ECS::EntityHandle> FindHolders() const;
    void ReadIdsOfNextSave();
    TemplatePart FindTemplatePart(ECS::EntityHandle entity);
    void CollectValueOf(ECS::EntityHandle entity, const ECS::FieldInfo& field, const TemplatePart& part);
    std::vector<FieldLine> LinesOf(const ECS::World& world, ECS::EntityHandle entity, const ECS::FieldInfo& field,
                                   const SceneWriteContext& context);
    const ECS::FieldInfo* LeavingFieldOf(const ECS::PreservedField& line) const;
    std::vector<FieldLine> WriteLines(const ECS::FieldInfo& field, std::span<const std::uint8_t> bytes,
                                      bool everyField);
    ECS::PreservedField AwaitedLine(FieldLine line, std::string writtenText);
    bool LeavesItsInstance(ECS::EntityHandle entity, const ECS::FieldInfo& link) const;
    void DropLinesOfThePrefab(ECS::EntityHandle entity, const ECS::FieldInfo& field, const TemplatePart& part,
                              std::vector<FieldLine>& lines);
    void DropLinesOfAnotherField(const ECS::FieldInfo& field, std::vector<FieldLine>& lines);
    std::vector<ECS::PreservedField> PresentLinesOf(ECS::EntityHandle entity, const ECS::FieldInfo& field) const;
    void KeepStoredField(ECS::EntityHandle entity, const ECS::FieldInfo& field, const TemplatePart& part);
    bool ResetFieldOfAnotherType(ECS::EntityHandle entity, const ECS::FieldInfo& field, const TemplatePart& part);
    std::size_t StoreKeptLines();
    void DropUnreadLeavingLines(ECS::World& world) const;
    void PinIdsOfNamedEntities();

    ECS::World& m_World;
    const ECS::ComponentLayoutChange& m_Change;
    std::string m_Component; // as a scene line names it
    std::vector<const ECS::FieldInfo*> m_Leaving;
    PrefabLibrary* m_Library = nullptr;
    std::optional<AssetManagerSceneResolver> m_Resolver;
    SceneWriteContext m_Context;         // of a save of m_World
    SceneWriteContext m_TemplateContext; // of the text of a template, to compare with that of a member
    // The ids of the next save, both ways. Empty when no leaving field names an entity.
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> m_Ids;
    std::unordered_map<std::string, ECS::EntityHandle> m_EntityById;
    SceneReadContext m_IdScope; // of m_EntityById
    Components::ParentRelationIndex m_ParentIndex;
    FastHashMap<ECS::EntityHandle, PlacedInstance, ECS::EntityHandleHash> m_Instances; // by root
    // For each member of m_Instances, its index there.
    FastHashMap<ECS::EntityHandle, std::size_t, ECS::EntityHandleHash> m_IndexByMember;
    std::vector<std::uint8_t> m_Bytes; // of the component in hand
    std::vector<std::pair<ECS::EntityHandle, ECS::PreservedField>> m_Kept;
    std::vector<std::string> m_LostFields; // of values that no line can keep
};

LeavingValueKeeper::LeavingValueKeeper(ECS::World& world, const ECS::ComponentLayoutChange& change,
                                       std::string_view component, std::vector<const ECS::FieldInfo*> leaving)
    : m_World(world)
    , m_Change(change)
    , m_Component(component)
    , m_Leaving(std::move(leaving))
    // No driven fields: a lister can read a component whose bytes still have the old layout.
    , m_Context(SceneWriteContext::WithoutWorld())
    , m_TemplateContext(SceneWriteContext::WithoutWorld())
{
    EngineCore& engine = EngineCore::GetInstance();
    m_Library = engine.TryGetPrefabLibrary();
    // A host of the scripting ABI can have no assets.
    if (AssetManager* assets = engine.TryGetAssetManager())
    {
        m_Resolver.emplace(*assets, engine.GetResolvedAssetRoot(), AssetManagerSceneResolver::UnknownFile::AssignGuid);
        m_Context.Resolver = &*m_Resolver;
        m_Context.AssetRoot = m_Resolver->GetAssetRoot();
    }
    m_Context.EntityTagById = &m_Ids;
    m_Context.Unresolved = world.TryGetUnresolvedComponents();
    // Both take the paths of missing assets from `world`, so two references are equal when their GUIDs are.
    m_TemplateContext = m_Context;
    m_TemplateContext.WriteEveryField = true;
}

std::vector<ECS::EntityHandle> LeavingValueKeeper::FindHolders() const
{
    std::vector<ECS::EntityHandle> holders;
    for (const ECS::Archetype* archetype : m_World.GetAllArchetypes())
    {
        if (!archetype || !archetype->GetSignature().Contains(m_Change.Id))
            continue;
        const std::vector<ECS::EntityHandle> entities = archetype->CollectEntities();
        holders.insert(holders.end(), entities.begin(), entities.end());
    }
    return holders;
}

void LeavingValueKeeper::ReadIdsOfNextSave()
{
    if (!HasEntityField(m_Change.OldFields) &&
        std::none_of(m_Change.OldStructs.begin(), m_Change.OldStructs.end(),
                     [](const ECS::StructTable& table) { return HasEntityField(table.Fields); }))
        return;
    m_Ids = IdsOfNextSave(m_World);
    for (const auto& [entity, id] : m_Ids)
        m_EntityById.emplace(id, entity);
    m_IdScope.EntityIdMap = &m_EntityById;
    m_IdScope.TargetWorld = &m_World;
}

LeavingValueKeeper::TemplatePart LeavingValueKeeper::FindTemplatePart(ECS::EntityHandle entity)
{
    const ECS::EntityHandle root = m_Library ? FindOutermostRoot(m_World, entity) : ECS::EntityHandle{};
    if (!root.IsValid())
        return {};
    auto instance = m_Instances.find(root);
    if (instance == m_Instances.end())
    {
        const auto* marker = m_World.GetComponent<Components::PrefabInstance>(root);
        PlacedInstance placed{m_Library->FindByGuid(marker->Source), {}};
        if (placed.Prefab)
            placed.Members = FindPrefabInstanceMembers(m_World, root, *placed.Prefab, m_ParentIndex);
        for (std::size_t index = 0; index < placed.Members.Entities.size(); ++index)
            m_IndexByMember[placed.Members.Entities[index].Entity] = index;
        instance = m_Instances.emplace(root, std::move(placed)).first;
    }
    const auto index = m_IndexByMember.find(entity);
    if (index == m_IndexByMember.end())
        return {};
    const PrefabInstanceMembers& members = instance->second.Members;
    const ECS::EntityHandle source = members.TemplateEntities[index->second];
    if (!source.IsValid() || !m_Library->GetWorld().HasComponent(source, m_Change.Id))
        return {};
    return {source, instance->second.Prefab, &members, index->second};
}

// The leaving field that `line`, which the last load could not read, belongs to; null when it is of another field.
const ECS::FieldInfo* LeavingValueKeeper::LeavingFieldOf(const ECS::PreservedField& line) const
{
    if (line.TypeId != m_Change.Id || line.AwaitsField)
        return nullptr;
    const auto found = std::find(m_Leaving.begin(), m_Leaving.end(),
                                 ECS::FieldOfSceneKey(line.Field, m_Change.OldFields, m_Change.OldStructs));
    return found == m_Leaving.end() ? nullptr : *found;
}

// The lines that a save before the reload writes for the leaving `field` of `entity`: a line that the load could not
// read has its authored text.
std::vector<FieldLine> LeavingValueKeeper::LinesOf(const ECS::World& world, ECS::EntityHandle entity,
                                                   const ECS::FieldInfo& field, const SceneWriteContext& context)
{
    std::vector<FieldLine> lines;
    if (!world.CaptureStoredBytes(entity, m_Change.Id, m_Bytes) || m_Bytes.size() != m_Change.OldSize)
        return lines;
    WriteReplacedFieldLines(m_Change, m_Component, field, m_Bytes, context, lines);
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    const std::vector<ECS::PreservedField>* unread = store ? store->FieldsFor(entity) : nullptr;
    if (!unread)
        return lines;
    for (const ECS::PreservedField& line : *unread)
    {
        if (LeavingFieldOf(line) != &field)
            continue;
        const auto found = std::find_if(lines.begin(), lines.end(), [&line](const FieldLine& candidate)
                                        { return EqualsIgnoreCase(candidate.Key, line.Field); });
        FieldLine* written = found != lines.end() ? &*found : nullptr;
        const std::optional<std::string> text = KeptTextForSave(world, context, line);
        if (!text || !StandsIn(line, field, m_Bytes, written))
            continue;
        if (written)
            written->Value = *text;
        else
            lines.push_back({line.Field, *text});
    }
    return lines;
}

// Adds the lines that `entity` keeps for the leaving `field` to m_Kept. A member of an instance keeps its overrides
// only, each with a record.
void LeavingValueKeeper::CollectValueOf(ECS::EntityHandle entity, const ECS::FieldInfo& field,
                                        const TemplatePart& part)
{
    // A field that the instance clears must differ from the prefab's.
    m_Context.WriteEveryField = part.Instance != nullptr;
    std::vector<FieldLine> lines = LinesOf(m_World, entity, field, m_Context);
    if (lines.empty())
        return;
    const std::vector<FieldLine> written = WriteLines(field, m_Bytes, m_Context.WriteEveryField);
    PrefabOverrideRecords& records = PrefabOverrideRecords::Get();
    if (part.Instance)
    {
        m_TemplateContext.EntityTagById = &part.Instance->TemplateTags;
        const std::vector<FieldLine> prefabLines =
            LinesOf(m_Library->GetWorld(), part.Entity, field, m_TemplateContext);
        const std::vector<std::string> recorded = records.Find(m_World, entity);
        std::erase_if(lines,
                      [&](const FieldLine& line)
                      {
                          return std::find(prefabLines.begin(), prefabLines.end(), line) != prefabLines.end() &&
                                 !PrefabOverrideRecords::HoldsLine(recorded, m_Component + "." + line.Key);
                      });
    }
    DropLinesOfAnotherField(field, lines);
    for (FieldLine& line : lines)
    {
        if (part.Instance)
            records.Record(m_World, entity, m_Component, line.Key);
        std::string writtenText = ValueOf(written, line.Key);
        m_Kept.emplace_back(entity, AwaitedLine(std::move(line), std::move(writtenText)));
    }
}

std::vector<FieldLine> LeavingValueKeeper::WriteLines(const ECS::FieldInfo& field, std::span<const std::uint8_t> bytes,
                                                      bool everyField)
{
    m_Context.WriteEveryField = everyField;
    std::vector<FieldLine> lines;
    WriteReplacedFieldLines(m_Change, m_Component, field, bytes, m_Context, lines);
    return lines;
}

// `line` as the world keeps it until the field is back. `writtenText` is what a save writes for the bytes of the field.
ECS::PreservedField LeavingValueKeeper::AwaitedLine(FieldLine line, std::string writtenText)
{
    ECS::PreservedField kept;
    kept.Component = m_Component;
    kept.Field = std::move(line.Key);
    kept.RawText = std::move(line.Value);
    kept.TypeId = m_Change.Id;
    kept.AwaitsField = true;
    kept.FallbackText = std::move(writtenText);
    RecordNamedEntity(m_IdScope, kept.RawText, kept.NamedEntities);
    return kept;
}

// Whether `link`, a field of m_Bytes with one entity, names an entity outside of the prefab instance of `entity`.
bool LeavingValueKeeper::LeavesItsInstance(ECS::EntityHandle entity, const ECS::FieldInfo& link) const
{
    ECS::EntityHandle target;
    std::memcpy(&target, m_Bytes.data() + link.Offset, sizeof(target));
    return m_World.IsValid(target) && FindOutermostRoot(m_World, target) != FindOutermostRoot(m_World, entity);
}

// Drops from `lines`, those of the stored `field` of `entity`, each one that is no override: it has no record, and its
// prefab had the same line before the reload.
void LeavingValueKeeper::DropLinesOfThePrefab(ECS::EntityHandle entity, const ECS::FieldInfo& field,
                                              const TemplatePart& part, std::vector<FieldLine>& lines)
{
    const std::vector<std::string> recorded = PrefabOverrideRecords::Get().Find(m_World, entity);
    const auto isRecorded = [&](const FieldLine& line)
    { return PrefabOverrideRecords::HoldsLine(recorded, m_Component + "." + line.Key); };
    if (field.Type == ECS::FieldTypeId::EntityHandle && field.Size == sizeof(ECS::EntityHandle))
    {
        // A prefab names no entity outside of itself, and the link of the prefab comes back with it.
        if (!LeavesItsInstance(entity, field))
            std::erase_if(lines, [&](const FieldLine& line) { return !isRecorded(line); });
        return;
    }
    const std::vector<PrefabTemplate::ReplacedField>& replaced = part.Prefab->ReplacedFields;
    const auto old = std::find_if(replaced.begin(), replaced.end(),
                                  [&, &address = part.Instance->Addresses[part.Index]](
                                      const PrefabTemplate::ReplacedField& candidate)
                                  {
                                      return candidate.Component == m_Change.Id && candidate.Name == field.Name &&
                                             candidate.Address == address;
                                  });
    if (old == replaced.end() || old->Type != field.Type || old->Bytes.size() != field.Size ||
        NamesAnEntity(m_Change, field))
    {
        if (std::erase_if(lines, [&](const FieldLine& line) { return !isRecorded(line); }) > 0)
            m_LostFields.emplace_back(field.Name);
        return;
    }
    std::vector<std::uint8_t> bytes = m_Bytes;
    std::copy(old->Bytes.begin(), old->Bytes.end(), bytes.begin() + field.Offset);
    const std::vector<FieldLine> prefabLines = WriteLines(field, bytes, true);
    std::erase_if(lines,
                  [&](const FieldLine& line)
                  {
                      return std::find(prefabLines.begin(), prefabLines.end(), line) != prefabLines.end() &&
                             !isRecorded(line);
                  });
}

// Drops from `lines`, those of the leaving `field`, each one that a load gives to another field now, and remembers the
// loss. The line "Layer20.Mesh" of a Layer2 that is gone is for Layer[20]: it would replace the value there.
void LeavingValueKeeper::DropLinesOfAnotherField(const ECS::FieldInfo& field, std::vector<FieldLine>& lines)
{
    if (std::erase_if(lines, [&](const FieldLine& line)
                      { return ReadsAsAnotherField(m_Change.Id, line.Key, field.Name); }) > 0)
        m_LostFields.emplace_back(field.Name);
}

// The lines that `entity` has for `field`, which is gone or has another type.
std::vector<ECS::PreservedField> LeavingValueKeeper::PresentLinesOf(ECS::EntityHandle entity,
                                                                    const ECS::FieldInfo& field) const
{
    std::vector<ECS::PreservedField> lines;
    const ECS::UnresolvedComponentStore* store = m_World.TryGetUnresolvedComponents();
    if (const std::vector<ECS::PreservedField>* present = store ? store->FieldsFor(entity) : nullptr)
        std::copy_if(present->begin(), present->end(), std::back_inserter(lines),
                     [&](const ECS::PreservedField& line)
                     {
                         return line.TypeId == m_Change.Id &&
                                ECS::FieldOfSceneKey(line.Field, m_Change.OldFields, m_Change.OldStructs) == &field;
                     });
    return lines;
}

// Gives `entity` the lines of the value that m_Bytes, its stored component, has in `field`. A present line that stands
// for the same value stays, because its text can be one that no load could read.
void LeavingValueKeeper::KeepStoredField(ECS::EntityHandle entity, const ECS::FieldInfo& field,
                                         const TemplatePart& part)
{
    const std::vector<FieldLine> sceneLines = WriteLines(field, m_Bytes, false);
    std::vector<FieldLine> lines = part.Instance ? WriteLines(field, m_Bytes, true) : sceneLines;
    const std::vector<std::uint8_t> bytes = FieldBytes(m_Bytes, field);
    const std::vector<ECS::PreservedField> present = PresentLinesOf(entity, field);
    const std::size_t firstKept = m_Kept.size();
    for (ECS::PreservedField line : present)
    {
        std::string writtenText = ValueOf(lines, line.Field);
        const bool hasOldBytes = line.AwaitsField && !line.FallbackBytes.empty(); // ECS::RestoreKeptLine
        if (hasOldBytes ? line.FallbackBytes != bytes
                        : line.FallbackText != writtenText && line.FallbackText != ValueOf(sceneLines, line.Field))
            continue;
        if (ReadsAsAnotherField(m_Change.Id, line.Field, field.Name))
        {
            m_LostFields.emplace_back(field.Name);
            continue;
        }
        line.AwaitsField = true;
        line.FieldSize = 0;
        line.FallbackBytes.clear();
        line.FallbackText = std::move(writtenText);
        m_Kept.emplace_back(entity, std::move(line));
    }
    const auto isKept = [&](std::string_view key)
    {
        return std::any_of(m_Kept.begin() + static_cast<std::ptrdiff_t>(firstKept), m_Kept.end(),
                           [key](const auto& kept) { return EqualsIgnoreCase(kept.second.Field, key); });
    };
    if (part.Instance)
        DropLinesOfThePrefab(entity, field, part, lines);
    DropLinesOfAnotherField(field, lines);
    for (FieldLine& line : lines)
    {
        if (isKept(line.Key))
            continue;
        if (part.Instance)
            PrefabOverrideRecords::Get().Record(m_World, entity, m_Component, line.Key);
        std::string writtenText = line.Value;
        m_Kept.emplace_back(entity, AwaitedLine(std::move(line), std::move(writtenText)));
    }
    // A line that waits and is kept again gets its new text at its place in the file (KeepAwaitedField).
    for (const ECS::PreservedField& line : present)
    {
        if (!line.AwaitsField || !isKept(line.Field))
            (void)m_World.GetUnresolvedComponents().DiscardField(entity, line.TypeId, line.Field);
    }
}

// When the component of `entity` has the leaving `field` with another type, size or letter case: gives it the value
// that a reload gives it before the lines apply, the one of the prefab or the default. False when the component has no
// such field.
bool LeavingValueKeeper::ResetFieldOfAnotherType(ECS::EntityHandle entity, const ECS::FieldInfo& field,
                                                 const TemplatePart& part)
{
    // By the rule of a scene line: a line also finds a field whose name differs only in its letter case.
    const auto present = std::find_if(m_Change.NewFields.begin(), m_Change.NewFields.end(),
                                      [&field](const ECS::FieldInfo& next)
                                      { return EqualsIgnoreCase(next.Name, field.Name); });
    if (present == m_Change.NewFields.end())
        return false;
    // The handles in a prefab have no meaning in this world.
    const bool holdsHandles = present->Type == ECS::FieldTypeId::EntityHandle ||
                              (present->ElementStruct != 0 && HoldsEntityField(present->ElementStruct));
    std::vector<std::uint8_t> source;
    if (!part.Instance || holdsHandles ||
        !m_Library->GetWorld().CaptureComponentBytes(part.Entity, m_Change.Id, source))
        source = m_Change.NewDefaults;
    std::vector<std::uint8_t> bytes;
    if (!m_World.CaptureComponentBytes(entity, m_Change.Id, bytes) || source.size() != bytes.size())
        return true;
    const auto first = source.begin() + present->Offset;
    std::copy(first, first + present->Size, bytes.begin() + present->Offset);
    (void)m_World.ApplyComponentBytesImmediate(entity, m_Change.Id, bytes);
    return true;
}

// The line of a deleted entity stays: the undo that brings the component back needs it.
void LeavingValueKeeper::DropUnreadLeavingLines(ECS::World& world) const
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return;
    std::vector<std::pair<ECS::EntityHandle, std::string>> dropped;
    for (const auto& [entity, lines] : store->FieldMap())
    {
        if (!world.HasComponent(entity, m_Change.Id))
            continue;
        for (const ECS::PreservedField& line : lines)
        {
            if (LeavingFieldOf(line))
                dropped.emplace_back(entity, line.Field);
        }
    }
    for (const auto& [entity, field] : dropped)
        (void)world.GetUnresolvedComponents().DiscardField(entity, m_Change.Id, field);
}

// Gives an entity that a kept line names, and that has no id in the world, the id in that line: the next save then
// writes the same one. An id can name no entity.
void LeavingValueKeeper::PinIdsOfNamedEntities()
{
    for (const auto& [holder, line] : m_Kept)
    {
        for (const auto& [id, named] : line.NamedEntities)
        {
            if (m_World.IsValid(named) && !m_World.HasComponent<Components::SceneEntityTag>(named))
                m_World.AddComponentImmediate(named, Components::MakeSceneEntityTag(id));
        }
    }
}

std::size_t LeavingValueKeeper::Keep()
{
    const std::vector<ECS::EntityHandle> holders = FindHolders();
    if (holders.empty())
        return 0;
    ReadIdsOfNextSave();
    for (const ECS::EntityHandle entity : holders)
    {
        const TemplatePart part = FindTemplatePart(entity);
        for (const ECS::FieldInfo* field : m_Leaving)
            CollectValueOf(entity, *field, part);
    }
    if (!m_LostFields.empty())
        WarnOfLostValues(m_Component, m_LostFields);
    // The text of each unread line that still stood is in m_Kept now. A template reads its file again when the field
    // is back.
    DropUnreadLeavingLines(m_World);
    if (m_Library)
        DropUnreadLeavingLines(m_Library->GetWorld());
    return StoreKeptLines();
}

bool LeavingValueKeeper::KeepStored(std::span<const ECS::StoredComponent> stored)
{
    ReadIdsOfNextSave();
    bool hasFieldOfAnotherType = false;
    for (const ECS::StoredComponent& component : stored)
    {
        if (component.Bytes.size() != m_Change.OldSize || !m_World.HasComponent(component.Entity, m_Change.Id))
            continue;
        m_Bytes.assign(component.Bytes.begin(), component.Bytes.end());
        const TemplatePart part = FindTemplatePart(component.Entity);
        for (const ECS::FieldInfo* field : m_Leaving)
        {
            KeepStoredField(component.Entity, *field, part);
            hasFieldOfAnotherType |= ResetFieldOfAnotherType(component.Entity, *field, part);
        }
    }
    if (!m_LostFields.empty())
        WarnOfLostValues(m_Component, m_LostFields);
    (void)StoreKeptLines();
    return hasFieldOfAnotherType;
}

// Gives the lines of m_Kept to the world and returns their number.
std::size_t LeavingValueKeeper::StoreKeptLines()
{
    PinIdsOfNamedEntities();
    const std::size_t count = m_Kept.size();
    for (auto& [entity, line] : m_Kept)
        KeepAwaitedField(m_World, entity, std::move(line));
    return count;
}

// The schema that writes the lines of `type` from its field table. Null for a component without a scene form, and for
// one whose schema is written by hand.
const ReflectionSceneSchema* FindReflectionSchema(ECS::ComponentTypeId type)
{
    return dynamic_cast<const ReflectionSceneSchema*>(SceneSchemaRegistry::SchemaForComponentType(type));
}

// KeepStoredValues for components of one type and one layout.
bool KeepStoredValuesOfOneLayout(ECS::World& world, std::span<const ECS::StoredComponent> stored)
{
    const std::optional<ECS::ComponentLayoutChange> change =
        ECS::LayoutChangeSince(stored.front().TypeId, stored.front().Revision);
    if (!change)
        return false;
    std::vector<const ECS::FieldInfo*> leaving = LeavingFields(*change);
    if (leaving.empty())
        return false;
    if (const ReflectionSceneSchema* schema = FindReflectionSchema(change->Id))
        return LeavingValueKeeper(world, *change, schema->GetComponentName(), std::move(leaving)).KeepStored(stored);
    std::vector<std::string> names;
    for (const ECS::FieldInfo* field : leaving)
        names.emplace_back(field->Name);
    WarnOfLostValues(SceneSchemaRegistry::ComponentNameForMessages(change->Id), std::move(names));
    return false;
}
} // namespace

bool MigrateLayoutKeepingValues(ECS::World& world, const ECS::ComponentLayoutChange& change)
{
    std::vector<const ECS::FieldInfo*> leaving = LeavingFields(change);
    // A component without a scene form has no line, and only a reflection schema writes its lines from the field table.
    const ReflectionSceneSchema* schema = FindReflectionSchema(change.Id);
    if (!leaving.empty() && schema)
    {
        if (PrefabLibrary* library = EngineCore::GetInstance().TryGetPrefabLibrary())
            library->KeepReplacedFields(change, leaving);
        const std::size_t fieldCount = leaving.size();
        const std::size_t kept =
            LeavingValueKeeper(world, change, schema->GetComponentName(), std::move(leaving)).Keep();
        if (kept > 0)
            Logger::Log::Info("Scene: a reload takes {} field(s) from '{}' or changes their type or size. The open scene "
                              "keeps {} value(s) as text: they come back with the field, and a save writes them.",
                              fieldCount, schema->GetComponentName(), kept);
    }
    return ECS::World::MigrateComponentLayoutAcrossWorlds(world, change);
}

bool KeepStoredValues(ECS::World& world, std::span<const ECS::StoredComponent> stored)
{
    std::vector<ECS::StoredComponent> older;
    std::copy_if(stored.begin(), stored.end(), std::back_inserter(older),
                 [now = ECS::CurrentLayoutRevision()](const ECS::StoredComponent& component)
                 { return component.Revision != now; });
    const auto layoutOf = [](const ECS::StoredComponent& component)
    { return std::pair(component.TypeId, component.Revision); };
    std::ranges::stable_sort(older, {}, layoutOf);
    bool hasFieldOfAnotherType = false;
    for (auto first = older.begin(); first != older.end();)
    {
        const auto last = std::ranges::upper_bound(first, older.end(), layoutOf(*first), {}, layoutOf);
        hasFieldOfAnotherType |= KeepStoredValuesOfOneLayout(world, {first, last});
        first = last;
    }
    return hasFieldOfAnotherType;
}
} // namespace GameEngine::Scene
