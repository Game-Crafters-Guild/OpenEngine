#include <gtest/gtest.h>

#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidNameMatcher.h"
#include "Animation/Skeleton/SkeletonProfile.h"
#include "AssetCore/GUID.h"
#include "StagedTestPaths.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Animation;

namespace
{

// Mixamo bone-name fixture (the prefix style).
const std::vector<std::string>& MixamoBones()
{
    static const std::vector<std::string> bones = {
        "mixamorig:Hips",
        "mixamorig:Spine",
        "mixamorig:Spine1",
        "mixamorig:Spine2",
        "mixamorig:Neck",
        "mixamorig:Head",
        "mixamorig:LeftShoulder",
        "mixamorig:LeftArm",
        "mixamorig:LeftForeArm",
        "mixamorig:LeftHand",
        "mixamorig:RightShoulder",
        "mixamorig:RightArm",
        "mixamorig:RightForeArm",
        "mixamorig:RightHand",
        "mixamorig:LeftUpLeg",
        "mixamorig:LeftLeg",
        "mixamorig:LeftFoot",
        "mixamorig:LeftToeBase",
        "mixamorig:RightUpLeg",
        "mixamorig:RightLeg",
        "mixamorig:RightFoot",
        "mixamorig:RightToeBase",
    };
    return bones;
}

// Synty bone-name fixture (no prefix; numeric suffixes).
const std::vector<std::string>& SyntyBones()
{
    static const std::vector<std::string> bones = {
        "Hips",
        "Spine_01",
        "Spine_02",
        "Spine_03",
        "Neck_01",
        "Head",
        "Shoulder_L",
        "UpperArm_L",
        "LowerArm_L",
        "Hand_L",
        "Shoulder_R",
        "UpperArm_R",
        "LowerArm_R",
        "Hand_R",
        "UpperLeg_L",
        "LowerLeg_L",
        "Foot_L",
        "Toes_L",
        "UpperLeg_R",
        "LowerLeg_R",
        "Foot_R",
        "Toes_R",
    };
    return bones;
}

// BlenRig 6 / TLOU / Ellie-style bone-name fixture. Auto-Rig Pro and
// BlenRig prefix every bone with a control-rig namespace (FK-/CTR-/IK-/
// MSTR-/DEF-/STR-/...). The deform-affecting FK chain is what artists
// animate on. The matcher must recognise these via separator-class `-`
// support; Phase B4 added BlenRig coverage to support .blend files
// authored against Auto-Rig Pro / BlenRig presets (the Ellie pose-library
// bundle from plan-blender §6).
const std::vector<std::string>& BlenRigBones()
{
    static const std::vector<std::string> bones = {
        // Centerline (BlenRig style, FK-prefixed + a hip-centroid bone).
        "Hip_Center",
        "MSTR-Spine_Hips",
        "MSTR-Spine_Torso",
        "FK-Spine",
        "FK-Chest",
        "FK-Neck",
        "FK-Head",
        // Left arm.
        "FK-Shoulder.L",
        "FK-UpperArm.L",
        "FK-Forearm.L",
        "FK-Wrist.L",
        // Right arm.
        "FK-Shoulder.R",
        "FK-UpperArm.R",
        "FK-Forearm.R",
        "FK-Wrist.R",
        // Left leg. BlenRig wraps the foot bone in a `W-` (world-space)
        // helper namespace; the matcher has to peel it off.
        "FK-Thigh.L",
        "FK-Knee.L",
        "FK-W-Foot.L",
        "FK-Toes.L",
        // Right leg.
        "FK-Thigh.R",
        "FK-Knee.R",
        "FK-W-Foot.R",
        "FK-Toes.R",
        // Some rig-control bones that shouldn't pollute body matches but
        // *might* appear earlier in the skeleton's bone order than the FK
        // chain. The matcher's first-match-wins iteration claims sources
        // in skeleton order, so we list these last so the FK names win;
        // a real Ellie skeleton interleaves them but BlenRig 6 places
        // FK chain ahead in the bone hierarchy.
        "DEF-Wrist.L",
        "DEF-Wrist.R",
        "IK-MSTR-Wrist.L",
        "IK-MSTR-Wrist.R",
        "STR-Wrist.L",
        "STR-Wrist.R",
        "STR-Head",
    };
    return bones;
}

// MetaHuman bone-name fixture (lowercase, _l/_r suffix).
const std::vector<std::string>& MetaHumanBones()
{
    static const std::vector<std::string> bones = {
        "pelvis",
        "spine_01",
        "spine_02",
        "spine_03",
        "neck_01",
        "head",
        "clavicle_l",
        "upperarm_l",
        "lowerarm_l",
        "hand_l",
        "clavicle_r",
        "upperarm_r",
        "lowerarm_r",
        "hand_r",
        "thigh_l",
        "calf_l",
        "foot_l",
        "ball_l",
        "thigh_r",
        "calf_r",
        "foot_r",
        "ball_r",
    };
    return bones;
}

// Parents of a skeleton with no hierarchy: every bone is a root.
std::vector<int32> NoParents(const std::vector<std::string>& names)
{
    return std::vector<int32>(names.size(), -1);
}

// Parents of the Mixamo, Synty and MetaHuman fixtures (one bone order): spine,
// neck and head in a line, arms under the upper spine, legs under the hips.
const std::vector<int32> kBodyParents = {-1, 0, 1, 2, 3, 4, 3, 6, 7, 8, 3, 10, 11, 12, 0, 14, 15, 16, 0, 18, 19, 20};

// Parents of the BlenRig fixture: the FK body, a DEF wrist beside each FK wrist,
// IK wrists as roots, STR helpers under the FK wrists and head.
const std::vector<int32> kBlenRigParents = {-1, -1, 1, 0, 3, 4, 5, 4, 7, 8, 9, 4, 11, 12, 13, 0, 15, 16, 17,
                                            0, 19, 20, 21, 9, 13, -1, -1, 10, 14, 6};

// The engine's shipped humanoid profile, staged beside the test executable.
std::filesystem::path StandardProfilePath()
{
    return TestPaths::ExecutableDirectory() / "Assets" / "SkeletonProfiles" / "HumanoidStandard.profile.json";
}

// Loads the shipped profile; null when it does not load (the profile logs its path).
std::unique_ptr<SkeletonProfile> LoadStandardProfile()
{
    auto profile = std::make_unique<SkeletonProfile>(GUID(), StandardProfilePath());
    if (!profile->Load())
    {
        return nullptr;
    }
    return profile;
}

// The shipped profile, loaded once; null when it does not load. A test asserts it before MatchStandard.
const SkeletonProfile* StandardProfile()
{
    static const std::unique_ptr<SkeletonProfile> profile = LoadStandardProfile();
    return profile.get();
}

HumanoidNameMatcher::Result MatchStandard(const HumanoidNameMatcher& matcher, const std::vector<std::string>& names,
                                          const std::vector<int32>& parents)
{
    return matcher.MatchSkeleton(names, parents, *StandardProfile());
}

// Every slot maps to the same bone with the hierarchy as with none (the first match).
void ExpectSameAsFirstMatch(const HumanoidNameMatcher& matcher, const std::vector<std::string>& names,
                            const std::vector<int32>& parents)
{
    ASSERT_EQ(parents.size(), names.size()) << names.front();
    const auto withParents = MatchStandard(matcher, names, parents);
    const auto firstMatch = MatchStandard(matcher, names, {});
    ASSERT_EQ(withParents.Mappings.size(), firstMatch.Mappings.size()) << names.front();
    for (size_t i = 0; i < firstMatch.Mappings.size(); ++i)
    {
        EXPECT_EQ(withParents.Mappings[i].Canonical, firstMatch.Mappings[i].Canonical) << names.front();
        EXPECT_EQ(withParents.Mappings[i].SourceBoneName, firstMatch.Mappings[i].SourceBoneName) << names.front();
    }
}

const char* MappedName(const HumanoidNameMatcher::Result& result, HumanBone bone)
{
    const auto* m = result.Find(bone);
    return m ? m->SourceBoneName.c_str() : "<unmapped>";
}

} // namespace

