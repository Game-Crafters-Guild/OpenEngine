#include "Engine/Rendering/Playback/Playback.h"

#include "Components/Animation/Animator.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/Playback/WorldPlayback.h"
#include "Engine/Rendering/TimelinePlayback.h"

#include <cmath>

namespace GameEngine::Engine::Renderer::Playback
{

using Components::AnimatorRef;

namespace
{

// Sets the anchors of `state`, the AnimatorRef of `entity`, to the times its part has now. Reads no component, so a
// capture hook can call it under the world's lock.
void TakeCurrentTimes(const ECS::World& world, ECS::EntityHandle entity, AnimatorRef& state)
{
    const WorldPlayback* playback = WorldPlayback::Find(world);
    PartTimes times;
    if (playback != nullptr && playback->TimesOfComponent(entity, state, times))
    {
        state.AnchorTime = times.Clip;
        state.PrevAnchorTime = times.PrevClip;
        state.BlendAnchor = times.Fade;
    }
}

} // namespace

AnimatorRef Snapshot(const ECS::World& world, ECS::EntityHandle entity)
{
    const AnimatorRef* component = world.GetComponent<AnimatorRef>(entity);
    if (component == nullptr)
        return AnimatorRef{};
    AnimatorRef state = *component;
    TakeCurrentTimes(world, entity, state);
    return state;
}

void CaptureTimes(const ECS::World& world, ECS::EntityHandle entity, AnimatorRef& copy)
{
    TakeCurrentTimes(world, entity, copy);
    ++copy.PlaybackSerial;
    copy.PosedByGraph = false; // the graph system marks the copy when a graph poses it
}

void CaptureTimes(const ECS::World& world, ECS::EntityHandle entity, Components::HumanoidRetargeterComponent& copy)
{
    const WorldPlayback* playback = WorldPlayback::Find(world);
    PartTimes times;
    if (playback != nullptr && playback->TimesOfComponent(entity, RetargeterState(copy), times))
        copy.ClipAnchorSeconds = times.Clip;
}

void Reanchor(ECS::World& world, ECS::EntityHandle entity, AnimatorRef state)
{
    const AnimatorRef* component = world.GetComponent<AnimatorRef>(entity);
    const uint32 serial = (component != nullptr ? component->PlaybackSerial : 0u) + 1u;
    state.PlaybackSerial = (serial & ~AnimatorRef::kPlaybackSerial_Decided) |
                           (state.PlaybackSerial & AnimatorRef::kPlaybackSerial_Decided);
    world.AddComponentImmediate(entity, state);
}

float32 ClipTimeOf(const ECS::World& world, ECS::EntityHandle entity)
{
    if (world.GetComponent<AnimatorRef>(entity) != nullptr)
        return Snapshot(world, entity).AnchorTime;
    const auto* retargeter = world.GetComponent<Components::HumanoidRetargeterComponent>(entity);
    if (retargeter == nullptr)
        return 0.0f;
    Components::HumanoidRetargeterComponent copy = *retargeter;
    CaptureTimes(world, entity, copy);
    return copy.ClipAnchorSeconds;
}

ECS::EntityHandle TimedPartOf(ECS::World& world, ECS::EntityHandle entity, TimedPartScratch& scratch)
{
    if (world.GetComponent<AnimatorRef>(entity) != nullptr ||
        world.GetComponent<Components::HumanoidRetargeterComponent>(entity) != nullptr)
        return entity;
    if (world.GetComponent<Components::Animator>(entity) == nullptr)
        return {};
    CollectPoseSubtree(world, entity, scratch.ParentIndex, scratch.Subtree);
    for (const ECS::EntityHandle part : scratch.Subtree)
        if (world.GetComponent<AnimatorRef>(part) != nullptr)
            return part;
    return {};
}

AnimatorRef RetargeterState(const Components::HumanoidRetargeterComponent& retargeter)
{
    AnimatorRef state;
    state.ClipIndex = retargeter.SourceClipIndex;
    state.Speed = retargeter.Speed;
    state.AnchorTime = retargeter.ClipAnchorSeconds;
    state.Flags = (retargeter.Loop ? AnimatorRef::kFlag_Loop : 0u) | (retargeter.Paused ? AnimatorRef::kFlag_Paused : 0u);
    return state;
}

bool IsBlending(const AnimatorRef& state)
{
    return state.PrevClipIndex != 0 && state.BlendDuration > 0.0f && state.BlendAnchor < state.BlendDuration;
}

float32 BlendAlpha(const AnimatorRef& state)
{
    if (!IsBlending(state))
        return 1.0f;
    return state.BlendAnchor / state.BlendDuration;
}

void SetAnimation(AnimatorRef& state, uint32 clipIndex, float32 blendSeconds)
{
    if (clipIndex == 0)
    {
        state.ClipIndex = 0;
        state.AnchorTime = 0.0f;
        state.ClearBlend();
        return;
    }
    if (clipIndex == state.ClipIndex)
        return;
    if (IsBlending(state) && clipIndex == state.PrevClipIndex)
    {
        const uint32 outgoingClip = state.ClipIndex;
        const float32 outgoingTime = state.AnchorTime;
        state.ClipIndex = state.PrevClipIndex;
        state.AnchorTime = state.PrevAnchorTime;
        state.PrevClipIndex = outgoingClip;
        state.PrevAnchorTime = outgoingTime;
        state.BlendAnchor = state.BlendDuration - state.BlendAnchor;
        const bool outgoingLoops = state.IsLooping();
        const bool incomingLoops = state.IsPrevLooping();
        state.Flags &= ~(AnimatorRef::kFlag_Loop | AnimatorRef::kFlag_PrevLoop);
        state.Flags |= (incomingLoops ? AnimatorRef::kFlag_Loop : 0u) | (outgoingLoops ? AnimatorRef::kFlag_PrevLoop : 0u);
        return;
    }
    const bool crossfade = std::isfinite(blendSeconds) && blendSeconds > 0.0f && state.ClipIndex != 0;
    if (crossfade)
    {
        state.PrevClipIndex = state.ClipIndex;
        state.PrevAnchorTime = state.AnchorTime;
        state.BlendAnchor = 0.0f;
        state.BlendDuration = blendSeconds;
        state.Flags = state.IsLooping() ? (state.Flags | AnimatorRef::kFlag_PrevLoop)
                                        : (state.Flags & ~AnimatorRef::kFlag_PrevLoop);
    }
    else
    {
        state.ClearBlend();
    }
    state.ClipIndex = clipIndex;
    state.AnchorTime = 0.0f;
}

} // namespace GameEngine::Engine::Renderer::Playback
