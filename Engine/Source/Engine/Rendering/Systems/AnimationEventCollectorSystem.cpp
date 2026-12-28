#include "ECSModules/Rendering/Systems/AnimationEventCollectorSystem.h"

#include "Animation/AnimationEventCollectorStore.h"
#include "Components/Animation/Animator.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

namespace GameEngine { namespace Engine::Renderer {

// A disabled Animator still owns its parts. Keep its collector empty until it is enabled again.
// Only assigning a collector marks the Animator changed.
void AnimationEventCollectorSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    auto& store = Animation::AnimationEventCollectorStore::Instance();
    auto query = world.Query<ECS::Read<Components::Animator>,
                             ECS::Optional<ECS::Disabled>,
                             ECS::Optional<ECS::DisabledInHierarchy>,
                             ECS::Optional<ECS::ComponentDisabled<Components::Animator>>>();
    query.IncludeDisabled();
    query.Each([&](ECS::EntityHandle entity, const Components::Animator& animator,
                   const ECS::Disabled* disabled, const ECS::DisabledInHierarchy* inactive,
                   const ECS::ComponentDisabled<Components::Animator>* animatorOff) {
        const bool enabled = !disabled && !inactive && !animatorOff;
        if (Animation::AnimationEventCollector* collector = store.Get(animator.eventCollectorId))
            collector->Clear(enabled);
        else if (enabled)
            world.GetComponentForWrite<Components::Animator>(entity)->eventCollectorId = store.Create();
    });
}

} } // namespace GameEngine::Engine::Renderer