TEST(HumanoidNameMatcherTest, MixamoMapsAllRequired)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    auto result = MatchStandard(matcher, MixamoBones(), NoParents(MixamoBones()));

    EXPECT_EQ(result.RequiredMatched, result.RequiredTotal)
        << "Mixamo coverage was " << result.RequiredMatched << "/" << result.RequiredTotal;

    auto check = [&](HumanBone bone, const char* expectedSource)
    {
        const auto* m = result.Find(bone);
        ASSERT_NE(m, nullptr) << "Mixamo missing canonical bone " << HumanBoneToString(bone);
        EXPECT_EQ(m->SourceBoneName, expectedSource);
    };

    check(HumanBone::Hips, "mixamorig:Hips");
    check(HumanBone::Spine, "mixamorig:Spine");
    check(HumanBone::Head, "mixamorig:Head");
    check(HumanBone::LeftUpperArm, "mixamorig:LeftArm");
    check(HumanBone::LeftLowerArm, "mixamorig:LeftForeArm");
    check(HumanBone::LeftHand, "mixamorig:LeftHand");
    check(HumanBone::RightUpperArm, "mixamorig:RightArm");
    check(HumanBone::LeftUpperLeg, "mixamorig:LeftUpLeg");
    check(HumanBone::LeftFoot, "mixamorig:LeftFoot");
}

