#pragma once

#include "AssetCore/GUID.h"
#include "Components/HierarchyQueries.h"
#include "ECS/ECS.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}
namespace GameEngine
{
class AssetManager;
}
namespace GameEngine::Components
{
struct Animator;
}

namespace GameEngine::Engine::Renderer
{

// Resolve an explicit clip/source before the optional target-model convenience
// selection. Editor and runtime entry points share this exact source policy.
// Zero with sourcePending=true means its selected source model is still loading;
// zero with sourcePending=false means resolution failed.
uint32_t ResolveAnimatorClipIndex(const Components::Animator& animator,
                                 const GUID& fallbackModel, AssetManager& assetManager,
                                 bool* sourcePending = nullptr);

// The ClipStore index of the clip `clipGuid` names, for playback that must never wait on its
// container. The one rule every playback source follows (clip, library, controller):
//   - a clip already in the ClipStore resolves at once;
//   - a clip asset of its own (a registered GUID) resolves through ClipStore (a small file, no
//     import);
//   - an embedded clip has no registry record (AssetCore/SubassetDeriveKeys.h): its container
//     registers it into the ClipStore as it loads. The container is, in order, `sourceModel`
//     (the durable source pair, when the caller has one), the model the registry's journal
//     names (AssetRegistry::FindSubassetContainer), then `subtreeModel`. While it is not
//     resident it is requested and the answer is pending: zero with *sourcePending true, and the
//     caller tries again on a later frame.
// Zero with *sourcePending false: no clip to play.
uint32_t ResolvePlaybackClipIndex(const GUID& clipGuid,
                                  const GUID& sourceModel,
                                  const GUID& subtreeModel,
                                  AssetManager& assetManager,
                                  bool* sourcePending);

// Starts a Clip-, library- or controller-sourced Animator: resolves its clip
// (ResolveAnimatorPlayback) and puts the AnimatorRef components of `subtree` (the Animator's
// pose subtree, CollectPoseSubtree) into play state, or at rest. The one start every host uses: the
// editor's play mode and the scene loader (BootstrapSceneAnimators). It takes out of `subtree` the parts under a
// nested Animator that play, that a command paused or stopped, or for which a command or a start is pending, so a host
// starts the inner of two first. It ends one of four ways:
//   - `subtree` is empty, or nested Animators have every part and no model of its own is loading: nothing changes;
//   - the clip plays;
//   - while a part of `subtree` awaits binding, one under a nested Animator too, while the clip container loads, or
//     while the model loads with no pose receiver, Autoplay stays pending for ProcessClipAnimatorCommands to retry;
//   - nothing to play: said once in the log, and the subtree is left at rest.
void StartAnimatorFromSource(ECS::World& world, AssetManager& assetManager, Components::Animator& animator,
                             std::vector<ECS::EntityHandle>& subtree);

// True for an Animator that is switched off, by its entity, by one above it or by its component. When it plays on
// enter, it keeps a pending Autoplay, so ProcessClipAnimatorCommands starts it in the first frame in which it is on, if
// it still plays on enter then.
bool LeaveStartUntilSwitchedOn(ECS::World& world, ECS::EntityHandle animatorEntity);

// Starts each Animator that plays on enter and whose source is a clip, a library or a controller
// (StartAnimatorFromSource), for SceneLoader's reveal. One that is switched off starts when it comes on
// (LeaveStartUntilSwitchedOn). One that plays already, that a command paused or stopped, or that has one pending is
// left as it is, also when it lies under an Animator that starts; a Seek sets where the start begins. `sortedRoots`,
// when given, are the only ones considered.
void BootstrapSceneAnimators(ECS::World& world, AssetManager& assetManager,
                             const std::vector<ECS::EntityHandle>* sortedRoots = nullptr);
// The same with the engine's AssetManager, for a game that spawned Animators itself.
void BootstrapSceneAnimators(ECS::World& world);
// Leaves the same Animators a pending Autoplay, for a scene that gets no reveal: in Play, ProcessClipAnimatorCommands
// starts each one once every model below it is bound. A clear or a restore of the world takes the command with its
// entity. `sortedRoots` are the only ones considered; null for the whole world.
void QueueSceneAnimatorStarts(ECS::World& world, const std::vector<ECS::EntityHandle>* sortedRoots);

// Consume Animator.pendingCommand for Clip source and apply it to AnimatorRef in the pose subtree (PlayState /
// CrossFadeSeconds / Pause / Stop / Seek), and retry the pending start of a library or controller source
// (StartAnimatorFromSource). The starts (Autoplay) come first, the inner of two nested ones before the outer, as at a
// reveal. Timeline source is left for TimelinePlaybackSystem. Graph source is left for AnimationGraphSystem.
// Called each animation tick.
void ProcessClipAnimatorCommands(ECS::World& world);
void ProcessClipAnimatorCommands(ECS::World& world, AssetManager& assetManager);

// An Animator's entity after the number of entities in its pose subtree.
using SizedPoseRoot = std::pair<std::size_t, ECS::EntityHandle>;

// The lists that ProcessClipAnimatorCommands keeps from one tick to the next. When the lists have grown and the
// parent index does not rebuild, a tick that waits for a loading source asks for no memory.
struct ClipCommandScratch
{
    std::vector<ECS::EntityHandle> Subtree;
    std::vector<SizedPoseRoot> Starts;       // the roots with a pending Autoplay
    std::vector<ECS::EntityHandle> Commands; // the roots with another pending command
};
void ProcessClipAnimatorCommands(ECS::World& world,
                                 AssetManager& assetManager,
                                 Components::ParentRelationIndex& parentIndex,
                                 ClipCommandScratch& scratch);

// The lists that ApplyClipAnimatorSpeeds keeps from one tick to the next. When the lists have grown and
// the parent index does not rebuild, a speed change finds each subtree and asks for no memory.
struct ClipSpeedScratch
{
    std::vector<ECS::EntityHandle> UntrackedRoots;
    std::vector<ECS::EntityHandle> ChangedRoots;
    std::vector<ECS::EntityHandle> Subtree;
};

// Called each animation tick. When the speedScale of an active Clip-source Animator changes, writes
// it to AnimatorRef.Speed in its pose subtree. Between changes, other writers of AnimatorRef.Speed (the
// editor preview, tools) keep their value. ClipPlaybackState holds the last applied speedScale.
void ApplyClipAnimatorSpeeds(ECS::World& world, Components::ParentRelationIndex& parentIndex, ClipSpeedScratch& scratch);

// Writes the speedScale of each Animator root in `roots` to its ClipPlaybackState. The start of
// playback and the Play commands call it after their query, for their Clip-source roots.
void RecordAppliedClipSpeeds(ECS::World& world, const std::vector<ECS::EntityHandle>& roots);

} // namespace GameEngine::Engine::Renderer
