#pragma once

#include "Animation/AnimationClip.h"
#include "Animation/PoseToSkinMatrices.h"

#include <span>

namespace GameEngine
{
namespace Animation
{

/// The weight that the keys of a MorphWeight channel give at `time`: the first or last key's value outside the keys,
/// and stepped, linear or cubic between two keys as `interp` or the earlier key says. 0 when there are no keys.
/// At a key's own time the weight is that key's value; of two keys at one time the later one shows, as for bones.
float32 SampleMorphWeight(std::span<const AnimKeyframe> keys, AnimInterp interp, float32 time);

inline float32 SampleMorphWeight(const AnimChannel& channel, float32 time)
{
    return SampleMorphWeight(channel.keys, channel.interp, time);
}

/// Writes the part of `local` that keys of `path` animate (the translation, rotation or scale) at `time`: the first
/// or last key outside the keys, and stepped, linear or cubic between two keys as `interp` or the earlier key says.
/// Of two keys at one time the later one shows. No keys, or keys of morph weights, write nothing.
/// Every reader of a clip's bone pose samples with it: the players, the GPU retarget's packs and the Editor.
void SampleBoneKeys(std::span<const AnimKeyframe> keys, AnimPath path, AnimInterp interp, float32 time,
                    PoseSampleWorkspace::TRS& local);

inline void SampleBoneChannel(const AnimChannel& channel, float32 time, PoseSampleWorkspace::TRS& local)
{
    SampleBoneKeys(channel.keys, channel.path, channel.interp, time, local);
}

} // namespace Animation
} // namespace GameEngine
