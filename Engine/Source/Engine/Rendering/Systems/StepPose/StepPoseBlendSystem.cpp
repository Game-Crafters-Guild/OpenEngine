#include "Engine/Rendering/Systems/StepPose/StepPoseBlendSystem.h"

#include "ECS/World.h"
#include "Engine/Rendering/Systems/StepPose/StepPoseTable.h"
#include "Logger/Logger.h"

namespace GameEngine::Engine::Renderer
{

void StepPoseBlendSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    if (!world.GetSimulationClock().GetDrawBetweenSteps())
    {
        StepPoseTable::Uninstall(world);
        return;
    }
    StepPoseTable* table = StepPoseTable::Find(world);
    if (table)
    {
        table->DrawFrame(world);
        return;
    }
    // The first frame installs the table; the steps of the next frame fill it. Over another owner's hooks
    // no install is tried, and the error is given once.
    const ECS::World::StepHooks& hooks = world.GetStepHooks();
    if (hooks.IsEmpty())
    {
        StepPoseTable::Install(world);
        return;
    }
    if (m_ForeignOwnerReported)
        return;
    m_ForeignOwnerReported = true;
    Logger::Log::Error("[Rendering] StepPoseBlend: the step hooks of this world belong to '{}', so an entity that a "
                       "step moves is drawn at its last step pose. Clear those hooks (World::SetStepHooks({{}})) to "
                       "draw between steps.",
                       hooks.Owner ? hooks.Owner : "an unnamed owner");
}

} // namespace GameEngine::Engine::Renderer
