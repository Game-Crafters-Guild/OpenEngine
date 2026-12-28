#include "Animation/AnimationPose.h"

#include "Animation/Skeleton/SkeletonData.h"

#include <algorithm>

namespace GameEngine
{
namespace Animation
{

void AnimationPose::Resize(uint32_t boneCount)
{
    BoneCount = boneCount;
    Positions.resize(boneCount, Mathematics::Vector3(0.0f, 0.0f, 0.0f));
    Rotations.resize(boneCount, Mathematics::Quaternion::Identity());
    Scales.resize(boneCount, Mathematics::Vector3(1.0f, 1.0f, 1.0f));
}

void AnimationPose::SetToRest(const SkeletonData* skeleton)
{
    const uint32_t restBones = skeleton ? std::min(skeleton->BoneCount, BoneCount) : 0u;
    // A rest array that does not hold every bone gives none: its part of the pose stays at the default.
    const auto bonesIn = [restBones](const std::vector<float>& rest, size_t width) {
        return rest.size() >= restBones * width ? restBones : 0u;
    };
    const uint32_t translations = skeleton ? bonesIn(skeleton->RestTranslation, 3u) : 0u;
    const uint32_t rotations = skeleton ? bonesIn(skeleton->RestRotation, 4u) : 0u;
    const uint32_t scales = skeleton ? bonesIn(skeleton->RestScale, 3u) : 0u;
    for (uint32_t i = 0; i < BoneCount; ++i)
    {
        Positions[i] = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
        Rotations[i] = Mathematics::Quaternion::Identity();
        Scales[i] = Mathematics::Vector3(1.0f, 1.0f, 1.0f);
        const size_t at = i;
        if (i < translations)
        {
            const auto& rest = skeleton->RestTranslation;
            Positions[i] = Mathematics::Vector3(rest[at * 3u], rest[at * 3u + 1u], rest[at * 3u + 2u]);
        }
        if (i < rotations)
        {
            // Stored as x, y, z, w; the constructor takes w first.
            const auto& rest = skeleton->RestRotation;
            Rotations[i] = Mathematics::Quaternion(rest[at * 4u + 3u], rest[at * 4u], rest[at * 4u + 1u], rest[at * 4u + 2u]);
        }
        if (i < scales)
        {
            const auto& rest = skeleton->RestScale;
            Scales[i] = Mathematics::Vector3(rest[at * 3u], rest[at * 3u + 1u], rest[at * 3u + 2u]);
        }
    }
}

void AnimationPose::CopyFrom(const AnimationPose& other)
{
    BoneCount = other.BoneCount;
    Positions = other.Positions;
    Rotations = other.Rotations;
    Scales = other.Scales;
    RootTravel = other.RootTravel;
    RootTurn = other.RootTurn;
}

void AnimationPose::Blend(const AnimationPose& a, const AnimationPose& b, float weight, AnimationPose& result)
{
    uint32_t count = a.BoneCount < b.BoneCount ? a.BoneCount : b.BoneCount;
    result.Resize(count);

    float invWeight = 1.0f - weight;
    result.RootTravel = a.RootTravel * invWeight + b.RootTravel * weight;
    result.RootTurn = a.RootTurn * invWeight + b.RootTurn * weight;
    for (uint32_t i = 0; i < count; ++i)
    {
        result.Positions[i] = a.Positions[i] * invWeight + b.Positions[i] * weight;
        result.Scales[i] = a.Scales[i] * invWeight + b.Scales[i] * weight;
        result.Rotations[i] = Mathematics::Quaternion::Slerp(a.Rotations[i], b.Rotations[i], weight);
    }
}

void AnimationPose::BlendAdditive(const AnimationPose& base, const AnimationPose& additive, float weight, AnimationPose& result)
{
    uint32_t count = base.BoneCount < additive.BoneCount ? base.BoneCount : additive.BoneCount;
    result.Resize(count);

    Mathematics::Quaternion identity = Mathematics::Quaternion::Identity();

    result.RootTravel = base.RootTravel + additive.RootTravel * weight;
    result.RootTurn = base.RootTurn + additive.RootTurn * weight;
    for (uint32_t i = 0; i < count; ++i)
    {
        result.Positions[i] = base.Positions[i] + additive.Positions[i] * weight;

        // Additive rotation: base * Slerp(identity, additive, weight)
        Mathematics::Quaternion additiveRot = Mathematics::Quaternion::Slerp(identity, additive.Rotations[i], weight);
        result.Rotations[i] = (base.Rotations[i] * additiveRot).Normalized();

        // Additive scale is relative to identity (1,1,1), so delta = additive - 1
        Mathematics::Vector3 scaleDelta = additive.Scales[i] - Mathematics::Vector3(1.0f, 1.0f, 1.0f);
        result.Scales[i] = base.Scales[i] + scaleDelta * weight;
    }
}

} // namespace Animation
} // namespace GameEngine
