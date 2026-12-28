#pragma once

// The conform ray of a test that wants one answer now. The recipes and the overlay keep the scene TLAS current over
// several frames; here the call waits for it.

#include "ECS/World.h"
#include "Scene/SceneTlas.h"
#include "SplineRecipes/SplineSurfaceConform.h"

#include <utility>

namespace GameEngine::SplineRecipes::Test
{

template <typename... ArgsT>
bool SettledConformRayDown(ECS::World& world, ArgsT&&... args)
{
    Scene::GetSceneTlas(world).WaitCurrent(world);
    return ConformRayDown(world, std::forward<ArgsT>(args)...);
}

} // namespace GameEngine::SplineRecipes::Test
