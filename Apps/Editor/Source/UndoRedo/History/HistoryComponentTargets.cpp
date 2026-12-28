#include "UndoRedo/History/HistoryComponentTargets.h"

#include "Editor/Entities/EntityDisplayName.h"
#include "HistoryValueFormatter.h"
#include "UndoRedo/SavedReferences.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <format>
#include <span>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
bool ReadSize(std::span<const std::uint8_t>& bytes, std::uint32_t& size)
{
    if (bytes.size() < sizeof(size))
        return false;
    std::memcpy(&size, bytes.data(), sizeof(size));
    bytes = bytes.subspan(sizeof(size));
    return true;
}

// Reads the entity count and the layout revision of a snapshot.
bool ReadHeader(std::span<const std::uint8_t>& bytes, std::uint32_t& count, ECS::ComponentLayoutRevision& layout)
{
    if (!ReadSize(bytes, count) || bytes.size() < sizeof(layout))
        return false;
    std::memcpy(&layout, bytes.data(), sizeof(layout));
    bytes = bytes.subspan(sizeof(layout));
    return true;
}

// Reads the next entity's component bytes into `entry`, in the layout the type has now. `remapped` holds them when
// the layout changed since the snapshot. `log` and `live`, the component's present bytes, are the restore's; a read
// gives none.
bool ReadEntry(std::span<const std::uint8_t>& bytes, ECS::ComponentTypeId typeId, ECS::ComponentLayoutRevision layout,
               std::span<const std::uint8_t>& entry, std::vector<std::uint8_t>& remapped, ECS::StoredRestoreLog* log,
               std::span<const std::uint8_t> live)
{
    std::uint32_t size = 0;
    if (!ReadSize(bytes, size) || size > bytes.size())
        return false;
    entry = bytes.first(size);
    bytes = bytes.subspan(size);
    return ECS::StoredBytesInCurrentLayout(typeId, layout, entry, remapped, log, live);
}

using KeptLines = std::vector<ECS::PreservedField>;

// The kept lines of the component `typeId` of `entity` whose fields the component has. An edit can replace no other.
KeptLines LinesOfFields(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId)
{
    KeptLines lines = ECS::CaptureKeptLines(world, entity, typeId);
    std::erase_if(lines, [](const ECS::PreservedField& line) { return line.AwaitsField; });
    return lines;
}

// Reads the kept lines of the `count` entities, which are all that is left of a snapshot. No bytes are no lines.
bool ReadLines(std::span<const std::uint8_t> rest, std::size_t count, std::vector<KeptLines>& lines)
{
    lines.assign(count, {});
    if (rest.empty())
        return true;
    return std::ranges::all_of(lines, [&rest](KeptLines& ofEntity) { return ECS::ReadKeptLines(rest, ofEntity); }) &&
           rest.empty();
}

// Makes `lines`, captured at `layout`, the kept lines of the fields of the component `typeId` of `entity`.
void RestoreLines(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                  ECS::ComponentLayoutRevision layout, const KeptLines& lines)
{
    const KeptLines present = LinesOfFields(world, entity, typeId);
    for (const ECS::PreservedField& line : present)
    {
        const auto isOfItsField = [&line](const ECS::PreservedField& other)
        { return EqualsIgnoreCase(other.Field, line.Field); };
        if (std::ranges::none_of(lines, isOfItsField))
            (void)world.GetUnresolvedComponents().DiscardField(entity, typeId, line.Field);
    }
    for (const ECS::PreservedField& line : lines)
    {
        if (std::ranges::find(present, line) == present.end())
            ECS::RestoreKeptLine(world, entity, layout, line);
    }
}

// The next entity's component bytes in `snapshot`, whose unread part is `rest`; empty for a damaged snapshot.
std::span<std::uint8_t> TakeEntry(HistorySnapshotTarget::Snapshot& snapshot, std::span<const std::uint8_t>& rest)
{
    std::uint32_t size = 0;
    if (!ReadSize(rest, size) || size > rest.size())
        return {};
    const std::span<std::uint8_t> entry = std::span(snapshot).subspan(snapshot.size() - rest.size(), size);
    rest = rest.subspan(size);
    return entry;
}

