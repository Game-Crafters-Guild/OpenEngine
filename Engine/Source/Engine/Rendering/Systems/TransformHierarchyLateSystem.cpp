#include "ECSModules/Rendering/Systems/TransformHierarchyLateSystem.h"

#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"

#include <utility>

namespace GameEngine { namespace Engine::Renderer {

TransformHierarchyLateSystem::TransformHierarchyLateSystem(std::shared_ptr<TransformHierarchySlot> slot)
    : m_Slot(std::move(slot)) {}

void TransformHierarchyLateSystem::Update(ECS::World& world, float32 /*deltaTime*/) {
    if (TransformHierarchySystem* hierarchy = m_Slot->System)
        hierarchy->ResolveMovedRoots(world);
}

} } // namespace GameEngine::Engine::Renderer
