#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/Quaternion.h"

#include <cstdint>
#include <vector>

namespace GameEngine
{
namespace Animation
{

struct SkeletonData;

// A snapshot of all bone local transforms at a moment in time.
// This is the core data type that flows between animation graph nodes.
struct AnimationPose
{
    std::vector<Mathematics::Vector3> Positions;
    std::vector<Mathematics::Quaternion> Rotations;
    std::vector<Mathematics::Vector3> Scales;
    // The way that the root bone went in this evaluation, over the end of each lap of a looping clip, in the root's
    // facing at the start of the evaluation. The clip players write it and the blends mix it, so a jump between laps,
    // clips or states is not in it.
    Mathematics::Vector3 RootTravel;
    // The turn of the root bone about up in this evaluation, in radians, over the end of each lap too. It is written and
    // mixed as RootTravel is.
    float RootTurn = 0.0f;
    uint32_t BoneCount = 0;

    void Resize(uint32_t boneCount);
    void CopyFrom(const AnimationPose& other);
    // Puts every bone of the pose at its rest in `skeleton`. A bone that the skeleton gives no rest (no skeleton, a bone
    // past its count, a rest array too short) gets the identity: no move, no turn, scale 1.
    void SetToRest(const SkeletonData* skeleton);

    // Blend two poses by weight: 0 = fully a, 1 = fully b.
    // Positions and scales are linearly interpolated; rotations use SLERP.
    static void Blend(const AnimationPose& a, const AnimationPose& b, float weight, AnimationPose& result);

    // Additive blend: applies a weighted additive layer on top of a base pose. A bone that the layer does not move must
    // be the identity in it; a clip player under a skeleton gives such a bone its rest, so it must play the layer
    // without one, as AdditiveBlendNode does.
    // position += additive.position * weight
    // rotation *= Slerp(identity, additive.rotation, weight)
    // scale += (additive.scale - 1) * weight  (additive scale is relative to identity)
    static void BlendAdditive(const AnimationPose& base, const AnimationPose& additive, float weight, AnimationPose& result);
};

} // namespace Animation
} // namespace GameEngine
