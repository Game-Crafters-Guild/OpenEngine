#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/ClipSampling.h"
#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Humanoid/HumanoidRigEdit.h"
#include "Animation/Skeleton/SkeletonData.h"

#include "AssetCore/GUID.h"
#include "Mathematics/Quaternion.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Animation;

namespace
{

constexpr float kPi = 3.14159265358979323846f;

void FillRig(HumanoidRig& rig)
{
    auto& bm = rig.BoneMapMutable();
    bm.clear();
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Hips;
        m.SourceBoneName = "src:Hips";
        bm.push_back(m);
    }
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Spine;
        m.SourceBoneName = "src:Spine";
        bm.push_back(m);
    }
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Head;
        m.SourceBoneName = "src:Head";
        bm.push_back(m);
    }
}

} // namespace

TEST(HumanoidRigEditClipBake, AppliesPerBoneRotationsAtRequestedTime)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRig(rig);

    AnimationClip clip(GUID(), std::filesystem::path("test://edit.clip"));
    {
        std::vector<AnimChannel> channels;

        AnimChannel spine;
        spine.targetName = "src:Spine";
        spine.path = AnimPath::Rotation;
        spine.interp = AnimInterp::Linear;

        const float halfRad = (30.0f * kPi / 180.0f) * 0.5f;
        AnimKeyframe k0{};
        k0.time = 0.0f;
        k0.rotation[0] = 0.0f;
        k0.rotation[1] = 0.0f;
        k0.rotation[2] = 0.0f;
        k0.rotation[3] = 1.0f;
        AnimKeyframe k1{};
        k1.time = 1.0f;
        k1.rotation[0] = std::sin(halfRad);
        k1.rotation[1] = 0.0f;
        k1.rotation[2] = 0.0f;
        k1.rotation[3] = std::cos(halfRad);
        spine.keys.push_back(k0);
        spine.keys.push_back(k1);
        channels.push_back(spine);

        clip.SetChannelsAndDurationForTest(channels, 1.0f);
    }

    SkeletonData skel;
    const int updated = BakeRetargetPoseFromClipFrame(rig, clip, skel, 1.0f, 5.0f);
    EXPECT_EQ(updated, 1);

    EXPECT_NEAR(rig.BoneMap()[0].RetargetPoseRotation.GetGLM().w, 1.0f, 1e-5f);
    const float halfRadCheck = (30.0f * kPi / 180.0f) * 0.5f;
    EXPECT_NEAR(rig.BoneMap()[1].RetargetPoseRotation.GetGLM().w, std::cos(halfRadCheck), 1e-3f);
    EXPECT_NEAR(rig.BoneMap()[1].RetargetPoseRotation.GetGLM().x, std::sin(halfRadCheck), 1e-3f);
    EXPECT_NEAR(rig.BoneMap()[2].RetargetPoseRotation.GetGLM().w, 1.0f, 1e-5f);
}

TEST(HumanoidRigEditClipBake, SnapsToIdentityWhenWithinEpsilon)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRig(rig);

    AnimationClip clip(GUID(), std::filesystem::path("test://edit.clip"));
    {
        std::vector<AnimChannel> channels;
        AnimChannel hips;
        hips.targetName = "src:Hips";
        hips.path = AnimPath::Rotation;
        hips.interp = AnimInterp::Linear;
        const float halfRad = (1.0f * kPi / 180.0f) * 0.5f;
        AnimKeyframe k{};
        k.time = 0.0f;
        k.rotation[0] = std::sin(halfRad);
        k.rotation[1] = 0.0f;
        k.rotation[2] = 0.0f;
        k.rotation[3] = std::cos(halfRad);
        hips.keys.push_back(k);
        channels.push_back(hips);
        clip.SetChannelsAndDurationForTest(channels, 0.0f);
    }

    SkeletonData skel;
    BakeRetargetPoseFromClipFrame(rig, clip, skel, 0.0f, 5.0f);

    EXPECT_NEAR(rig.BoneMap()[0].RetargetPoseRotation.GetGLM().w, 1.0f, 1e-5f);
}

TEST(HumanoidRigEditClipBake, EmptyClipLeavesRigUnchanged)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRig(rig);
    rig.BoneMapMutable()[1].RetargetPoseRotation = Mathematics::Quaternion(0.7071f, 0.7071f, 0.0f, 0.0f);

    AnimationClip clip(GUID(), std::filesystem::path("test://edit.clip"));
    SkeletonData skel;
    const int updated = BakeRetargetPoseFromClipFrame(rig, clip, skel, 0.5f, 5.0f);
    EXPECT_EQ(updated, 0);

    // Bone 1's manually-set rotation must persist (no clip channels means
    // the helper never wrote to it).
    EXPECT_NEAR(rig.BoneMap()[1].RetargetPoseRotation.GetGLM().w, 0.7071f, 1e-3f);
    EXPECT_NEAR(rig.BoneMap()[1].RetargetPoseRotation.GetGLM().x, 0.7071f, 1e-3f);
}

namespace
{

AnimChannel TurnAboutX(const char* name, uint32 boneIndex, float degrees)
{
    AnimChannel channel;
    channel.targetName = name;
    channel.boneIndex = boneIndex;
    channel.path = AnimPath::Rotation;
    channel.interp = AnimInterp::Linear;
    const float halfRad = (degrees * kPi / 180.0f) * 0.5f;
    AnimKeyframe k{};
    k.rotation[0] = std::sin(halfRad);
    k.rotation[3] = std::cos(halfRad);
    channel.keys.push_back(k);
    return channel;
}

} // namespace

