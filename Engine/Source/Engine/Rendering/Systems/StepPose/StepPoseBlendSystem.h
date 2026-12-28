#pragma once

#include "ECS/Systems.h"
#include "Types/Types.h"

namespace GameEngine::Engine::Renderer
{

/// Draws each entity that a simulation step moved between its poses before and after the last step, by the
/// clock's alpha, into its WorldTransform (StepPoseTable). Runs once a frame after every Simulation system and
/// before the hierarchy's late pass. While the clock's DrawBetweenSteps is off, the world has no table.
class StepPoseBlendSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "StepPoseBlendSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;
    // It writes the WorldTransform of moved entities through pointers and reads their parents' poses: no
    // other system runs at the same time as it.
    bool RequiresExclusiveUpdate() const override { return true; }

private:
    // True after the error that another owner holds the world's step hooks.
    bool m_ForeignOwnerReported = false;
};

} // namespace GameEngine::Engine::Renderer