// Two snapshots of one target, read entity by entity.
struct SnapshotPair
{
    std::span<const std::uint8_t> OldRest;
    std::span<const std::uint8_t> NewRest;
    ECS::ComponentLayoutRevision OldLayout = 0;
    ECS::ComponentLayoutRevision NewLayout = 0;
    std::span<const std::uint8_t> OldEntry;
    std::span<const std::uint8_t> NewEntry;
    std::vector<std::uint8_t> OldRemapped;
    std::vector<std::uint8_t> NewRemapped;

    // False when a snapshot does not hold `entityCount` entities.
    bool Open(std::size_t entityCount)
    {
        std::uint32_t oldCount = 0;
        std::uint32_t newCount = 0;
        return ReadHeader(OldRest, oldCount, OldLayout) && ReadHeader(NewRest, newCount, NewLayout) &&
               oldCount == entityCount && newCount == entityCount;
    }
    bool Next(ECS::ComponentTypeId typeId)
    {
        return ReadEntry(OldRest, typeId, OldLayout, OldEntry, OldRemapped, nullptr, {}) &&
               ReadEntry(NewRest, typeId, NewLayout, NewEntry, NewRemapped, nullptr, {});
    }
    // Whether only the kept lines of the `entityCount` entities are left.
    bool AtLines(std::size_t entityCount) const
    {
        std::vector<KeptLines> lines;
        return ReadLines(OldRest, entityCount, lines) && ReadLines(NewRest, entityCount, lines);
    }
};
} // namespace

HistoryComponentTargets::HistoryComponentTargets(ECS::World* world, std::vector<ECS::EntityHandle> entities,
                                                 ECS::ComponentTypeId typeId, EditorChangeNotifications* notifications)
    : m_World(world), m_Entities(std::move(entities)), m_TypeId(typeId), m_Notifications(notifications)
{
    if (!world)
    {
        m_Entities.clear();
        return;
    }
    std::sort(m_Entities.begin(), m_Entities.end());
    m_Entities.erase(std::unique(m_Entities.begin(), m_Entities.end()), m_Entities.end());
    std::erase_if(m_Entities, [world, typeId](auto entity) { return !world->HasComponent(entity, typeId); });
}

std::string HistoryComponentTargets::Describe(const HistoryComponentTargets& targets, const Snapshot& before,
                                              const Snapshot& after)
{
    SnapshotPair snapshots{before, after};
    if (!snapshots.Open(targets.m_Entities.size()))
        return {};
    const ECS::World* world = targets.m_World.Resolve();
    std::string result;
    for (const auto entity : targets.m_Entities)
    {
        if (!snapshots.Next(targets.m_TypeId))
            return {};
        const std::string description =
            HistoryValueFormatter::DescribeComponent(targets.m_TypeId, snapshots.OldEntry, snapshots.NewEntry);
        if (description.empty())
            continue;
        if (!result.empty())
            result += '\n';
        if (targets.m_Entities.size() == 1)
            result += description;
        else
            result += std::format("{}: {}", world ? EntityDisplayName(*world, entity) : EntityIdLabel(entity),
                                  description);
    }
    return snapshots.AtLines(targets.m_Entities.size()) ? result : std::string{};
}

std::string HistoryComponentTargets::Title(const HistoryComponentTargets& targets, const Snapshot& before,
                                           const Snapshot& after)
{
    SnapshotPair snapshots{before, after};
    if (targets.m_Entities.empty() || !snapshots.Open(targets.m_Entities.size()))
        return {};
    // The fields come from the first entity that changed: one gesture changes the same fields on each.
    std::vector<std::string> fields;
    for (std::size_t index = 0; index < targets.m_Entities.size() && fields.empty(); ++index)
    {
        if (!snapshots.Next(targets.m_TypeId))
            return {};
        fields = HistoryValueFormatter::ChangedComponentFields(targets.m_TypeId, snapshots.OldEntry,
                                                               snapshots.NewEntry);
    }
    const ECS::World* world = targets.m_World.Resolve();
    std::vector<std::string> names;
    names.reserve(targets.m_Entities.size());
    for (const auto entity : targets.m_Entities)
        names.push_back(world ? EntityDisplayName(*world, entity) : EntityIdLabel(entity));
    return HistoryValueFormatter::Title(HistoryValueFormatter::ObjectList(names), fields);
}