// Two rows name one repeated bone name (a digit name on both hands). Each row
// reads the channel of its own bone, whatever the channel order.
TEST(HumanoidRigEditClipBake, RepeatedBoneNameRowsReadTheirOwnChannel)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    auto& bm = rig.BoneMapMutable();
    bm.push_back({HumanBone::LeftThumbProximal, "Thumb_01", ~0u, Mathematics::Quaternion::Identity(), 0});
    bm.push_back({HumanBone::RightThumbProximal, "Thumb_01", ~0u, Mathematics::Quaternion::Identity(), 1});

    SkeletonData skel;
    skel.BoneCount = 2;
    skel.BoneNames = {"Thumb_01", "Thumb_01"};
    skel.BuildBoneNameLookup();

    AnimationClip clip(GUID(), std::filesystem::path("test://edit.clip"));
    clip.SetChannelsAndDurationForTest({TurnAboutX("Thumb_01", 1, 60.0f), TurnAboutX("Thumb_01", 0, 30.0f)}, 0.0f);

    EXPECT_EQ(BakeRetargetPoseFromClipFrame(rig, clip, skel, 0.0f, 5.0f), 2);
    EXPECT_NEAR(rig.BoneMap()[0].RetargetPoseRotation.GetGLM().w, std::cos(15.0f * kPi / 180.0f), 1e-3f);
    EXPECT_NEAR(rig.BoneMap()[1].RetargetPoseRotation.GetGLM().w, std::cos(30.0f * kPi / 180.0f), 1e-3f);
}

// A hand row that the clip-frame bake writes loses the retarget bake's record, so
// RetargetNode uses it as written and does not pair it.
TEST(HumanoidRigEditClipBake, HandRowItWritesIsUsedAsWritten)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    HumanoidBoneMapping hand{HumanBone::LeftHand, "Hand_L", 0, Mathematics::Quaternion::Identity()};
    hand.HandTurnSource = HandTurn::Fingers;
    rig.BoneMapMutable().push_back(hand);

    SkeletonData skel;
    skel.BoneCount = 1;
    skel.BoneNames = {"Hand_L"};
    skel.BuildBoneNameLookup();

    AnimationClip clip(GUID(), std::filesystem::path("test://edit.clip"));
    clip.SetChannelsAndDurationForTest({TurnAboutX("Hand_L", 0, 40.0f)}, 0.0f);

    EXPECT_EQ(BakeRetargetPoseFromClipFrame(rig, clip, skel, 0.0f, 5.0f), 1);
    EXPECT_EQ(rig.BoneMap()[0].HandTurnSource, HandTurn::AsWritten);
}

namespace
{

// A spine that turns about X from 30 to 120 degrees between t = 0 and t = 1, with flat tangents.
AnimChannel SpineTurn(AnimInterp interp)
{
    AnimChannel spine = TurnAboutX("src:Spine", 0, 30.0f);
    spine.interp = interp;
    AnimKeyframe last = TurnAboutX("src:Spine", 0, 120.0f).keys.front();
    last.time = 1.0f;
    spine.keys.push_back(last);
    return spine;
}

// Bakes the spine row of a rig from `spine` at `time` and returns the row's rotation.
glm::quat BakeSpine(const AnimChannel& spine, float time)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRig(rig);
    AnimationClip clip(GUID(), std::filesystem::path("test://edit.clip"));
    clip.SetChannelsAndDurationForTest({spine}, 1.0f);
    SkeletonData skel;
    EXPECT_EQ(BakeRetargetPoseFromClipFrame(rig, clip, skel, time, 0.01f), 1);
    return rig.BoneMap()[1].RetargetPoseRotation.GetGLM();
}

// The angle in degrees between two rotations; q and -q are one rotation.
float DegreesBetween(const glm::quat& a, const glm::quat& b)
{
    const float d = std::min(1.0f, std::fabs(glm::dot(glm::normalize(a), glm::normalize(b))));
    return 2.0f * std::acos(d) * 180.0f / kPi;
}

} // namespace

// Between two stepped keys playback holds the first key; the bake reads the same pose.
TEST(HumanoidRigEditClipBake, SteppedRotationBetweenKeysBakesThePosePlaybackShows)
{
    const AnimChannel spine = SpineTurn(AnimInterp::Step);
    PoseSampleWorkspace::TRS played;
    SampleBoneChannel(spine, 0.5f, played);

    EXPECT_LT(DegreesBetween(BakeSpine(spine, 0.5f), played.r), 0.05f);
    EXPECT_LT(DegreesBetween(played.r, glm::angleAxis(30.0f * kPi / 180.0f, glm::vec3(1, 0, 0))), 0.05f);
}

// Between two curved keys with flat tangents playback eases out of the first key; the bake reads the same pose.
TEST(HumanoidRigEditClipBake, CurvedRotationBetweenKeysBakesThePosePlaybackShows)
{
    const AnimChannel spine = SpineTurn(AnimInterp::CubicSpline);
    PoseSampleWorkspace::TRS played;
    SampleBoneChannel(spine, 0.25f, played);

    EXPECT_LT(DegreesBetween(BakeSpine(spine, 0.25f), played.r), 0.05f);
    // Eased, not linear: the linear pose at t = 0.25 is 52.5 degrees.
    EXPECT_GT(DegreesBetween(played.r, glm::angleAxis(52.5f * kPi / 180.0f, glm::vec3(1, 0, 0))), 5.0f);
}
