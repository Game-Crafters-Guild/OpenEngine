#pragma once

#include "Animation/AnimGraphNode.h"
#include "Animation/PoseUtilities.h"

#include <Mathematics/Vector3.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace GameEngine::Animation
{

struct AnimationPose;

struct FootIKLeg
{
    uint32_t HipBone = 0;
    uint32_t KneeBone = 0;
    uint32_t FootBone = 0;
    Mathematics::Vector3 FootOffset{0.0f, 0.0f, 0.0f};
};

/// The ground under one foot, from a ray cast that the caller makes each frame (C++ only). FootIKNode casts no rays.
/// `Position` is in the skeleton's root space: MeshRootWorld times `LocalPositionUnder(meshPose, hit)`; for a mesh
/// node with no transform, `LocalPositionUnder(meshPose, hit) - WorldPosition{}`. Bones above a foot need scale 1.
struct FootIKGroundResult
{
    bool Hit = false;
    /// The ground point in the skeleton's root space, in meters: a small value at any distance from the world origin.
    Mathematics::Vector3 Position{0.0f, 0.0f, 0.0f};
    /// The node does not read this field.
    Mathematics::Vector3 Normal{0.0f, 1.0f, 0.0f};
    /// The node does not read this field.
    float Distance = 0.0f;
};

// Adjusts foot positions and hip offset based on ground height.
// Uses raycasts (provided externally) to find ground under each foot,
// then applies TwoBoneIK to place feet on the surface.
class FootIKNode : public AnimGraphNode
{
public:
    void SetSource(std::unique_ptr<AnimGraphNode> node);

    void AddLeg(const FootIKLeg& leg);

    /// Sets the ground under leg `legIndex` (C++ only). The result stays until the next call; call it each frame,
    /// for each leg, before the animation graph system evaluates.
    void SetGroundResult(uint32_t legIndex, const FootIKGroundResult& result);

    void SetHipBoneIndex(uint32_t hipBone);
    void SetMaxHipOffset(float maxOffset);
    void SetParentIndices(const std::vector<int32_t>& parentIndices);
    void SetWeight(float weight);

    void Evaluate(EvaluationContext& ctx, AnimationPose& outPose) override;

private:
    std::unique_ptr<AnimGraphNode> m_Source;
    std::vector<FootIKLeg> m_Legs;
    std::vector<FootIKGroundResult> m_GroundResults;
    uint32_t m_HipBone = 0;
    float m_MaxHipOffset = 0.5f;
    float m_Weight = 1.0f;
    std::vector<int32_t> m_ParentIndices;

    // Persistent scratch reused per Evaluate.
    WorldSpacePose m_ScratchWorld;
    std::vector<float> m_ScratchAdjustments;
};

} // namespace GameEngine::Animation
