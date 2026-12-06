#include <gtest/gtest.h>

#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Humanoid/HumanoidRigEdit.h"

#include "AssetCore/GUID.h"
#include "Mathematics/Quaternion.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cmath>
#include <filesystem>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Animation;

namespace
{

constexpr float kPi = 3.14159265358979323846f;

void FillRigForEditTests(HumanoidRig& rig)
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

TEST(HumanoidRigEdit, ForceRetargetPoseToIdentity_ResetsAllRotationsToIdentity)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRigForEditTests(rig);
    rig.BoneMapMutable()[0].RetargetPoseRotation = Mathematics::Quaternion(0.7071f, 0.7071f, 0.0f, 0.0f);
    rig.BoneMapMutable()[1].RetargetPoseRotation = Mathematics::Quaternion(0.5f, 0.5f, 0.5f, 0.5f);
    rig.BoneMapMutable()[2].RetargetPoseRotation = Mathematics::Quaternion(0.9f, 0.0f, 0.4359f, 0.0f);

    ForceRetargetPoseToIdentity(rig);

    for (const auto& m : rig.BoneMap())
    {
        EXPECT_NEAR(m.RetargetPoseRotation.GetGLM().w, 1.0f, 1e-5f);
        EXPECT_NEAR(m.RetargetPoseRotation.GetGLM().x, 0.0f, 1e-5f);
        EXPECT_NEAR(m.RetargetPoseRotation.GetGLM().y, 0.0f, 1e-5f);
        EXPECT_NEAR(m.RetargetPoseRotation.GetGLM().z, 0.0f, 1e-5f);
    }
}

TEST(HumanoidRigEdit, CapturePoseFromPreview_StampsNonIdentityRotations)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRigForEditTests(rig);

    std::vector<Mathematics::Quaternion> capture(rig.BoneMap().size());
    capture[0] = Mathematics::Quaternion::Identity();
    // 30 deg around X.
    const float halfRad = (30.0f * kPi / 180.0f) * 0.5f;
    capture[1] = Mathematics::Quaternion(std::cos(halfRad), std::sin(halfRad), 0.0f, 0.0f);
    capture[2] = Mathematics::Quaternion::Identity();

    CaptureRetargetPoseFromPreview(rig, capture, 5.0f);

    EXPECT_FLOAT_EQ(rig.BoneMap()[0].RetargetPoseRotation.GetGLM().w, 1.0f);
    // Bone 1 should retain a non-identity rotation (>5 deg from identity).
    EXPECT_LT(rig.BoneMap()[1].RetargetPoseRotation.GetGLM().w, 0.99f);
    EXPECT_FLOAT_EQ(rig.BoneMap()[2].RetargetPoseRotation.GetGLM().w, 1.0f);
}

TEST(HumanoidRigEdit, CapturePoseFromPreview_SnapsSmallRotationsToIdentity)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRigForEditTests(rig);

    std::vector<Mathematics::Quaternion> capture(rig.BoneMap().size());
    // 1 deg around X — within the 5 deg snap threshold.
    const float halfRad = (1.0f * kPi / 180.0f) * 0.5f;
    capture[0] = Mathematics::Quaternion(std::cos(halfRad), std::sin(halfRad), 0.0f, 0.0f);
    capture[1] = Mathematics::Quaternion::Identity();
    capture[2] = Mathematics::Quaternion::Identity();

    CaptureRetargetPoseFromPreview(rig, capture, 5.0f);

    // All snapped to identity.
    for (const auto& m : rig.BoneMap())
    {
        EXPECT_NEAR(m.RetargetPoseRotation.GetGLM().w, 1.0f, 1e-5f);
    }
}

TEST(HumanoidRigEdit, CapturePoseFromPreview_RejectsMismatchedSize)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://edit.humanoidrig.json"));
    FillRigForEditTests(rig);
    // Stash original rotations.
    auto originals = rig.BoneMap();

    std::vector<Mathematics::Quaternion> tooShort(2);
    tooShort[0] = Mathematics::Quaternion(0.7071f, 0.0f, 0.7071f, 0.0f);
    tooShort[1] = Mathematics::Quaternion(0.7071f, 0.7071f, 0.0f, 0.0f);

    CaptureRetargetPoseFromPreview(rig, tooShort, 5.0f);

    for (size_t i = 0; i < rig.BoneMap().size(); ++i)
    {
        EXPECT_EQ(rig.BoneMap()[i].RetargetPoseRotation.GetGLM().w, originals[i].RetargetPoseRotation.GetGLM().w);
    }
}

// BakeRetargetPoseFromClipFrame depends on AnimationClip::Load + the Engine
// library's Asset I/O surface. Coverage for the bake helper lives in
// Engine/Tests/HumanoidRigEditClipBakeTests.cpp where the Engine library is
// already linked. Keep the Animation-module test executable a pure
// data-and-math suite.

// The inspector's Bone # field: shown for a repeated name or a later bone of a name; a
// commit writes the occurrence and clears the cached index; an equal value writes nothing.
TEST(HumanoidRigEdit, SourceBoneOccurrence_ShownForARepeatedName_SetOnlyWhenItChanges)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://occurrence.humanoidrig.json"));
    rig.BoneMapMutable() = {
        {HumanBone::LeftThumbProximal, "Thumb_01", 1, Mathematics::Quaternion::Identity(), 0},
        {HumanBone::RightThumbProximal, "Thumb_01", 3, Mathematics::Quaternion::Identity(), 0},
        {HumanBone::Head, "Head", 5, Mathematics::Quaternion::Identity(), 0}};
    EXPECT_TRUE(SourceNameRepeats(rig, rig.BoneMap()[0]));
    EXPECT_FALSE(SourceNameRepeats(rig, rig.BoneMap()[2]));

    EXPECT_FALSE(SetSourceBoneOccurrence(rig, HumanBone::RightThumbProximal, 0)) << "an equal value writes nothing";
    EXPECT_EQ(rig.BoneMap()[1].CachedSourceIndex, 3u);
    EXPECT_FALSE(SetSourceBoneOccurrence(rig, HumanBone::Hips, 1)) << "the rig has no Hips row";
    EXPECT_TRUE(SetSourceBoneOccurrence(rig, HumanBone::RightThumbProximal, 1));
    EXPECT_EQ(rig.BoneMap()[1].SourceBoneOccurrence, 1u);
    EXPECT_EQ(rig.BoneMap()[1].CachedSourceIndex, ~0u);

    rig.BoneMapMutable()[1].SourceBoneName = "Thumb_02";
    EXPECT_TRUE(SourceNameRepeats(rig, rig.BoneMap()[1])) << "a row that maps a later bone of its name";
    EXPECT_FALSE(SourceNameRepeats(rig, rig.BoneMap()[0])) << "no other row maps its name";
}
