#pragma once

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/HierarchyQueries.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::ECS
{
class World;
}

/// The writers and readers of a part's playback. A part's clip time is computed from its clock (WorldPlayback), so the
/// AnimatorRef holds anchors, not the current time. A writer takes a Snapshot, changes it and calls Reanchor.
namespace GameEngine::Engine::Renderer::Playback
{

/// The AnimatorRef of `entity` with its anchors set to the times the part has now: the input of every writer. A part
/// that no system has bound yet keeps the component's anchors. `entity` must carry an AnimatorRef.
Components::AnimatorRef Snapshot(const ECS::World& world, ECS::EntityHandle entity);

/// Writes `state` to the AnimatorRef of `entity` as a re-anchor: the part plays from `state`'s anchors at the next
/// update of its system, also when they equal the times it has. A seek, a play and a pause are re-anchors.
/// The part takes IsDecided from `state`: a Snapshot keeps it, and a state built from scratch clears it.
void Reanchor(ECS::World& world, ECS::EntityHandle entity, Components::AnimatorRef state);

/// The capture hook of AnimatorRef (World::RegisterOnCapture): sets the anchors of `copy`, a copy of the AnimatorRef of
/// `entity` that a save, a snapshot or an undo record takes, to the times the part has now, and makes the copy a
/// re-anchor. A restore of the copy plays on from those times. The copy is not PosedByGraph, because the graph system
/// marks only the parts that it poses.
void CaptureTimes(const ECS::World& world, ECS::EntityHandle entity, Components::AnimatorRef& copy);
/// The capture hook of HumanoidRetargeterComponent: the anchor of a retargeter that plays its own clip takes the clip
/// time it has now.
void CaptureTimes(const ECS::World& world, ECS::EntityHandle entity, Components::HumanoidRetargeterComponent& copy);

/// The clip time of the incoming clip of `entity` now, in seconds: of its AnimatorRef, or of its
/// HumanoidRetargeterComponent when it has no AnimatorRef; 0 when it has neither.
float32 ClipTimeOf(const ECS::World& world, ECS::EntityHandle entity);

/// The lists that TimedPartOf keeps from one call to the next. A call asks no memory while the parent index does not
/// rebuild and `Subtree` has room for the pose subtree.
struct TimedPartScratch
{
    Components::ParentRelationIndex ParentIndex;
    std::vector<ECS::EntityHandle> Subtree;
};

/// The part whose clip time `entity` reports (ClipTimeOf): `entity` when it carries an AnimatorRef or a
/// HumanoidRetargeterComponent, else the first part with an AnimatorRef in the pose subtree of its Animator. Null when
/// it has neither. The script and web reads of the clip time call it with scratch that they keep.
ECS::EntityHandle TimedPartOf(ECS::World& world, ECS::EntityHandle entity, TimedPartScratch& scratch);

/// The part state of a retargeter that plays its own clip with no AnimatorRef: its clip, speed, loop and pause flags,
/// and its anchor.
Components::AnimatorRef RetargeterState(const Components::HumanoidRetargeterComponent& retargeter);

/// True while `state` fades from its outgoing clip. `state` is a Snapshot.
bool IsBlending(const Components::AnimatorRef& state);
/// The weight of the incoming clip of `state`: 0 = only the outgoing clip, 1 = only the incoming clip.
float32 BlendAlpha(const Components::AnimatorRef& state);

/// Switches the incoming clip of `state`, a Snapshot. `blendSeconds` above 0 fades from the clip that plays. The
/// incoming clip starts at 0. The clip that already plays is kept. The outgoing clip of a fade reverses the rest of the
/// fade. The outgoing clip keeps its loop flag in kFlag_PrevLoop; the caller sets kFlag_Loop for the incoming clip.
/// A third clip during a fade fades from the incoming clip. A clip index of 0 stops the part.
void SetAnimation(Components::AnimatorRef& state, uint32 clipIndex, float32 blendSeconds = 0.0f);

} // namespace GameEngine::Engine::Renderer::Playback
