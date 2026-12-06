#include "ECS/SimulationClockScriptApi.h"

#include "ECS/Entity.h"
#include "ECS/SimulationClock.h"

namespace GameEngine::ECS::Script
{

std::uint64_t GetTick(ECS::World& world)
{
    return world.GetSimulationClock().GetTick();
}

std::uint32_t GetStepsThisFrame(ECS::World& world)
{
    return world.GetSimulationClock().GetStepsThisFrame();
}

std::uint32_t GetStepInFrame(ECS::World& world)
{
    return world.GetSimulationClock().GetStepInFrame();
}

float GetAlpha(ECS::World& world)
{
    return world.GetSimulationClock().GetAlpha();
}

double GetFixedDeltaSeconds(ECS::World& world)
{
    return world.GetSimulationClock().GetFixedDeltaSeconds();
}

std::uint32_t GetMaxStepsPerFrame(ECS::World& world)
{
    return world.GetSimulationClock().GetMaxStepsPerFrame();
}

double GetTimeScale(ECS::World& world)
{
    return world.GetSimulationClock().GetTimeScale();
}

bool IsPaused(ECS::World& world)
{
    return world.GetSimulationClock().IsPaused();
}

bool SetFixedDeltaSeconds(ECS::World& world, double seconds)
{
    return world.GetSimulationClock().SetFixedDeltaSeconds(seconds);
}

bool SetMaxStepsPerFrame(ECS::World& world, std::uint32_t steps)
{
    return world.GetSimulationClock().SetMaxStepsPerFrame(steps);
}

bool SetTimeScale(ECS::World& world, double scale)
{
    return world.GetSimulationClock().SetTimeScale(scale);
}

void Pause(ECS::World& world)
{
    world.GetSimulationClock().Pause(SimulationClock::PauseSource::Game);
}

void Resume(ECS::World& world)
{
    world.GetSimulationClock().Resume(SimulationClock::PauseSource::Game);
}

} // namespace GameEngine::ECS::Script