TEST(HumanoidNameMatcherTest, SyntyMapsAllRequired)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    auto result = MatchStandard(matcher, SyntyBones(), NoParents(SyntyBones()));

    EXPECT_EQ(result.RequiredMatched, result.RequiredTotal)
        << "Synty coverage was " << result.RequiredMatched << "/" << result.RequiredTotal;

    auto check = [&](HumanBone bone, const char* expectedSource)
    {
        const auto* m = result.Find(bone);
        ASSERT_NE(m, nullptr) << "Synty missing canonical bone " << HumanBoneToString(bone);
        EXPECT_EQ(m->SourceBoneName, expectedSource);
    };

    check(HumanBone::Hips, "Hips");
    check(HumanBone::Spine, "Spine_01");
    check(HumanBone::Head, "Head");
    // Critical: Shoulder_L canonical = LeftShoulder; UpperArm_L canonical = LeftUpperArm.
    check(HumanBone::LeftShoulder, "Shoulder_L");
    check(HumanBone::LeftUpperArm, "UpperArm_L");
    check(HumanBone::LeftLowerArm, "LowerArm_L");
    check(HumanBone::LeftHand, "Hand_L");
    check(HumanBone::LeftUpperLeg, "UpperLeg_L");
    check(HumanBone::LeftFoot, "Foot_L");
}

TEST(HumanoidNameMatcherTest, MetaHumanMapsAllRequired)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    auto result = MatchStandard(matcher, MetaHumanBones(), NoParents(MetaHumanBones()));

    EXPECT_EQ(result.RequiredMatched, result.RequiredTotal)
        << "MetaHuman coverage was " << result.RequiredMatched << "/" << result.RequiredTotal;

    auto check = [&](HumanBone bone, const char* expectedSource)
    {
        const auto* m = result.Find(bone);
        ASSERT_NE(m, nullptr) << "MetaHuman missing canonical bone " << HumanBoneToString(bone);
        EXPECT_EQ(m->SourceBoneName, expectedSource);
    };

    check(HumanBone::Hips, "pelvis");
    check(HumanBone::Spine, "spine_01");
    check(HumanBone::Head, "head");
    check(HumanBone::LeftShoulder, "clavicle_l");
    check(HumanBone::LeftUpperArm, "upperarm_l");
    check(HumanBone::LeftLowerArm, "lowerarm_l");
    check(HumanBone::LeftHand, "hand_l");
    check(HumanBone::LeftUpperLeg, "thigh_l");
    check(HumanBone::LeftLowerLeg, "calf_l");
    check(HumanBone::LeftFoot, "foot_l");
}

