#pragma once

#include "ECS/Entity.h"
#include "Physics/PhysicsTypes.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::Physics
{
class PhysicsWorld;
}

namespace GameEngine::PhysicsECS
{
/// The bodies that are awake or that SetBodyTransform moved, with the pose of each, read from the physics world in
/// one locked pass (Physics::PhysicsWorld::GetMovingBodyPoses) and found by entity index. The physics systems
/// visit only these rows and the rows whose components changed.
class PhysicsAwakeAndMovedBodies
{
public:
    /// Reads the awake and moved bodies of `physics` (`record` Clear also empties the record of moves), and stamps
    /// the PhysicsBody column of their rows, so that a Changed<PhysicsBody> visit reaches them. Allocates only when
    /// the count of these bodies or the highest entity index among them grows.
    void Refresh(ECS::World& world, Physics::PhysicsWorld& physics, Physics::MovedBodyRecord record);

    /// The pose that the last Refresh read for `entity`, or null when that Refresh did not read it.
    const Physics::Transform* Find(ECS::EntityHandle entity) const;

    /// The bodies awake at the last Refresh.
    uint32 AwakeCount() const { return m_AwakeCount; }

private:
    // The last Refresh that read the body of the entity at this index, and the body's place in m_Bodies.
    struct Row
    {
        uint64 Refresh = 0;
        uint32 Body = 0;
    };

    std::vector<Physics::BodyPose> m_Bodies;
    std::vector<Row> m_Rows;
    std::vector<ECS::EntityHandle> m_RowsToStamp;
    // The number of the last Refresh, from 1. A row with Refresh 0 was never read.
    uint64 m_Refresh = 0;
    uint32 m_AwakeCount = 0;
};

} // namespace GameEngine::PhysicsECS
