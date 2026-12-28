#pragma once

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::PathfindingECS
{

// Registers the component-teardown hooks that free a NavigationSurface's
// NavigationWorld map and drop an agent's cell reservations and crowd agent when
// its NavigationAgentState is removed. Covers World::Clear (scene close),
// World::DestroyEntity and a plain component remove alike — the paths a scene
// open actually takes.
void RegisterNavigationWorldHooks(ECS::World& world);

} // namespace GameEngine::PathfindingECS
