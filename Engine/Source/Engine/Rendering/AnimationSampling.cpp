#include "Engine/Rendering/AnimationSampling.h"

#include "Animation/AnimationEvent.h"
#include "Animation/PoseToSkinMatrices.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Mathematics/Interpolation.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace GameEngine
{
namespace Engine::Renderer
{

double WrapClipTime(double time, float32 lapStart, float32 lapEnd)
{
    const double lapDuration = static_cast<double>(lapEnd) - lapStart;
    if (!std::isfinite(time) || !std::isfinite(lapDuration) || lapDuration <= 0.0)
        return lapStart;
    if (time < lapEnd)
        return time;
    return lapStart + std::fmod(time - lapStart, lapDuration);
}

namespace
{

glm::mat4 BuildLocalTRS(const glm::vec3& t, const glm::quat& r, const glm::vec3& s)
{
    return glm::translate(glm::mat4(1.0f), t) * glm::mat4_cast(r) * glm::scale(glm::mat4(1.0f), s);
}

void StoreColumnMajor(const glm::mat4& matrix, float* out)
{
    std::memcpy(out, glm::value_ptr(matrix), 16 * sizeof(float));
}

// Initialize the workspace pose to the skeleton's rest TRS and reset the
// Changed* arrays. Shared between the regular and retargeted sample paths.
void InitPoseToRest(const SkeletonData& skeleton, PoseSampleWorkspace& ws)
{
    const uint32 bones = skeleton.BoneCount;
    ws.Pose.clear();
    ws.Pose.resize(bones);
    if (skeleton.RestTranslation.size() == bones * 3u &&
        skeleton.RestRotation.size() == bones * 4u &&
        skeleton.RestScale.size() == bones * 3u)
    {
        for (uint32 i = 0; i < bones; ++i)
        {
            ws.Pose[i].t = glm::vec3(skeleton.RestTranslation[i * 3 + 0],
                                     skeleton.RestTranslation[i * 3 + 1],
                                     skeleton.RestTranslation[i * 3 + 2]);
            ws.Pose[i].r = glm::quat(skeleton.RestRotation[i * 4 + 3],
                                     skeleton.RestRotation[i * 4 + 0],
                                     skeleton.RestRotation[i * 4 + 1],
                                     skeleton.RestRotation[i * 4 + 2]);
            ws.Pose[i].s = glm::vec3(skeleton.RestScale[i * 3 + 0],
                                     skeleton.RestScale[i * 3 + 1],
                                     skeleton.RestScale[i * 3 + 2]);
        }
    }
    ws.ChangedTranslation.assign(bones, 0u);
    ws.ChangedRotation.assign(bones, 0u);
    ws.ChangedScale.assign(bones, 0u);
}

} // namespace

void SampleAnimationPose(const SkeletonData& skeleton, const AnimationClip* clip,
                         std::span<const uint32> channelBones, float time,
                         std::vector<float>* outNodeWorldMatrices, std::vector<float>* outCompactSkinMatrices,
                         PoseSampleWorkspace& workspace)
{
    const uint32 bones = skeleton.BoneCount;
    if (bones == 0)
    {
        if (outNodeWorldMatrices)
            outNodeWorldMatrices->clear();
        if (outCompactSkinMatrices)
            outCompactSkinMatrices->clear();
        return;
    }

    SampleLocalAnimationPose(skeleton, clip, channelBones, time, workspace);
    ::GameEngine::Animation::BuildPoseToSkinMatrices(skeleton, outNodeWorldMatrices, outCompactSkinMatrices, workspace);
}

// The bones that no channel writes keep their rest transform. A channel past the end of `channelBones`, or bound to
// UINT32_MAX or to a bone past the skeleton, writes nothing.
void SampleLocalAnimationPose(const SkeletonData& skeleton, const AnimationClip* clip,
                              std::span<const uint32> channelBones, float time, PoseSampleWorkspace& workspace)
{
    const uint32 bones = skeleton.BoneCount;
    // Prepare workspace vectors (clear + resize retains capacity after first call).
    workspace.Pose.clear();
    workspace.Pose.resize(bones);
    if (skeleton.RestTranslation.size() == bones * 3u &&
        skeleton.RestRotation.size() == bones * 4u &&
        skeleton.RestScale.size() == bones * 3u)
    {
        for (uint32 boneIndex = 0; boneIndex < bones; ++boneIndex)
        {
            workspace.Pose[boneIndex].t = glm::vec3(skeleton.RestTranslation[boneIndex * 3 + 0],
                                                    skeleton.RestTranslation[boneIndex * 3 + 1],
                                                    skeleton.RestTranslation[boneIndex * 3 + 2]);
            workspace.Pose[boneIndex].r = glm::quat(skeleton.RestRotation[boneIndex * 4 + 3],
                                                    skeleton.RestRotation[boneIndex * 4 + 0],
                                                    skeleton.RestRotation[boneIndex * 4 + 1],
                                                    skeleton.RestRotation[boneIndex * 4 + 2]);
            workspace.Pose[boneIndex].s = glm::vec3(skeleton.RestScale[boneIndex * 3 + 0],
                                                    skeleton.RestScale[boneIndex * 3 + 1],
                                                    skeleton.RestScale[boneIndex * 3 + 2]);
        }
    }

    workspace.ChangedTranslation.clear();
    workspace.ChangedTranslation.resize(bones, 0u);
    workspace.ChangedRotation.clear();
    workspace.ChangedRotation.resize(bones, 0u);
    workspace.ChangedScale.clear();
    workspace.ChangedScale.resize(bones, 0u);

    if (clip)
    {
        const auto& channels = clip->GetChannels();
        const size_t boundChannels = std::min(channels.size(), channelBones.size());
        for (size_t channelIndex = 0; channelIndex < boundChannels; ++channelIndex)
        {
            const AnimChannel& channel = channels[channelIndex];
            const uint32 bone = channelBones[channelIndex];
            if (channel.path == AnimPath::MorphWeight || bone >= bones || channel.keys.empty())
                continue;
            SampleBoneChannel(channel, time, workspace.Pose[bone]);
            if (channel.path == AnimPath::Translation)
                workspace.ChangedTranslation[bone] = 1u;
            else if (channel.path == AnimPath::Scale)
                workspace.ChangedScale[bone] = 1u;
            else
                workspace.ChangedRotation[bone] = 1u;
        }
    }
}

void BlendLocalPoses(PoseSampleWorkspace& current,
                     const PoseSampleWorkspace& previous,
                     float32 alpha)
{
    const uint32 n = static_cast<uint32>(std::min(current.Pose.size(), previous.Pose.size()));
    const float w = Math::Clamp01(alpha);
    for (uint32 i = 0; i < n; ++i)
    {
        current.Pose[i].t = glm::mix(previous.Pose[i].t, current.Pose[i].t, w);
        current.Pose[i].r = glm::slerp(previous.Pose[i].r, current.Pose[i].r, w);
        current.Pose[i].s = glm::mix(previous.Pose[i].s, current.Pose[i].s, w);
        if (i < current.ChangedTranslation.size())
            current.ChangedTranslation[i] = 1u;
        if (i < current.ChangedRotation.size())
            current.ChangedRotation[i] = 1u;
        if (i < current.ChangedScale.size())
            current.ChangedScale[i] = 1u;
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
