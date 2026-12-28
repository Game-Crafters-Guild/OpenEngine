#include "Animation/PoseToSkinMatrices.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cstring>

namespace GameEngine
{
namespace Animation
{

namespace
{

glm::mat4 LocalMatrix(const SkeletonData& skeleton, const PoseSampleWorkspace& ws, uint32 bone, bool haveRestLocal)
{
    if (haveRestLocal && (ws.ChangedTranslation[bone] | ws.ChangedRotation[bone] | ws.ChangedScale[bone]) == 0u)
        return glm::make_mat4(&skeleton.RestLocalMatrix[static_cast<size_t>(bone) * 16u]);

    // T * R * S scales the three rotation columns and leaves the translation unscaled.
    const auto& pose = ws.Pose[bone];
    glm::mat4 local = glm::scale(glm::mat4_cast(pose.r), pose.s);
    local[3] = glm::vec4(pose.t, 1.0f);
    return local;
}

void BuildWorld(const SkeletonData& skeleton, PoseSampleWorkspace& ws, uint32 bone)
{
    if (ws.Built[bone])
        return;

    const int32 parent = bone < skeleton.Parent.size() ? skeleton.Parent[bone] : -1;
    if (static_cast<uint32>(parent) < skeleton.BoneCount)
    {
        BuildWorld(skeleton, ws, static_cast<uint32>(parent));
        ws.World[bone] = ws.World[parent] * ws.Local[bone];
    }
    else
    {
        ws.World[bone] = ws.Local[bone];
    }
    ws.Built[bone] = 1u;
}

void StoreColumnMajor(const glm::mat4& matrix, float* out)
{
    std::memcpy(out, glm::value_ptr(matrix), 16 * sizeof(float));
}

// A bone whose InverseBind a skin sets: a joint of the joint table, else a bone that SkinBoundBones marks. A skeleton
// with neither record binds no bone.
bool IsSkinBound(const SkeletonData& skeleton, uint32 bone)
{
    const bool hasJointTable = skeleton.SkinJointCount > 0 && skeleton.JointNodes.size() == skeleton.SkinJointCount;
    if (hasJointTable)
        return std::find(skeleton.JointNodes.begin(), skeleton.JointNodes.end(), bone) != skeleton.JointNodes.end();
    return bone < skeleton.SkinBoundBones.size() && skeleton.SkinBoundBones[bone] != 0;
}

Mathematics::Matrix4x4 InverseBindOf(const SkeletonData& skeleton, uint32 bone)
{
    return Mathematics::Matrix4x4::FromColumnMajor(&skeleton.InverseBind[static_cast<size_t>(bone) * 16u]);
}

// The world matrix of every bone at rest, in skeleton space, from the walk that builds the drawn palette.
void BuildRestWorld(const SkeletonData& skeleton, PoseSampleWorkspace& workspace, std::vector<float>& restWorld)
{
    const uint32 bones = skeleton.BoneCount;
    workspace.Pose.assign(bones, PoseSampleWorkspace::TRS{});
    const bool haveRestTrs = skeleton.RestTranslation.size() >= bones * 3u && skeleton.RestRotation.size() >= bones * 4u &&
                             skeleton.RestScale.size() >= bones * 3u;
    for (uint32 i = 0; haveRestTrs && i < bones; ++i)
    {
        // The skeleton's rest arrays are the raw floats of the asset; the order of a rotation is x, y, z, w.
        const size_t vector = static_cast<size_t>(i) * 3u;
        const size_t quaternion = static_cast<size_t>(i) * 4u;
        const Mathematics::Vector3 translation(skeleton.RestTranslation[vector], skeleton.RestTranslation[vector + 1u],
                                               skeleton.RestTranslation[vector + 2u]);
        const Mathematics::Quaternion rotation(
            skeleton.RestRotation[quaternion + 3u], skeleton.RestRotation[quaternion],
            skeleton.RestRotation[quaternion + 1u], skeleton.RestRotation[quaternion + 2u]);
        const Mathematics::Vector3 scale(skeleton.RestScale[vector], skeleton.RestScale[vector + 1u],
                                         skeleton.RestScale[vector + 2u]);
        workspace.Pose[i] = {glm::vec3(translation), rotation.GetGLM(), glm::vec3(scale)};
    }
    // No bone is marked changed, so the walk takes RestLocalMatrix where the skeleton has it.
    workspace.ChangedTranslation.assign(bones, 0u);
    workspace.ChangedRotation.assign(bones, 0u);
    workspace.ChangedScale.assign(bones, 0u);
    BuildPoseToSkinMatrices(skeleton, &restWorld, nullptr, workspace);
}

// The bind frame of a bone that no skin binds, from the rest pose walk in `restWorld`.
Mathematics::Matrix4x4 BindFrameOfUnbound(const SkeletonData& skeleton, uint32 bone, const std::vector<float>& restWorld)
{
    const auto boneRest = Mathematics::Matrix4x4::FromColumnMajor(&restWorld[static_cast<size_t>(bone) * 16u]);
    int32 ancestor = skeleton.Parent[bone];
    for (size_t depth = 0; ancestor >= 0 && depth < skeleton.BoneCount; ++depth)
    {
        const uint32 joint = static_cast<uint32>(ancestor);
        if (IsSkinBound(skeleton, joint))
        {
            const auto jointRest = Mathematics::Matrix4x4::FromColumnMajor(&restWorld[static_cast<size_t>(joint) * 16u]);
            return Mathematics::Inverse(InverseBindOf(skeleton, joint)) * Mathematics::Inverse(jointRest) * boneRest;
        }
        ancestor = skeleton.Parent[joint];
    }
    return Mathematics::Inverse(skeleton.MeshRootWorld) * boneRest;
}

} // namespace

void BuildPoseToSkinMatrices(const SkeletonData& skeleton,
                             std::vector<float>* outNodeWorldMatrices,
                             std::vector<float>* outCompactSkinMatrices,
                             PoseSampleWorkspace& ws)
{
    const uint32_t bones = skeleton.BoneCount;

    ws.World.resize(bones);
    const bool haveRestLocal = skeleton.RestLocalMatrix.size() >= static_cast<size_t>(bones) * 16u;
    if (skeleton.TopologicalOrder.size() == bones)
    {
        // Imported rigs already have a parent-first order. Consume each local as it is built.
        for (const uint32 bone : skeleton.TopologicalOrder)
        {
            const glm::mat4 local = LocalMatrix(skeleton, ws, bone, haveRestLocal);
            const int32 parent = bone < skeleton.Parent.size() ? skeleton.Parent[bone] : -1;
            ws.World[bone] = static_cast<uint32>(parent) < bones ? ws.World[parent] * local : local;
        }
    }
    else
    {
        // Procedural rigs can number a child before its parent without supplying an order.
        ws.Local.resize(bones);
        for (uint32 bone = 0; bone < bones; ++bone)
            ws.Local[bone] = LocalMatrix(skeleton, ws, bone, haveRestLocal);
        ws.Built.assign(bones, 0u);
        for (uint32 bone = 0; bone < bones; ++bone)
            BuildWorld(skeleton, ws, bone);
    }

    if (outNodeWorldMatrices)
    {
        outNodeWorldMatrices->resize(static_cast<size_t>(bones) * 16u);
        for (uint32_t i = 0; i < bones; ++i)
            StoreColumnMajor(ws.World[i], outNodeWorldMatrices->data() + static_cast<size_t>(i) * 16u);
    }

    if (!outCompactSkinMatrices)
        return;

    const uint32_t jointCount =
        (skeleton.SkinJointCount > 0 && skeleton.JointNodes.size() == skeleton.SkinJointCount)
            ? skeleton.SkinJointCount
            : bones;
    outCompactSkinMatrices->resize(static_cast<size_t>(jointCount) * 16u);

    const glm::mat4 meshRootInverse = glm::inverse(skeleton.MeshRootWorld.GetGLM());
    for (uint32_t jointIndex = 0; jointIndex < jointCount; ++jointIndex)
    {
        const uint32_t nodeIndex = (jointIndex < skeleton.JointNodes.size()) ? skeleton.JointNodes[jointIndex] : jointIndex;
        if (nodeIndex >= bones)
            continue;

        const glm::mat4 inverseBind = glm::make_mat4(&skeleton.InverseBind[static_cast<size_t>(nodeIndex) * 16u]);
        const glm::mat4 modelRelative = meshRootInverse * ws.World[nodeIndex];
        const glm::mat4 skinMatrix = modelRelative * inverseBind;
        StoreColumnMajor(skinMatrix, outCompactSkinMatrices->data() + static_cast<size_t>(jointIndex) * 16u);
    }
}

void EmitSkinMatricesFromAnimationPose(const SkeletonData& skeleton,
                                       const AnimationPose& localPose,
                                       std::vector<float>* outCompactSkinMatrices,
                                       PoseSampleWorkspace& ws)
{
    const uint32_t boneCount = skeleton.BoneCount;
    if (boneCount == 0)
    {
        if (outCompactSkinMatrices)
            outCompactSkinMatrices->clear();
        return;
    }

    ws.Pose.assign(boneCount, PoseSampleWorkspace::TRS{});
    for (uint32_t i = 0; i < boneCount && i < localPose.BoneCount; ++i)
    {
        const auto& p = localPose.Positions[i];
        const auto& q = localPose.Rotations[i].GetGLM();
        const auto& s = localPose.Scales[i];
        ws.Pose[i].t = glm::vec3(p.x, p.y, p.z);
        ws.Pose[i].r = q;
        ws.Pose[i].s = glm::vec3(s.x, s.y, s.z);
    }
    // A bone past the pose is marked unchanged, so the walk takes its RestLocalMatrix, as the GPU kernel does.
    const uint32_t posed = std::min(boneCount, localPose.BoneCount);
    ws.ChangedTranslation.assign(boneCount, 0u);
    std::fill_n(ws.ChangedTranslation.begin(), posed, uint8_t{1u});
    ws.ChangedRotation = ws.ChangedTranslation;
    ws.ChangedScale = ws.ChangedTranslation;

    BuildPoseToSkinMatrices(skeleton, nullptr, outCompactSkinMatrices, ws);
}

Mathematics::Matrix4x4 SocketFrame(const Mathematics::Matrix4x4& boneInMesh, bool inheritScale)
{
    if (inheritScale)
        return boneInMesh;
    Mathematics::Matrix3x3 rotation = Mathematics::PolarDecompose(Mathematics::Matrix3x3(glm::mat3(boneInMesh.GetGLM())));
    // A mirrored limb gives a rotation with det -1; negating its X axis makes it proper, so a rigid item is never mirrored.
    if (glm::determinant(rotation.GetGLM()) < 0.0f)
        rotation[0] = -rotation[0];
    return Mathematics::Matrix4x4::FromBasis(rotation, Mathematics::Vector3(glm::vec3(boneInMesh[3])));
}

void BindFramesOf(const SkeletonData& skeleton,
                  std::span<const uint32> bones,
                  PoseSampleWorkspace& workspace,
                  std::vector<float>& restWorld,
                  std::vector<Mathematics::Matrix4x4>& frames)
{
    frames.clear();
    bool restWorldBuilt = false;
    for (const uint32 bone : bones)
    {
        // A skin-bound bone's frame is inverse(InverseBind): then inverse(MeshRootWorld) * World * InverseBind is the
        // identity.
        if (IsSkinBound(skeleton, bone))
        {
            frames.push_back(Mathematics::Inverse(InverseBindOf(skeleton, bone)));
            continue;
        }
        if (!restWorldBuilt)
        {
            BuildRestWorld(skeleton, workspace, restWorld);
            restWorldBuilt = true;
        }
        frames.push_back(BindFrameOfUnbound(skeleton, bone, restWorld));
    }
}

void RestFramesOf(const SkeletonData& skeleton,
                  std::span<const uint32> bones,
                  PoseSampleWorkspace& workspace,
                  std::vector<float>& restWorld,
                  std::vector<Mathematics::Matrix4x4>& frames)
{
    frames.clear();
    if (bones.empty())
        return;
    BuildRestWorld(skeleton, workspace, restWorld);
    const Mathematics::Matrix4x4 meshRootInverse = Mathematics::Inverse(skeleton.MeshRootWorld);
    for (const uint32 bone : bones)
        frames.push_back(meshRootInverse *
                         Mathematics::Matrix4x4::FromColumnMajor(&restWorld[static_cast<size_t>(bone) * 16u]));
}

} // namespace Animation
} // namespace GameEngine
