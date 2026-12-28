#include "PhysicsECS/Systems/PhysicsAwakeAndMovedBodies.h"

#include "PhysicsECS/Components/PhysicsBody.h"

#include "ECS/ECSTemplates.h"
#include "Physics/PhysicsWorld.h"

namespace GameEngine::PhysicsECS
{
void PhysicsAwakeAndMovedBodies::Refresh(ECS::World& world, Physics::PhysicsWorld& physics, Physics::MovedBodyRecord record)
{
    m_AwakeCount = physics.GetMovingBodyPoses(m_Bodies, record);
    ++m_Refresh;
    m_RowsToStamp.clear();
    for (std::size_t index = 0; index < m_Bodies.size(); ++index)
    {
        const ECS::EntityHandle entity = ECS::EntityHandle::FromBits(m_Bodies[index].userData);
        // A body made outside PhysicsInitSystem can carry user data that names no entity of this world.
        if (!world.IsValid(entity))
            continue;
        if (entity.Index >= m_Rows.size())
            m_Rows.resize(static_cast<std::size_t>(entity.Index) + 1);
        m_Rows[entity.Index] = {m_Refresh, static_cast<uint32>(index)};
        m_RowsToStamp.push_back(entity);
    }
    world.StampComponentWriteBatch(m_RowsToStamp.data(), m_RowsToStamp.size(),
                                   ECS::GetComponentTypeId<Components::PhysicsBody>());
}

const Physics::Transform* PhysicsAwakeAndMovedBodies::Find(ECS::EntityHandle entity) const
{
    if (entity.Index >= m_Rows.size())
        return nullptr;
    const Row& row = m_Rows[entity.Index];
    if (row.Refresh != m_Refresh || m_Bodies[row.Body].userData != entity.Bits())
        return nullptr;
    return &m_Bodies[row.Body].pose;
}

} // namespace GameEngine::PhysicsECS
