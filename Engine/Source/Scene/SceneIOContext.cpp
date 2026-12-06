#include "Scene/SceneIOContext.h"

#include "Scene/DrivenFieldListerLedger.h"

namespace GameEngine::Scene
{

SceneWriteContext SceneWriteContext::ForWorld(ECS::World& world)
{
    SceneWriteContext context;
    CollectDrivenFields(world, context.DrivenFields);
    return context;
}

SceneWriteContext SceneWriteContext::WithoutWorld()
{
    return SceneWriteContext();
}

} // namespace GameEngine::Scene
