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

struct AnimChannel;

/// How the transform channels of one clip find their bones on one skeleton (SkeletonData::BoneOfChannel).
struct ClipChannelFit
{
    uint32 ChannelsPlayed = 0;                       // the channels that find a bone
    std::vector<const AnimChannel*> ChannelsMissing; // the channels that find none, which the sampler drops
    bool OtherBoneOrder = false;                     // a named channel finds its bone at another index than its own

    /// True when every channel finds its bone at its own index. AnimationSystem adds no retarget component for such a
    /// clip. HumanoidRetargetSystem plays it directly when the clip's own file also rests those bones at the same places
    /// (HaveSameBonePlaces).
    bool FitsBoneOrder() const { return !OtherBoneOrder && ChannelsMissing.empty(); }
};

/// Tests each translation, rotation and scale channel of `clip` on `skeleton`. The pointers name channels of `clip`.
ClipChannelFit FitClipChannels(const SkeletonData& skeleton, const AnimationClip& clip);

/// True when each bone that `clip` keys rests at the same place on `source` as on `target`, within 1/1000 of the
/// longest rest place of `target`. `hipsBone` and the bones above it carry the travel and are not compared;
/// UINT32_MAX compares every keyed bone.
bool HaveSameBonePlaces(const SkeletonData& target, const SkeletonData& source, const AnimationClip& clip,
                        uint32 hipsBone);

/// Logs how many channels of `binding` apply to their stored bone, how many apply to the bone of their name at another
/// index, and how many apply to no bone, with the names of the last, and names the pair by the ids the caller's stores
/// give it. A table logs once for each binding it keeps.
void LogClipChannelBinding(uint32 skeletonId, uint32 clipIndex, const SkeletonData& skeleton, const AnimationClip& clip,
                           const ClipChannelBones& binding);

}} // namespace GameEngine::Animation
