#include "UndoRedo/History/HistoryWorldRef.h"

#include "ECS/Entity.h"

namespace GameEngine::Editor
{
HistoryWorldRef::HistoryWorldRef(ECS::World* world)
    : m_World(world), m_Run(world ? world->GetEntityHandleRun() : ECS::EntityHandleRun{})
{
}

ECS::World* HistoryWorldRef::Resolve() const
{
    return m_World && ECS::World::IsEntityHandleRunLive(m_Run) ? m_World : nullptr;
}
} // namespace GameEngine::Editor
