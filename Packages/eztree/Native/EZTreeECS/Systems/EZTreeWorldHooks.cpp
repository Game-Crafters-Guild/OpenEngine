#include "EZTreeECS/Systems/EZTreeWorldHooks.h"

#include "ECS/Entity.h"
#include "EZTreeECS/Components/EZTreeComponent.h"
#include "EZTreeECS/EZTreeService.h"

namespace GameEngine::EZTreeECS
{
namespace
{

// A component added from serialized snapshot or copied bytes does not own live GPU rows or meshes.
void ResetEZTreeRuntimeOnAdd(Components::EZTree& tree)
{
    ResetTreeComponentRuntimeFields(tree);
}

void ReleaseEZTreeRuntimeOnRemove(const ECS::World& world, ECS::EntityHandle entity, Components::EZTree& tree)
{
    EZTreeService::Get().ReleaseTreeForEntity(world.GetWorldId(), entity, tree);
}

} // namespace

EZTreeWorldHookSubscriptions RegisterEZTreeWorldHooks(ECS::World& world)
{
    EZTreeWorldHookSubscriptions subscriptions{};
    subscriptions.OnAdd = world.SubscribeOnAdd<Components::EZTree>(&ResetEZTreeRuntimeOnAdd);
    subscriptions.OnRemove = world.SubscribeOnRemove<Components::EZTree>(&ReleaseEZTreeRuntimeOnRemove);
    return subscriptions;
}

} // namespace GameEngine::EZTreeECS
