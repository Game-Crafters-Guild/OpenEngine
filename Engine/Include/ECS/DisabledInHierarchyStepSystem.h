#pragma once

#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/RateSchedule.h"

namespace GameEngine
{
namespace ECS
{

// The pass of DisabledInHierarchySystem in each fixed step, after the simulation scripts. A child of a parent that a
// script turned off, or that a script put under a parent that is off, is off for the later systems of the step and for
// each later step, so the number of steps in a frame does not decide it.
class DisabledInHierarchyStepSystem : public DisabledInHierarchySystem
{
  public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;

    using DisabledInHierarchySystem::DisabledInHierarchySystem;

    const char* GetName() const override { return "DisabledInHierarchyStep"; }
};

} // namespace ECS
} // namespace GameEngine
