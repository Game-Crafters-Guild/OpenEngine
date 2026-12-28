#pragma once

#include "Animation/AnimationPose.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Mathematics/Matrix4x4.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <span>
#include <vector>

namespace GameEngine
{
namespace Animation
{

// Workspace buffers reused by BuildPoseToSkinMatrices to avoid per-frame
// heap allocations. Layout matches the Engine::Renderer::PoseSampleWorkspace
// shape used by SampleAnimationPose so the same instance can be threaded
// through both calls.
struct PoseSampleWorkspace
{
    struct TRS
    {
        glm::vec3 t{0.0f};
        glm::quat r{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 s{1.0f};
    };

    std::vector<TRS> Pose;
    std::vector<uint8_t> ChangedTranslation;
    std::vector<uint8_t> ChangedRotation;
    std::vector<uint8_t> ChangedScale;
    std::vector<glm::mat4> Local;
    std::vector<glm::mat4> World;
    std::vector<uint8_t> Built;
};

// Build target-skeleton local matrices, walk the hierarchy, and emit the
// compact skin palette. Both the regular and retargeted sample paths call
// this after their respective ws.Pose population. Operates entirely on the
// SkeletonData asset + the workspace; no rendering deps.
void BuildPoseToSkinMatrices(const SkeletonData& skeleton,
                             std::vector<float>* outNodeWorldMatrices,
                             std::vector<float>* outCompactSkinMatrices,
                             PoseSampleWorkspace& ws);

// Copy local TRS from an AnimationPose into the workspace and emit the
// compact skin palette. A bone past pose.BoneCount stands at its rest: the
// skeleton's RestLocalMatrix, or the identity where it has none. A null
// `outCompactSkinMatrices` emits no palette; ws.World still holds the walk.
void EmitSkinMatricesFromAnimationPose(const SkeletonData& skeleton,
                                       const AnimationPose& localPose,
                                       std::vector<float>* outCompactSkinMatrices,
                                       PoseSampleWorkspace& ws);

/// The frame of a bone socket from the drawn frame of its bone, in mesh space. Off `inheritScale`: the bone's place and
/// the rotation of Mathematics::PolarDecompose, with the X axis negated on a mirrored bone, so no scale, shear or mirror
/// reaches the socket. On `inheritScale`: `boneInMesh` as it is.
Mathematics::Matrix4x4 SocketFrame(const Mathematics::Matrix4x4& boneInMesh, bool inheritScale);

/// The frame in mesh space that the identity palette draws for each bone of `bones` (the bind frame), into `frames`
/// in the same order. A skin-bound bone (a joint of the joint table, else a bone that SkinBoundBones marks) takes
/// inverse(InverseBind). Any other bone takes the frame of its nearest skin-bound ancestor times the rest locals down
/// to it; with no such ancestor, its rest frame. `workspace` and `restWorld` hold the rest pose walk, which runs once,
/// and only when a bone is not skin-bound.
void BindFramesOf(const SkeletonData& skeleton,
                  std::span<const uint32> bones,
                  PoseSampleWorkspace& workspace,
                  std::vector<float>& restWorld,
                  std::vector<Mathematics::Matrix4x4>& frames);

/// The rest frame in mesh space of each bone of `bones`, inverse(MeshRootWorld) * the bone's rest world, into `frames`
/// in the same order: where a model that no skin binds draws the node at rest. `workspace` and `restWorld` hold the
/// rest pose walk, which runs once.
void RestFramesOf(const SkeletonData& skeleton,
                  std::span<const uint32> bones,
                  PoseSampleWorkspace& workspace,
                  std::vector<float>& restWorld,
                  std::vector<Mathematics::Matrix4x4>& frames);

} // namespace Animation
} // namespace GameEngine
