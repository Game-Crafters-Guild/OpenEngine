#include "Animation/Humanoid/HumanoidRigEdit.h"

#include "Animation/AnimationClip.h"
#include "Animation/ClipSampling.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Mathematics/Interpolation.h"
#include "Types/FlatMap.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>

namespace GameEngine
{
namespace Animation
{

namespace
{

constexpr float kRigEditPi = 3.14159265358979323846f;
constexpr float kRigEditRadToDeg = 180.0f / kRigEditPi;

// Snap-to-identity threshold guard so retargeting math treats T-pose-ish
// captures as "no fix-up". Mirrors HumanoidImport::BakeRetargetPoseFromAPose.
bool IsWithinIdentity(const glm::quat& q, float epsilonDeg)
{
    const float w = Math::Clamp01(std::fabs(q.w));
    const float angleRad = 2.0f * std::acos(w);
    return angleRad * kRigEditRadToDeg < epsilonDeg;
}

} // namespace

void ForceRetargetPoseToIdentity(HumanoidRig& rig)
{
    auto& bm = rig.BoneMapMutable();
    for (auto& m : bm)
    {
        m.RetargetPoseRotation = Mathematics::Quaternion::Identity();
        m.HandTurnSource = HandTurn::AsWritten;
    }
}

void CaptureRetargetPoseFromPreview(HumanoidRig& rig,
                                    const std::vector<Mathematics::Quaternion>& localRotations,
                                    float epsilonDeg)
{
    auto& bm = rig.BoneMapMutable();
    if (localRotations.size() != bm.size())
        return;

    for (size_t i = 0; i < bm.size(); ++i)
    {
        const glm::quat& q = localRotations[i].GetGLM();
        if (IsWithinIdentity(q, epsilonDeg))
            bm[i].RetargetPoseRotation = Mathematics::Quaternion::Identity();
        else
            bm[i].RetargetPoseRotation = localRotations[i];
        bm[i].HandTurnSource = HandTurn::AsWritten;
    }
}

bool SourceNameRepeats(const HumanoidRig& rig, const HumanoidBoneMapping& mapping)
{
    if (mapping.SourceBoneOccurrence != 0)
        return true;
    for (const auto& m : rig.BoneMap())
        if (m.Canonical != mapping.Canonical && m.SourceBoneName == mapping.SourceBoneName)
            return true;
    return false;
}

bool SetSourceBoneOccurrence(HumanoidRig& rig, HumanBone canonical, uint32 occurrence)
{
    for (auto& m : rig.BoneMapMutable())
    {
        if (m.Canonical != canonical)
            continue;
        if (m.SourceBoneOccurrence == occurrence)
            return false;
        m.SourceBoneOccurrence = occurrence;
        m.CachedSourceIndex = ~0u;
        return true;
    }
    return false;
}

int BakeRetargetPoseFromClipFrame(HumanoidRig& rig,
                                  const AnimationClip& clip,
                                  const SkeletonData& skel,
                                  float timeSeconds,
                                  float epsilonDeg)
{
    auto& bm = rig.BoneMapMutable();
    if (bm.empty() || clip.GetChannels().empty())
        return 0;

    // Index the clip's rotation channels by target name once. The clip is
    // small (typ. < 200 channels) and this saves an O(N*M) string-compare in
    // the per-mapping loop below. A repeated name keeps every channel.
    FlatMap<std::string, std::vector<const AnimChannel*>> rotByName;
    for (const auto& ch : clip.GetChannels())
    {
        if (ch.path != AnimPath::Rotation)
            continue;
        if (!ch.targetName.empty())
            rotByName.GetOrInsert(ch.targetName).push_back(&ch);
    }

    int updated = 0;
    for (auto& m : bm)
    {
        if (m.SourceBoneName.empty())
            continue;
        const std::vector<const AnimChannel*>* channels = rotByName.Find(m.SourceBoneName);
        if (!channels)
            continue;

        // The channel of the row's own bone (its boneIndex is a skeleton
        // index), else the first channel of the name.
        const uint32 bone = rig.ResolveSourceBone(m, skel);
        const AnimChannel* channel = channels->front();
        for (const AnimChannel* candidate : *channels)
            if (candidate->boneIndex == bone)
                channel = candidate;

        PoseSampleWorkspace::TRS local;
        SampleBoneChannel(*channel, timeSeconds, local);
        const glm::quat& sampled = local.r;
        if (IsWithinIdentity(sampled, epsilonDeg))
            m.RetargetPoseRotation = Mathematics::Quaternion::Identity();
        else
            m.RetargetPoseRotation = Mathematics::Quaternion(sampled.w, sampled.x, sampled.y, sampled.z);
        m.HandTurnSource = HandTurn::AsWritten;
        ++updated;
    }
    return updated;
}

} // namespace Animation
} // namespace GameEngine
