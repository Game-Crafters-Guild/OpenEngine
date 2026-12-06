#pragma once

#include "Types/Types.h"

#include <vector>

namespace GameEngine { namespace Animation {

class AnimationClip;
struct SkeletonData;

/// The bone that each channel of one clip writes on one skeleton, found once so that a sample looks up no bone by name.
/// Bones[i] is the bone of the clip's channel i, or UINT32_MAX when the channel finds no bone or animates morph weights.
/// ClipStamp is the clip's channels stamp read before the bones were found; a table that keeps the binding sets
/// SkeletonStamp.
struct ClipChannelBones
{
    std::vector<uint32> Bones;
    uint64 SkeletonStamp = 0;
    uint64 ClipStamp = 0;
};

/// Finds the bone of each channel of `clip` on `skeleton` (SkeletonData::BoneOfChannel). It logs nothing, so a caller
/// that binds for one sample can bind on every call.
ClipChannelBones BindClipChannels(const SkeletonData& skeleton, const AnimationClip& clip);

/// Logs how many channels of `binding` found a bone by name and how many found none, with the names that found none,
/// and names the pair by the ids the caller's stores give it. A table logs once for each binding it keeps.
void LogClipChannelBinding(uint32 skeletonId, uint32 clipIndex, const SkeletonData& skeleton, const AnimationClip& clip,
                           const ClipChannelBones& binding);

}} // namespace GameEngine::Animation