TEST(HumanoidNameMatcherTest, BlenRigMapsAllRequired)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    auto result = MatchStandard(matcher, BlenRigBones(), NoParents(BlenRigBones()));

    EXPECT_EQ(result.RequiredMatched, result.RequiredTotal)
        << "BlenRig coverage was " << result.RequiredMatched << "/" << result.RequiredTotal;

    auto check = [&](HumanBone bone, const char* expectedSource)
    {
        const auto* m = result.Find(bone);
        ASSERT_NE(m, nullptr) << "BlenRig missing canonical bone " << HumanBoneToString(bone);
        EXPECT_EQ(m->SourceBoneName, expectedSource);
    };

    // Hips should be claimed by the dedicated centroid (Hip_Center) which
    // appears first in iteration order before MSTR-Spine_Hips.
    check(HumanBone::Hips, "Hip_Center");
    // Spine: MSTR-Spine_Hips is claimed by Hips first; MSTR-Spine_Torso
    // doesn't match (ends with Torso, not spine); FK-Spine wins as the
    // first remaining bone whose tail matches the Spine pattern.
    check(HumanBone::Spine, "FK-Spine");
    check(HumanBone::Head, "FK-Head");
    check(HumanBone::Neck, "FK-Neck");
    check(HumanBone::Chest, "FK-Chest");
    // Arms — FK chain (the user-authored animation channels target these).
    check(HumanBone::LeftShoulder,  "FK-Shoulder.L");
    check(HumanBone::LeftUpperArm,  "FK-UpperArm.L");
    check(HumanBone::LeftLowerArm,  "FK-Forearm.L");
    check(HumanBone::LeftHand,      "FK-Wrist.L");
    check(HumanBone::RightShoulder, "FK-Shoulder.R");
    check(HumanBone::RightUpperArm, "FK-UpperArm.R");
    check(HumanBone::RightLowerArm, "FK-Forearm.R");
    check(HumanBone::RightHand,     "FK-Wrist.R");
    // Legs — including the BlenRig "W-Foot" wrapper.
    check(HumanBone::LeftUpperLeg,  "FK-Thigh.L");
    check(HumanBone::LeftLowerLeg,  "FK-Knee.L");
    check(HumanBone::LeftFoot,      "FK-W-Foot.L");
    check(HumanBone::LeftToes,      "FK-Toes.L");
    check(HumanBone::RightUpperLeg, "FK-Thigh.R");
    check(HumanBone::RightLowerLeg, "FK-Knee.R");
    check(HumanBone::RightFoot,     "FK-W-Foot.R");
    check(HumanBone::RightToes,     "FK-Toes.R");
}

TEST(HumanoidNameMatcherTest, BlenRigSinglePatternResolution)
{
    // Sanity: every BlenRig bone naming convention should single-pattern-
    // match the right canonical when handed in isolation. This covers
    // the separator-`-` support added in B4.
    HumanoidNameMatcher matcher;
    EXPECT_EQ(matcher.Match("Hip_Center"),       HumanBone::Hips);
    EXPECT_EQ(matcher.Match("FK-UpperArm.L"),    HumanBone::LeftUpperArm);
    EXPECT_EQ(matcher.Match("FK-UpperArm.R"),    HumanBone::RightUpperArm);
    EXPECT_EQ(matcher.Match("FK-Forearm.L"),     HumanBone::LeftLowerArm);
    EXPECT_EQ(matcher.Match("FK-Wrist.L"),       HumanBone::LeftHand);
    EXPECT_EQ(matcher.Match("FK-Shoulder.L"),    HumanBone::LeftShoulder);
    EXPECT_EQ(matcher.Match("DEF-Wrist.L"),      HumanBone::LeftHand);
    EXPECT_EQ(matcher.Match("IK-MSTR-Wrist.L"),  HumanBone::LeftHand);
    EXPECT_EQ(matcher.Match("FK-Thigh.L"),       HumanBone::LeftUpperLeg);
    EXPECT_EQ(matcher.Match("FK-Knee.R"),        HumanBone::RightLowerLeg);
    EXPECT_EQ(matcher.Match("FK-W-Foot.L"),      HumanBone::LeftFoot);
    EXPECT_EQ(matcher.Match("FK-Toes.L"),        HumanBone::LeftToes);
    EXPECT_EQ(matcher.Match("FK-Spine"),         HumanBone::Spine);
    EXPECT_EQ(matcher.Match("FK-Chest"),         HumanBone::Chest);
    EXPECT_EQ(matcher.Match("FK-Head"),          HumanBone::Head);
    EXPECT_EQ(matcher.Match("FK-Neck"),          HumanBone::Neck);
}

