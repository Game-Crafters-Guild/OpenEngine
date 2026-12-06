#include "UndoRedo/History/HistoryComponentTargets.h"

#include "Editor/Entities/EntityDisplayName.h"
#include "HistoryValueFormatter.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/World.h"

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
    std::span<const std::uint8_t> oldBytes(before);
    std::span<const std::uint8_t> newBytes(after);
    std::uint32_t oldCount = 0;
    std::uint32_t newCount = 0;
    if (!ReadSize(oldBytes, oldCount) || !ReadSize(newBytes, newCount) ||
        oldCount != targets.m_Entities.size() || newCount != oldCount)
        return {};
    const ECS::World* world = targets.m_World.Resolve();
    std::string result;
    for (const auto entity : targets.m_Entities)
    {
        std::uint32_t oldSize = 0;
        std::uint32_t newSize = 0;
        if (!ReadSize(oldBytes, oldSize) || !ReadSize(newBytes, newSize) ||
            oldSize > oldBytes.size() || newSize > newBytes.size())
            return {};
        const std::string description = HistoryValueFormatter::DescribeComponent(
            targets.m_TypeId, oldBytes.first(oldSize), newBytes.first(newSize));
        oldBytes = oldBytes.subspan(oldSize);
        newBytes = newBytes.subspan(newSize);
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
    return oldBytes.empty() && newBytes.empty() ? result : std::string{};
}

std::string HistoryComponentTargets::Title(const HistoryComponentTargets& targets, const Snapshot& before,
                                           const Snapshot& after)
{
    std::span<const std::uint8_t> oldBytes(before);
    std::span<const std::uint8_t> newBytes(after);
    std::uint32_t oldCount = 0;
    std::uint32_t newCount = 0;
    if (targets.m_Entities.empty() || !ReadSize(oldBytes, oldCount) || !ReadSize(newBytes, newCount) ||
        oldCount != targets.m_Entities.size() || newCount != oldCount)
        return {};
    // The fields come from the first entity that changed: one gesture changes the same fields on each.
    std::vector<std::string> fields;
    for (std::size_t index = 0; index < targets.m_Entities.size() && fields.empty(); ++index)
    {
        std::uint32_t oldSize = 0;
        std::uint32_t newSize = 0;
        if (!ReadSize(oldBytes, oldSize) || !ReadSize(newBytes, newSize) ||
            oldSize > oldBytes.size() || newSize > newBytes.size())
            return {};
        fields = HistoryValueFormatter::ChangedComponentFields(targets.m_TypeId, oldBytes.first(oldSize),
                                                               newBytes.first(newSize));
        oldBytes = oldBytes.subspan(oldSize);
        newBytes = newBytes.subspan(newSize);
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
    output.resize(sizeof(count));
    std::memcpy(output.data(), &count, sizeof(count));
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
    return true;
}

bool HistoryComponentTargets::Restore(const HistoryComponentTargets& targets, const Snapshot& input)
{
    ECS::World* world = targets.m_World.Resolve();
    if (!world || input.size() < sizeof(std::uint32_t))
        return false;
    std::uint32_t count = 0;
    std::memcpy(&count, input.data(), sizeof(count));
    if (count != targets.m_Entities.size())
        return false;
    std::size_t offset = sizeof(count);
    std::vector<Snapshot> before(count);
    std::vector<Snapshot> after(count);
    for (std::size_t index = 0; index < count; ++index)
    {
        if (input.size() - offset < sizeof(std::uint32_t))
            return false;
        std::uint32_t size = 0;
        std::memcpy(&size, input.data() + offset, sizeof(size));
        offset += sizeof(size);
        if (size > input.size() - offset ||
            !world->CaptureComponentBytes(targets.m_Entities[index], targets.m_TypeId, before[index]) ||
            before[index].size() != size)
            return false;
        after[index].assign(input.begin() + static_cast<std::ptrdiff_t>(offset),
                            input.begin() + static_cast<std::ptrdiff_t>(offset + size));
        offset += size;
    }
    if (offset != input.size())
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
    return true;
}

bool HistoryComponentTargets::Equal(const HistoryComponentTargets& targets, const Snapshot& before,
                                    const Snapshot& after)
{
    if (before == after)
        return true;
    std::span<const std::uint8_t> oldBytes(before);
    std::span<const std::uint8_t> newBytes(after);
    std::uint32_t oldCount = 0;
    std::uint32_t newCount = 0;
    if (!ReadSize(oldBytes, oldCount) || !ReadSize(newBytes, newCount) ||
        oldCount != targets.m_Entities.size() || newCount != oldCount)
        return false;
    for (std::uint32_t entityIndex = 0; entityIndex < oldCount; ++entityIndex)
    {
        std::uint32_t oldSize = 0;
        std::uint32_t newSize = 0;
        if (!ReadSize(oldBytes, oldSize) || !ReadSize(newBytes, newSize) ||
            oldSize > oldBytes.size() || newSize > newBytes.size())
            return false;
        if (!ECS::ComponentFieldBytesEqual(targets.m_TypeId, oldBytes.first(oldSize), newBytes.first(newSize)))
            return false;
        oldBytes = oldBytes.subspan(oldSize);
        newBytes = newBytes.subspan(newSize);
    }
    return oldBytes.empty() && newBytes.empty();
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
                                 &HistoryComponentTargets::Equal);
}
} // namespace MultiEntityUndo
} // namespace GameEngine::Editor
