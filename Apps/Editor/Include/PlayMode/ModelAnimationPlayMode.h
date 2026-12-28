#pragma once

#include "Components/HierarchyQueries.h"

namespace GameEngine::ECS
{
class World;
}
namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Editor
{

// For entities with Animator component: on enter play mode, either assigns the
// first embedded clip to AnimatorRef components under the root (auto-play on) or
// forces rest state (clip index 0, paused). An explicit clip source still
// loading leaves a deferred initial command; permanent failures remain at rest.
void ApplyAnimatorOnEnterPlayMode(ECS::World& world);
// The same with the caller's parent index. It reads every pose subtree before the first start, and shows the first
// frame of the timelines after the last one, so the index builds at most twice, however many animators start.
void ApplyAnimatorOnEnterPlayMode(ECS::World& world, AssetManager& assetManager,
                                  Components::ParentRelationIndex& parentIndex);

} // namespace GameEngine::Editor