TEST(HumanoidNameMatcherTest, SideSuffixVariantsAllResolve)
{
    HumanoidNameMatcher matcher;
    // L/R, Left/Right, prefix and suffix forms all work.
    EXPECT_EQ(matcher.Match("UpperArm_L"), HumanBone::LeftUpperArm);
    EXPECT_EQ(matcher.Match("UpperArm_R"), HumanBone::RightUpperArm);
    EXPECT_EQ(matcher.Match("L_UpperArm"), HumanBone::LeftUpperArm);
    EXPECT_EQ(matcher.Match("R_UpperArm"), HumanBone::RightUpperArm);
    EXPECT_EQ(matcher.Match("LeftUpperArm"), HumanBone::LeftUpperArm);
    EXPECT_EQ(matcher.Match("RightUpperArm"), HumanBone::RightUpperArm);
    EXPECT_EQ(matcher.Match("upperarm_l"), HumanBone::LeftUpperArm);
    EXPECT_EQ(matcher.Match("UPPERARM_R"), HumanBone::RightUpperArm);
    // "Bicep" and "Forearm" alternates (Maya/Adobe naming).
    EXPECT_EQ(matcher.Match("L_Bicep"), HumanBone::LeftUpperArm);
    EXPECT_EQ(matcher.Match("R_Forearm"), HumanBone::RightLowerArm);
}

// The side of a name that is no humanoid bone, such as a socket's bone, reads as Match reads the side of a limb.
TEST(HumanoidNameMatcherTest, SideOfReadsTheSideTokenOfAnyName)
{
    using NameSide = HumanoidNameMatcher::NameSide;
    EXPECT_EQ(HumanoidNameMatcher::SideOf("hand_R"), NameSide::Right);
    EXPECT_EQ(HumanoidNameMatcher::SideOf("hand_l"), NameSide::Left);
    EXPECT_EQ(HumanoidNameMatcher::SideOf("Weapon.L"), NameSide::Left);
    EXPECT_EQ(HumanoidNameMatcher::SideOf("RightGrip"), NameSide::Right);
    EXPECT_EQ(HumanoidNameMatcher::SideOf("HandL"), NameSide::Left);
    EXPECT_EQ(HumanoidNameMatcher::SideOf("Spine"), NameSide::None);
    EXPECT_EQ(HumanoidNameMatcher::SideOf("Ring"), NameSide::None) << "a letter inside a word is no token";
    EXPECT_EQ(HumanoidNameMatcher::SideOf("L_Hand_R"), NameSide::None) << "a name that states both sides";
}

TEST(HumanoidNameMatcherTest, NoMatchReturnsNone)
{
    HumanoidNameMatcher matcher;
    EXPECT_EQ(matcher.Match(""), HumanBone::None);
    EXPECT_EQ(matcher.Match("RandomNoiseBone"), HumanBone::None);
    EXPECT_EQ(matcher.Match("Cape_Anchor"), HumanBone::None);
    EXPECT_EQ(matcher.Match("Sword_Sheath_01"), HumanBone::None);
    EXPECT_EQ(matcher.Match("Bow_Hook"), HumanBone::None);
}

TEST(HumanoidNameMatcherTest, RootSpineRootHipPattern)
{
    HumanoidNameMatcher matcher;
    EXPECT_EQ(matcher.Match("Hips"), HumanBone::Hips);
    EXPECT_EQ(matcher.Match("hip"), HumanBone::Hips);
    EXPECT_EQ(matcher.Match("Pelvis"), HumanBone::Hips);
    EXPECT_EQ(matcher.Match("pelvis"), HumanBone::Hips);
}