bool HistoryComponentTargets::IsValid(const HistoryComponentTargets& targets)
{
    const ECS::World* world = targets.m_World.Resolve();
    return world && !targets.m_Entities.empty() &&
           std::all_of(targets.m_Entities.begin(), targets.m_Entities.end(), [&targets, world](auto entity)
                       { return world->IsValid(entity) && world->HasComponent(entity, targets.m_TypeId); });
}

bool HistoryComponentTargets::Capture(const HistoryComponentTargets& targets, Snapshot& output)
{
    if (!IsValid(targets))
        return false;
    const ECS::World* world = targets.m_World.Resolve();
    output.clear();
    const auto count = static_cast<std::uint32_t>(targets.m_Entities.size());
    const ECS::ComponentLayoutRevision layout = ECS::CurrentLayoutRevision();
    output.resize(sizeof(count) + sizeof(layout));
    std::memcpy(output.data(), &count, sizeof(count));
    std::memcpy(output.data() + sizeof(count), &layout, sizeof(layout));
    for (const auto entity : targets.m_Entities)
    {
        Snapshot bytes;
        if (!world->CaptureComponentBytes(entity, targets.m_TypeId, bytes))
            return false;
        const auto size = static_cast<std::uint32_t>(bytes.size());
        const std::size_t offset = output.size();
        output.resize(offset + sizeof(size) + bytes.size());
        std::memcpy(output.data() + offset, &size, sizeof(size));
        if (!bytes.empty())
            std::memcpy(output.data() + offset + sizeof(size), bytes.data(), bytes.size());
    }
    if (const ECS::UnresolvedComponentStore* store = world->TryGetUnresolvedComponents(); !store || store->FieldsEmpty())
        return true;
    Snapshot kept;
    bool hasLines = false;
    for (const auto entity : targets.m_Entities)
    {
        const KeptLines lines = LinesOfFields(*world, entity, targets.m_TypeId);
        hasLines |= !lines.empty();
        ECS::WriteKeptLines(kept, lines);
    }
    if (hasLines)
        output.insert(output.end(), kept.begin(), kept.end());
    return true;
}

bool HistoryComponentTargets::Restore(const HistoryComponentTargets& targets, const Snapshot& input)
{
    ECS::World* world = targets.m_World.Resolve();
    std::span<const std::uint8_t> rest(input);
    std::uint32_t count = 0;
    ECS::ComponentLayoutRevision layout = 0;
    if (!world || !ReadHeader(rest, count, layout) || count != targets.m_Entities.size())
        return false;
    std::vector<Snapshot> before(count);
    std::vector<Snapshot> after(count);
    std::vector<ECS::StoredComponent> stored(count);
    ECS::StoredRestoreLog log{.KeepsValuesInScene = true};
    for (std::size_t index = 0; index < count; ++index)
    {
        std::span<const std::uint8_t> entry;
        const std::span<const std::uint8_t> atEntry = rest;
        if (!world->CaptureComponentBytes(targets.m_Entities[index], targets.m_TypeId, before[index]) ||
            !ReadEntry(rest, targets.m_TypeId, layout, entry, after[index], &log, before[index]) ||
            before[index].size() != entry.size())
            return false;
        if (after[index].empty())
            after[index].assign(entry.begin(), entry.end());
        stored[index] = {targets.m_Entities[index], targets.m_TypeId, layout,
                         atEntry.first(atEntry.size() - rest.size()).subspan(sizeof(std::uint32_t))};
    }
    std::vector<KeptLines> lines;
    if (!ReadLines(rest, count, lines))
        return false;
    for (std::size_t index = 0; index < count; ++index)
    {
        if (world->ApplyComponentBytesImmediate(targets.m_Entities[index], targets.m_TypeId, after[index]))
            continue;
        while (index > 0)
        {
            --index;
            world->ApplyComponentBytesImmediate(targets.m_Entities[index], targets.m_TypeId, before[index]);
        }
        return false;
    }
    for (std::size_t index = 0; index < count; ++index)
        RestoreLines(*world, targets.m_Entities[index], targets.m_TypeId, layout, lines[index]);
    if (Scene::KeepStoredValues(*world, stored))
        (void)Scene::ResolveKeptComponents(*world); // the field can be there with another type
    return true;
}

