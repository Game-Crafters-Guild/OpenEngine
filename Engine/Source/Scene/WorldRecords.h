#pragma once

// Records about the entities of a world that the world itself does not hold. Private to the scene IO sources.

#include "ECS/Entity.h"
#include "Types/Types.h"

#include <cstdint>

namespace GameEngine::Scene
{

// One T for each world, for one run of its entity handles. A load of a scene in place of the world's starts a new run,
// and the first use after it empties the T. The T of a world that is gone goes when a new world gets one. The owner of
// the table keeps other threads out.
template <typename T>
class WorldRecords
{
  public:
    // The T of `world`, made empty when it is of another run of handles.
    T& Of(const ECS::World& world)
    {
        const std::uint64_t worldId = world.GetWorldId();
        if (!m_ByWorld.contains(worldId))
        {
            std::erase_if(m_ByWorld, [](const auto& entry)
                          { return !ECS::World::IsEntityHandleRunLive({entry.first, entry.second.Epoch}); });
        }
        Entry& entry = m_ByWorld[worldId];
        if (entry.Epoch != world.GetEntityHandleEpoch())
            entry = Entry{world.GetEntityHandleEpoch(), T{}};
        return entry.Records;
    }

    // Null when `world` has no T of its current run of handles.
    const T* Find(const ECS::World& world) const
    {
        const auto it = m_ByWorld.find(world.GetWorldId());
        const bool current = it != m_ByWorld.end() && it->second.Epoch == world.GetEntityHandleEpoch();
        return current ? &it->second.Records : nullptr;
    }

  private:
    struct Entry
    {
        std::uint64_t Epoch = 0;
        T Records;
    };

    FastHashMap<std::uint64_t, Entry> m_ByWorld; // by world id
};

} // namespace GameEngine::Scene