TEST(HumanoidNameMatcherTest, SpineLevelDisambiguation)
{
    HumanoidNameMatcher matcher;
    // Spine vs Chest vs UpperChest by numeric level.
    EXPECT_EQ(matcher.Match("Spine"),     HumanBone::Spine);
    EXPECT_EQ(matcher.Match("Spine_01"),  HumanBone::Spine);
    EXPECT_EQ(matcher.Match("Spine1"),    HumanBone::Spine);
    EXPECT_EQ(matcher.Match("Spine_02"),  HumanBone::Chest);
    EXPECT_EQ(matcher.Match("Spine_03"),  HumanBone::UpperChest);
    EXPECT_EQ(matcher.Match("Chest"),     HumanBone::Chest);
    EXPECT_EQ(matcher.Match("UpperChest"),HumanBone::UpperChest);
}

// An attachment leaf whose name ends in a body name (`socket_hand_l`) hangs
// under the real hand. The hand slot takes the real hand on each side,
// with the leaf before or after the hand in the skeleton.
TEST(HumanoidNameMatcherTest, HandSlotTakesTheRealHandNotTheSocketUnderIt)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    // Left: the socket comes first. Right: the socket comes last.
    const std::vector<std::string> names = {"upperarm_l", "lowerarm_l", "socket_hand_l", "hand_l", "index_01_l",
                                            "upperarm_r", "lowerarm_r", "hand_r", "index_01_r", "socket_hand_r"};
    const auto a = MatchStandard(matcher, names, {-1, 0, 3, 1, 3, -1, 5, 6, 7, 7});
    EXPECT_STREQ(MappedName(a, HumanBone::LeftHand), "hand_l");
    EXPECT_STREQ(MappedName(a, HumanBone::RightHand), "hand_r");

    // Left: the socket comes last. Right: the socket comes first.
    const std::vector<std::string> mirrored = {"upperarm_l", "lowerarm_l", "hand_l", "socket_hand_l",
                                               "upperarm_r", "lowerarm_r", "socket_hand_r", "hand_r"};
    const auto b = MatchStandard(matcher, mirrored, {-1, 0, 1, 2, -1, 4, 7, 5});
    EXPECT_STREQ(MappedName(b, HumanBone::LeftHand), "hand_l");
    EXPECT_STREQ(MappedName(b, HumanBone::RightHand), "hand_r");
}

// The same rule holds for the foot under the lower leg and the head under the neck.
TEST(HumanoidNameMatcherTest, FootAndHeadSlotsTakeTheRealBoneNotTheSocketUnderIt)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    const std::vector<std::string> names = {"pelvis", "thigh_l", "calf_l", "socket_foot_l", "foot_l",
                                            "neck_01", "socket_head", "head"};
    const auto result = MatchStandard(matcher, names, {-1, 0, 1, 4, 2, 0, 7, 5});
    EXPECT_STREQ(MappedName(result, HumanBone::LeftFoot), "foot_l");
    EXPECT_STREQ(MappedName(result, HumanBone::Head), "head");
    EXPECT_STREQ(MappedName(result, HumanBone::Neck), "neck_01");
}

// A body whose names carry prefix words (VRoid `J_Bip_L_Hand`) with an
// attachment bone under its hand: the body bone keeps the slot.
TEST(HumanoidNameMatcherTest, PrefixedBodyHandKeepsTheSlotOverASocketUnderIt)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    const std::vector<std::string> names = {"J_Bip_L_LowerArm", "J_Bip_L_Hand", "J_Bip_L_Index1", "socket_hand_l"};
    const auto a = MatchStandard(matcher, names, {-1, 0, 1, 1});
    EXPECT_STREQ(MappedName(a, HumanBone::LeftHand), "J_Bip_L_Hand");

    const std::vector<std::string> socketFirst = {"J_Bip_L_UpperArm", "J_Bip_L_LowerArm", "socket_hand_l", "J_Bip_L_Hand",
                                                  "J_Bip_L_Index1"};
    const auto b = MatchStandard(matcher, socketFirst, {-1, 0, 3, 1, 3});
    EXPECT_STREQ(MappedName(b, HumanBone::LeftHand), "J_Bip_L_Hand");
}

