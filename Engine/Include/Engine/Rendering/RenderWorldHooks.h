#pragma once

#include <cstdint>

namespace GameEngine::Components
{
struct Animator;
struct MeshGPUData;
struct SkeletonRef;
} // namespace GameEngine::Components

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Rendering
{
class GPUScene;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

/// Releases the GPUScene instance slot a MeshGPUData holds and invalidates the
/// component's index. With no GPUScene reachable (process shutdown, deviceless
/// hosting) the index is invalidated and nothing is dereferenced.
void ReleaseMeshGpuInstance(Components::MeshGPUData& meshGpu);

/// Releases the GPUScene rows of `world` at `firstSlot` or higher. The world's next extraction
/// adds them again at the lowest free slots, with a new history. Call it with the live row count
/// after a scene replace, so the rows do not hold up the scan bound.
void ReleaseMeshGpuInstancesFrom(ECS::World& world, Rendering::GPUScene& scene, uint32_t firstSlot);

/// Releases the SkeletonStore runtime a SkeletonRef holds.
void ReleaseSkeletonRuntime(Components::SkeletonRef& skeleton);

/// Releases the AnimationGraphStore player and the AnimationEventCollectorStore
/// collector an Animator holds. A world holds one OnRemove hook per component
/// type, so both go through this one.
void ReleaseAnimatorRuntime(Components::Animator& animator);

/// Registers the above as World OnRemove hooks, and the playback hooks: the release of a part on its
/// AnimatorRef's removal and the capture of its clip times (Playback::CaptureTimes). Every world that can
/// provision these resources needs this — the primary world and the thumbnail
/// and preview worlds alike, which draw their instances from the same shared
/// GPUScene, SkeletonStore, AnimationGraphStore and AnimationEventCollectorStore.
void RegisterRenderWorldHooks(ECS::World& world);

} // namespace GameEngine::Engine::Renderer
