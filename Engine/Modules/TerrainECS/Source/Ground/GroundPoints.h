#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Physics/PhysicsTypes.h"

#include <cstddef>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::TerrainECS
{

struct GroundPointList;

/// The world points that need ground wherever the cameras are: the ground streaming sources, the dynamic
/// physics bodies and the characters of both motors. A paged terrain keeps a CPU window of finest pages,
/// with their page colliders, around each point (TerrainPages::SetGroundPoints).
class GroundPoints
{
public:
    /// Reads the points of `world`: the sources first, then the bodies and the characters. Called once a
    /// frame, before the terrains' page requests.
    void Gather(ECS::World& world);

    /// The points of the last Gather, in world space, with the bodies' velocities and the sources' radii.
    /// Valid until the next Gather.
    GroundPointList List() const;

private:
    void ReportSourceRadiiOutOfRange(std::size_t outOfRange);

    std::vector<Mathematics::WorldPosition> m_Positions; // reused per Gather: the exact points
    std::vector<Mathematics::Vector3> m_Velocities; // per position, meters a second
    std::vector<float32> m_SourceRadii;             // per source, meters, inside the range the terrain uses
    std::vector<Physics::BodyHandle> m_Bodies;      // reused per Gather: the dynamic bodies, in point order
    std::size_t m_SourceCount = 0;
    bool m_RadiiOutOfRangeLogged = false;           // the log named sources with a radius out of range
};

} // namespace GameEngine::TerrainECS