// A rig whose only hand-named bone is a socket still maps it, under the lower
// arm or elsewhere in the skeleton.
TEST(HumanoidNameMatcherTest, SocketMapsWhenItIsTheOnlyMatch)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    const std::vector<std::string> names = {"lowerarm_l", "socket_hand_l"};
    EXPECT_STREQ(MappedName(MatchStandard(matcher, names, {-1, 0}), HumanBone::LeftHand), "socket_hand_l");
    EXPECT_STREQ(MappedName(MatchStandard(matcher, names, {-1, -1}), HumanBone::LeftHand), "socket_hand_l");
}

// Two matches at one depth under the parent slot's bone keep skeleton order.
TEST(HumanoidNameMatcherTest, MatchesAtOneDepthUnderTheParentSlotKeepSkeletonOrder)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    const std::vector<std::string> names = {"upperarm_l", "lowerarm_l", "hand_l", "socket_hand_l"};
    EXPECT_STREQ(MappedName(MatchStandard(matcher, names, {-1, 0, 1, 1}), HumanBone::LeftHand), "hand_l");
}

// With no hierarchy every slot takes its first match.
TEST(HumanoidNameMatcherTest, EmptyParentsGiveEverySlotItsFirstMatch)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    const std::vector<std::string> names = {"upperarm_l", "lowerarm_l", "socket_hand_l", "hand_l"};
    const auto result = MatchStandard(matcher, names, {});
    EXPECT_STREQ(MappedName(result, HumanBone::LeftLowerArm), "lowerarm_l");
    EXPECT_STREQ(MappedName(result, HumanBone::LeftHand), "socket_hand_l");
}

// Common naming schemes with their hierarchy map as the first match in
// skeleton order does: `hand_l` with twist and IK bones, Mixamo, Blender, Rigify.
TEST(HumanoidNameMatcherTest, CommonSchemesMapTheFirstMatchingBone)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    const std::vector<std::string> unreal = {"root", "pelvis", "upperarm_l", "lowerarm_l", "lowerarm_twist_01_l",
                                             "hand_l", "index_01_l", "ik_hand_root", "ik_hand_gun", "ik_hand_l",
                                             "thigh_l", "calf_l", "foot_l", "ik_foot_root", "ik_foot_l"};
    const auto u = MatchStandard(matcher, unreal, {-1, 0, 1, 2, 3, 3, 5, 0, 7, 8, 1, 10, 11, 0, 13});
    EXPECT_STREQ(MappedName(u, HumanBone::LeftLowerArm), "lowerarm_l");
    EXPECT_STREQ(MappedName(u, HumanBone::LeftHand), "hand_l");
    EXPECT_STREQ(MappedName(u, HumanBone::LeftFoot), "foot_l");

    const std::vector<std::string> mixamo = {"mixamorig:LeftArm", "mixamorig:LeftForeArm", "mixamorig:LeftHand",
                                             "mixamorig:LeftHandIndex1"};
    const auto m = MatchStandard(matcher, mixamo, {-1, 0, 1, 2});
    EXPECT_STREQ(MappedName(m, HumanBone::LeftLowerArm), "mixamorig:LeftForeArm");
    EXPECT_STREQ(MappedName(m, HumanBone::LeftHand), "mixamorig:LeftHand");

    const std::vector<std::string> blender = {"upper_arm.L", "forearm.L", "hand.L", "f_index.01.L"};
    const auto b = MatchStandard(matcher, blender, {-1, 0, 1, 2});
    EXPECT_STREQ(MappedName(b, HumanBone::LeftHand), "hand.L");

    // Rigify: the ORG and DEF chains interleave; each chain hangs from its own root.
    const std::vector<std::string> rigify = {"ORG-upper_arm.L", "DEF-upper_arm.L", "ORG-forearm.L", "DEF-forearm.L",
                                             "ORG-hand.L", "DEF-hand.L"};
    const auto r = MatchStandard(matcher, rigify, {-1, -1, 0, 1, 2, 3});
    EXPECT_STREQ(MappedName(r, HumanBone::LeftUpperArm), "ORG-upper_arm.L");
    EXPECT_STREQ(MappedName(r, HumanBone::LeftLowerArm), "ORG-forearm.L");
    EXPECT_STREQ(MappedName(r, HumanBone::LeftHand), "ORG-hand.L");
}