bool HistoryComponentTargets::Equal(const HistoryComponentTargets& targets, const Snapshot& before,
                                    const Snapshot& after)
{
    if (before == after)
        return true;
    SnapshotPair snapshots{before, after};
    if (!snapshots.Open(targets.m_Entities.size()))
        return false;
    for (std::size_t index = 0; index < targets.m_Entities.size(); ++index)
    {
        if (!snapshots.Next(targets.m_TypeId) ||
            !ECS::ComponentFieldBytesEqual(targets.m_TypeId, snapshots.OldEntry, snapshots.NewEntry))
            return false;
    }
    // A line ends only when its field gets another value, so the bytes tell the difference.
    return snapshots.AtLines(targets.m_Entities.size());
}

void HistoryComponentTargets::Refresh(const HistoryComponentTargets& targets, Snapshot& left, Snapshot& entered)
{
    const ECS::World* world = targets.m_World.Resolve();
    std::span<const std::uint8_t> leftRest(left);
    std::span<const std::uint8_t> enteredRest(entered);
    std::uint32_t leftCount = 0;
    std::uint32_t enteredCount = 0;
    ECS::ComponentLayoutRevision layout = 0;
    if (!world || !ReadHeader(leftRest, leftCount, layout) || !ReadHeader(enteredRest, enteredCount, layout) ||
        leftCount != targets.m_Entities.size() || enteredCount != targets.m_Entities.size())
        return;
    for (const ECS::EntityHandle entity : targets.m_Entities)
    {
        const std::span<std::uint8_t> leftEntry = TakeEntry(left, leftRest);
        const std::span<std::uint8_t> enteredEntry = TakeEntry(entered, enteredRest);
        if (leftEntry.empty() || enteredEntry.empty())
            return;
        TakeSavedReferences(*world, entity, targets.m_TypeId, leftEntry, enteredEntry);
    }
}

bool HistoryComponentTargets::Settle(const HistoryComponentTargets& targets)
{
    ECS::World* world = targets.m_World.Resolve();
    bool isAnyDropped = false;
    if (world)
        for (const auto entity : targets.m_Entities)
            isAnyDropped |= ECS::EndReplacedLines(*world, entity, targets.m_TypeId);
    return isAnyDropped;
}

void HistoryComponentTargets::Notify(const HistoryComponentTargets& targets, EditChangeKind kind)
{
    ECS::World* world = targets.m_World.Resolve();
    if (!world || !targets.m_Notifications)
        return;
    for (const auto entity : targets.m_Entities)
        targets.m_Notifications->NotifyComponentChanged({world, entity, targets.m_TypeId, kind});
}

namespace MultiEntityUndo
{
HistorySnapshotTarget MakeComponentSnapshotTarget(ECS::World* world, std::vector<ECS::EntityHandle> entities,
                                                  ECS::ComponentTypeId typeId, EditorChangeNotifications* notifications)
{
    return HistorySnapshotTarget(HistoryComponentTargets(world, std::move(entities), typeId, notifications),
                                 &HistoryComponentTargets::Capture, &HistoryComponentTargets::Restore,
                                 &HistoryComponentTargets::Notify, &HistoryComponentTargets::Describe,
                                 &HistoryComponentTargets::IsValid, &HistoryComponentTargets::Title,
                                 &HistoryComponentTargets::Equal, &HistoryComponentTargets::Refresh,
                                 &HistoryComponentTargets::Settle);
}
} // namespace MultiEntityUndo
} // namespace GameEngine::Editor
