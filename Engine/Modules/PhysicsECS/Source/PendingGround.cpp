#include "PendingGroundList.h"

#include "ECS/ECSTemplates.h"

#include <cmath>
#include <vector>

namespace GameEngine::PhysicsECS
{
namespace
{

// The pending ground of the world that has the physics.
struct PendingGroundOfWorld
{
    uint64 WorldId = 0u;
    uint64 WorldReset = 0u;
    std::vector<PendingGroundArea> Areas;
};

PendingGroundOfWorld& List()
{
    static PendingGroundOfWorld s_List;
    return s_List;
}

} // namespace

bool PendingGroundArea::Contains(const Mathematics::WorldPosition& place) const
{
    const Mathematics::Vector3 offset = place - Top;
    const float32 height = Mathematics::Vector3::Dot(offset, Up);
    return height <= 0.0f && height >= -Depth && std::abs(Mathematics::Vector3::Dot(offset, AxisX)) <= HalfSizeX &&
           std::abs(Mathematics::Vector3::Dot(offset, AxisZ)) <= HalfSizeZ;
}

void SetPendingGround(ECS::World& world, std::span<const PendingGroundArea> areas)
{
    PendingGroundOfWorld& list = List();
    list.WorldId = world.GetWorldId();
    list.WorldReset = world.GetLifecycleResetGeneration();
    list.Areas.assign(areas.begin(), areas.end());
}

std::span<const PendingGroundArea> GetPendingGround(const ECS::World& world)
{
    const PendingGroundOfWorld& list = List();
    if (list.WorldId != world.GetWorldId() || list.WorldReset != world.GetLifecycleResetGeneration())
        return {};
    return list.Areas;
}

const PendingGroundArea* FindPendingGround(const ECS::World& world, const Mathematics::WorldPosition& place)
{
    for (const PendingGroundArea& area : GetPendingGround(world))
    {
        if (area.Contains(place))
            return &area;
    }
    return nullptr;
}

} // namespace GameEngine::PhysicsECS
