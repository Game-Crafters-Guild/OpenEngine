// HumanoidRetargetDetail.h
// Shared file-scope helpers of HumanoidRetargetSystem, RetargetBindings and RetargetSourceResolver.
// Private to Engine/Source/Engine/Rendering. Not part of the public API.
#pragma once

#include "Animation/AnimGraphNode.h"
#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <cstdlib>

namespace GameEngine::Engine::Renderer
{

// One-shot per-character diagnostic. Set GE_RETARGET_DIAG=1 to emit a single
// Logger::Log::Info per (runtimeId) that traces:
//   - RetargetNode::Build success and chain count,
//   - first-frame outLocal stats (max rotation off-identity, max translation).
// Used to root-cause cases where the eval reports characters=N but the visible
// mesh stays at bind pose. Off by default; cached after first read.
inline bool IsRetargetDiagEnabled()
{
    static const bool s_Enabled = []() {
        const char* env = std::getenv("GE_RETARGET_DIAG");
        return env && env[0] != '\0' && env[0] != '0';
    }();
    return s_Enabled;
}

// Trivial AnimGraphNode that hands a precomputed AnimationPose to its caller
// without owning its own vectors. Used to feed RetargetNode a source-clip
// sample that the caller owns.
class StoredPoseProvider final : public Animation::AnimGraphNode
{
public:
    explicit StoredPoseProvider(const Animation::AnimationPose& pose)
        : m_Pose(pose)
    {}
    void Evaluate(Animation::EvaluationContext& /*ctx*/, Animation::AnimationPose& outPose) override
    {
        outPose.CopyFrom(m_Pose);
    }

private:
    const Animation::AnimationPose& m_Pose;
};

// Convert a PoseSampleWorkspace::TRS array into an AnimationPose. The
// workspace already holds clip-sampled source-skeleton local transforms.
inline void WorkspaceToAnimationPose(const Animation::PoseSampleWorkspace& ws,
                                     uint32 boneCount,
                                     Animation::AnimationPose& outPose)
{
    outPose.Resize(boneCount);
    if (ws.Pose.size() < boneCount) return;
    for (uint32 i = 0; i < boneCount; ++i)
    {
        const auto& trs = ws.Pose[i];
        outPose.Positions[i] = ::GameEngine::Mathematics::Vector3(trs.t.x, trs.t.y, trs.t.z);
        // glm::quat constructs as (w, x, y, z); GameEngine::Mathematics::Quaternion
        // wraps a glm::quat directly.
        outPose.Rotations[i] = ::GameEngine::Mathematics::Quaternion(trs.r);
        outPose.Scales[i]    = ::GameEngine::Mathematics::Vector3(trs.s.x, trs.s.y, trs.s.z);
    }
}

} // namespace GameEngine::Engine::Renderer