// A whole rig with its hierarchy maps as the first match in skeleton order does.
TEST(HumanoidNameMatcherTest, WholeSchemesWithTheirHierarchyMapAsTheFirstMatch)
{
    ASSERT_TRUE(StandardProfile()) << StandardProfilePath().string();
    HumanoidNameMatcher matcher;
    ExpectSameAsFirstMatch(matcher, MixamoBones(), kBodyParents);
    ExpectSameAsFirstMatch(matcher, SyntyBones(), kBodyParents);
    ExpectSameAsFirstMatch(matcher, MetaHumanBones(), kBodyParents);
    ExpectSameAsFirstMatch(matcher, BlenRigBones(), kBlenRigParents);
}

// A limb, toe or head slot reads its parent slot from the profile: with the
// shipped profile it takes the real bone over a socket under it; with no
// parent for the slot in the profile it takes the first match.
TEST(HumanoidNameMatcherTest, ParentSlotsComeFromTheProfile)
{
    struct SlotCase
    {
        HumanBone Slot;
        const char* Parent;
        const char* Real;
    };
    const SlotCase cases[] = {
        {HumanBone::Head, "neck_01", "head"},
        {HumanBone::LeftUpperArm, "clavicle_l", "upperarm_l"},
        {HumanBone::LeftLowerArm, "upperarm_l", "lowerarm_l"},
        {HumanBone::LeftHand, "lowerarm_l", "hand_l"},
        {HumanBone::RightUpperArm, "clavicle_r", "upperarm_r"},
        {HumanBone::RightLowerArm, "upperarm_r", "lowerarm_r"},
        {HumanBone::RightHand, "lowerarm_r", "hand_r"},
        {HumanBone::LeftUpperLeg, "pelvis", "thigh_l"},
        {HumanBone::LeftLowerLeg, "thigh_l", "calf_l"},
        {HumanBone::LeftFoot, "calf_l", "foot_l"},
        {HumanBone::LeftToes, "foot_l", "ball_l"},
        {HumanBone::RightUpperLeg, "pelvis", "thigh_r"},
        {HumanBone::RightLowerLeg, "thigh_r", "calf_r"},
        {HumanBone::RightFoot, "calf_r", "foot_r"},
        {HumanBone::RightToes, "foot_r", "ball_r"},
    };
    HumanoidNameMatcher matcher;
    for (const SlotCase& slotCase : cases)
    {
        const std::string socket = std::string("socket_") + slotCase.Real;
        const std::vector<std::string> names = {slotCase.Parent, socket, slotCase.Real};
        const std::vector<int32> parents = {-1, 2, 0};
        const std::unique_ptr<SkeletonProfile> profile = LoadStandardProfile();
        ASSERT_TRUE(profile) << StandardProfilePath().string();
        EXPECT_STREQ(MappedName(matcher.MatchSkeleton(names, parents, *profile), slotCase.Slot), slotCase.Real)
            << HumanBoneToString(slotCase.Slot);

        std::vector<ProfileBone> bones = profile->Bones();
        for (ProfileBone& bone : bones)
        {
            if (bone.Bone == slotCase.Slot)
            {
                bone.Parent = HumanBone::None;
            }
        }
        profile->SetBonesForTest(std::move(bones));
        EXPECT_STREQ(MappedName(matcher.MatchSkeleton(names, parents, *profile), slotCase.Slot), socket.c_str())
            << HumanBoneToString(slotCase.Slot);
    }
}
