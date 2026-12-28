#pragma once

// Steps the clip-route playback of one part without a skeleton or a system: the bind and the clock advance that
// AnimationSystem does for a part it plays, for a test that holds only an AnimatorRef.

#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Engine/Rendering/Playback/WorldPlayback.h"

namespace GameEngine::TestUtils
{

// Brings the part of `entity` up to its AnimatorRef, then advances the world's clip clocks by `seconds`. Returns the
// part, or null when its clip is not in the ClipStore. The part stays valid until the next bind of a new part.
inline Engine::Renderer::PartPlayback* AdvancePlayback(ECS::World& world, ECS::EntityHandle entity, float32 seconds)
{
    using namespace Engine::Renderer;
    ClipStore& clips = ClipStore::Instance();
    WorldPlayback& playback = WorldPlayback::Acquire(world);
    const Components::AnimatorRef* component = world.GetComponent<Components::AnimatorRef>(entity);
    const auto clip = component != nullptr ? clips.Get(component->ClipIndex) : nullptr;
    uint32 part = 0;
    if (clip)
        part = playback.Apply(entity, *component, PlaybackRoute::Clip, clip->GetDuration(), clips);
    playback.Clocks(PlaybackRoute::Clip).Advance(static_cast<float64>(seconds));
    if (!clip)
        return nullptr;
    PartPlayback& bound = playback.Part(part);
    playback.ReleaseEndedFade(bound);
    return &bound;
}

} // namespace GameEngine::TestUtils
