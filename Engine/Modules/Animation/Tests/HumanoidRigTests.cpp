#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include "LogCapture.h"

#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Skeleton/SkeletonData.h"

#include "AssetCore/GUID.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <string>

using namespace GameEngine;
using namespace GameEngine::Animation;

namespace
{

void FillRig(HumanoidRig& rig)
{
    rig.SetProfileRef(GUID("01234567-89ab-cdef-0123-456789abcdef"));

    auto& bm = rig.BoneMapMutable();
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Hips;
        m.SourceBoneName = "mixamorig:Hips";
        m.CachedSourceIndex = 7; // intentionally non-default; should NOT round-trip
        m.RetargetPoseRotation = Mathematics::Quaternion::Identity();
        bm.push_back(m);
    }
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Spine;
        m.SourceBoneName = "mixamorig:Spine";
        m.RetargetPoseRotation = Mathematics::Quaternion(0.9f, 0.1f, 0.2f, 0.3f);
        bm.push_back(m);
    }
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Head;
        m.SourceBoneName = "mixamorig:Head";
        bm.push_back(m);
    }
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::LeftUpperArm;
        m.SourceBoneName = "mixamorig:LeftArm";
        bm.push_back(m);
    }
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::LeftLowerArm;
        m.SourceBoneName = "mixamorig:LeftForeArm";
        bm.push_back(m);
    }

    auto& chains = rig.ChainsMutable();
    {
        HumanoidChain c;
        c.Kind = ChainKind::LeftArm;
        c.Start = HumanBone::LeftUpperArm;
        c.End = HumanBone::LeftHand;
        c.IncludeBones = {HumanBone::LeftUpperArm, HumanBone::LeftLowerArm, HumanBone::LeftHand};
        chains.push_back(c);
    }
    {
        HumanoidChain c;
        c.Kind = ChainKind::Spine;
        c.Start = HumanBone::Hips;
        c.End = HumanBone::Head;
        c.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest, HumanBone::Neck, HumanBone::Head};
        chains.push_back(c);
    }

    auto& tb = rig.TranslationBonesMutable();
    tb.clear();
    tb.push_back(HumanBone::Hips);

    auto& prop = rig.ProportionsMutable();
    prop.HipHeight = 1.0f;
    prop.ShoulderWidth = 0.42f;
    prop.LegLength = 0.85f;
    prop.ArmLength = 0.62f;
    for (size_t i = 0; i < prop.PerChainLengths.size(); ++i)
        prop.PerChainLengths[i] = 0.1f * static_cast<float>(i);

    auto& atts = rig.AttachmentsMutable();
    {
        AttachmentBone a;
        a.Name = "CloakAnchor";
        a.ParentBone = HumanBone::Chest;
        a.LocalOffset = Mathematics::Vector3(0.0f, -0.1f, -0.05f);
        a.Mode = AttachmentPassthroughMode::Procedural;
        atts.push_back(a);
    }
}

} // namespace

TEST(HumanoidRigTest, ChainKindStringRoundTrip)
{
    EXPECT_EQ(ChainKindFromString("LeftArm"), ChainKind::LeftArm);
    EXPECT_EQ(ChainKindFromString("Spine"), ChainKind::Spine);
    EXPECT_EQ(ChainKindFromString("garbage"), ChainKind::Other);
    EXPECT_STREQ(ChainKindToString(ChainKind::LeftFingers), "LeftFingers");
}

TEST(HumanoidRigTest, AttachmentModeStringRoundTrip)
{
    EXPECT_EQ(AttachmentPassthroughModeFromString("Procedural"), AttachmentPassthroughMode::Procedural);
    EXPECT_EQ(AttachmentPassthroughModeFromString("Static"), AttachmentPassthroughMode::Static);
    EXPECT_EQ(AttachmentPassthroughModeFromString("garbage"), AttachmentPassthroughMode::CopyLocal);
    EXPECT_STREQ(AttachmentPassthroughModeToString(AttachmentPassthroughMode::Static), "Static");
}

TEST(HumanoidRigTest, RoundTripPreservesAllFields)
{
    HumanoidRig original(GUID(), std::filesystem::path("test://example.humanoidrig.json"));
    FillRig(original);

    std::vector<uint8> bytes;
    ASSERT_TRUE(original.SaveToData(bytes));

    HumanoidRig loaded(GUID(), std::filesystem::path("test://example.humanoidrig.json"));
    ASSERT_TRUE(loaded.LoadFromData(bytes));

    EXPECT_EQ(original.ProfileRef().ToString(), loaded.ProfileRef().ToString());
    ASSERT_EQ(original.BoneMap().size(), loaded.BoneMap().size());
    for (size_t i = 0; i < original.BoneMap().size(); ++i)
    {
        EXPECT_EQ(original.BoneMap()[i].Canonical, loaded.BoneMap()[i].Canonical);
        EXPECT_EQ(original.BoneMap()[i].SourceBoneName, loaded.BoneMap()[i].SourceBoneName);
        const glm::quat& qa = original.BoneMap()[i].RetargetPoseRotation.GetGLM();
        const glm::quat& qb = loaded.BoneMap()[i].RetargetPoseRotation.GetGLM();
        EXPECT_FLOAT_EQ(qa.w, qb.w);
        EXPECT_FLOAT_EQ(qa.x, qb.x);
        EXPECT_FLOAT_EQ(qa.y, qb.y);
        EXPECT_FLOAT_EQ(qa.z, qb.z);
    }

    ASSERT_EQ(original.Chains().size(), loaded.Chains().size());
    for (size_t i = 0; i < original.Chains().size(); ++i)
    {
        EXPECT_EQ(original.Chains()[i].Kind, loaded.Chains()[i].Kind);
        EXPECT_EQ(original.Chains()[i].Start, loaded.Chains()[i].Start);
        EXPECT_EQ(original.Chains()[i].End, loaded.Chains()[i].End);
        ASSERT_EQ(original.Chains()[i].IncludeBones.size(), loaded.Chains()[i].IncludeBones.size());
        for (size_t k = 0; k < original.Chains()[i].IncludeBones.size(); ++k)
            EXPECT_EQ(original.Chains()[i].IncludeBones[k], loaded.Chains()[i].IncludeBones[k]);
    }

    ASSERT_EQ(original.TranslationBones().size(), loaded.TranslationBones().size());
    for (size_t i = 0; i < original.TranslationBones().size(); ++i)
        EXPECT_EQ(original.TranslationBones()[i], loaded.TranslationBones()[i]);

    EXPECT_FLOAT_EQ(original.Proportions().HipHeight, loaded.Proportions().HipHeight);
    EXPECT_FLOAT_EQ(original.Proportions().ShoulderWidth, loaded.Proportions().ShoulderWidth);
    EXPECT_FLOAT_EQ(original.Proportions().LegLength, loaded.Proportions().LegLength);
    EXPECT_FLOAT_EQ(original.Proportions().ArmLength, loaded.Proportions().ArmLength);
    for (size_t i = 0; i < original.Proportions().PerChainLengths.size(); ++i)
        EXPECT_FLOAT_EQ(original.Proportions().PerChainLengths[i], loaded.Proportions().PerChainLengths[i]);

    ASSERT_EQ(original.Attachments().size(), loaded.Attachments().size());
    for (size_t i = 0; i < original.Attachments().size(); ++i)
    {
        EXPECT_EQ(original.Attachments()[i].Name, loaded.Attachments()[i].Name);
        EXPECT_EQ(original.Attachments()[i].ParentBone, loaded.Attachments()[i].ParentBone);
        EXPECT_EQ(original.Attachments()[i].Mode, loaded.Attachments()[i].Mode);
    }
}

TEST(HumanoidRigTest, CachedSourceIndexResetsOnLoad)
{
    HumanoidRig original(GUID(), std::filesystem::path("test://example.humanoidrig.json"));
    FillRig(original);
    // The first mapping was set with CachedSourceIndex = 7; it must NOT round-trip.
    ASSERT_EQ(original.BoneMap()[0].CachedSourceIndex, 7u);

    std::vector<uint8> bytes;
    ASSERT_TRUE(original.SaveToData(bytes));

    HumanoidRig loaded(GUID(), std::filesystem::path("test://example.humanoidrig.json"));
    ASSERT_TRUE(loaded.LoadFromData(bytes));

    EXPECT_EQ(loaded.BoneMap()[0].CachedSourceIndex, ~0u);
}

// A name that two bones share resolves to its first bone, and the lookup holds each name once.
TEST(SkeletonBoneNameLookup, ANameThatTwoBonesShareKeepsItsFirstBone)
{
    SkeletonData skel;
    skel.BoneNames = {"Hips", "Spine", "Hips"};
    skel.Parent = {-1, 0, 1};
    skel.BoneCount = 3;
    skel.BuildBoneNameLookup();
    EXPECT_EQ(skel.ResolveBoneIndex(HashStringId("Hips"), UINT32_MAX), 0u);
    EXPECT_EQ(skel.BoneNameLookup.size(), 2u);
}

// Two rows name one repeated bone name, a digit on each hand. The rig file
// stores the second row's occurrence, and after a load each row reaches its own bone.
TEST(HumanoidRigTest, RepeatedBoneNameRowsKeepTheirBoneAcrossSaveAndLoad)
{
    SkeletonData skel;
    skel.BoneNames = {"Hand_L", "Thumb_01", "Hand_R", "Thumb_01"};
    skel.Parent = {-1, 0, -1, 2};
    skel.BoneCount = 4;
    skel.BuildBoneNameLookup();

    HumanoidRig original(GUID(), std::filesystem::path("test://repeated.humanoidrig.json"));
    original.BoneMapMutable() = {
        {HumanBone::LeftThumbProximal, "Thumb_01", 1, Mathematics::Quaternion::Identity(), 0},
        {HumanBone::RightThumbProximal, "Thumb_01", 3, Mathematics::Quaternion::Identity(), 1}};
    std::vector<uint8> bytes;
    ASSERT_TRUE(original.SaveToData(bytes));
    const std::string text(bytes.begin(), bytes.end());
    EXPECT_NE(text.find("\"sourceBoneOccurrence\""), std::string::npos);
    EXPECT_EQ(text.find("\"sourceBoneOccurrence\""), text.rfind("\"sourceBoneOccurrence\"")) << "a row at occurrence 0 stores none";

    HumanoidRig loaded(GUID(), std::filesystem::path("test://repeated.humanoidrig.json"));
    ASSERT_TRUE(loaded.LoadFromData(bytes));
    ASSERT_EQ(loaded.BoneMap().size(), 2u);
    EXPECT_EQ(loaded.ResolveSourceBone(loaded.BoneMap()[0], skel), 1u);
    EXPECT_EQ(loaded.ResolveSourceBone(loaded.BoneMap()[1], skel), 3u);
}

// A row whose occurrence is past the count of bones of its name maps no bone, and one
// resolve logs it once, naming the rig file, the row and the count.
TEST(HumanoidRigTest, AnOccurrencePastTheBonesOfItsNameMapsNoBoneAndIsLogged)
{
    SkeletonData skel;
    skel.BoneNames = {"Hand_L", "Thumb_01", "Hand_R", "Thumb_01"};
    skel.Parent = {-1, 0, -1, 2};
    skel.BoneCount = 4;
    skel.BuildBoneNameLookup();
    const HumanoidRig rig(GUID(), std::filesystem::path("Animations/Thumbs.humanoidrig.json"));
    std::vector<std::string> lines;
    uint32 bone = 0;
    {
        TestLog::ScopedLogCapture capture(&lines);
        bone = rig.ResolveSourceBone(
            {HumanBone::RightThumbProximal, "Thumb_01", ~0u, Mathematics::Quaternion::Identity(), 2}, skel);
    }
    EXPECT_EQ(bone, ~0u);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("RightThumbProximal"), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("has 2 bones"), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("Animations/Thumbs.humanoidrig.json"), std::string::npos) << lines[0];
}

// A rig file whose name has characters that no Windows code page holds is named in UTF-8 in its
// warning and in its refusal, and neither throws.
TEST(HumanoidRigTest, ARigPathOutsideAsciiIsLoggedInUtf8)
{
    SkeletonData skel;
    skel.BoneNames = {"Hand_L", "Thumb_01"};
    skel.Parent = {-1, 0};
    skel.BoneCount = 2;
    skel.BuildBoneNameLookup();
    // Runic letters U+16A0 and U+16A2 in UTF-8.
    const std::string utf8Name = "Animations/\xE1\x9A\xA0\xE1\x9A\xA2" "-Thumbs.humanoidrig.json";
    HumanoidRig rig(GUID(), PathFromUtf8(utf8Name));
    const std::string truncatedText = R"({"name": [)";
    std::vector<std::string> lines;
    uint32 bone = 0;
    bool loaded = true;
    {
        TestLog::ScopedLogCapture capture(&lines);
        bone = rig.ResolveSourceBone(
            {HumanBone::LeftThumbProximal, "Thumb_01", ~0u, Mathematics::Quaternion::Identity(), 1}, skel);
        loaded = rig.LoadFromData(Vector<uint8>(truncatedText.begin(), truncatedText.end()));
    }
    EXPECT_EQ(bone, ~0u);
    EXPECT_FALSE(loaded);
    EXPECT_NE(TestLog::FirstLineContaining(lines, "in '" + utf8Name + "', the LeftThumbProximal row"), "");
    EXPECT_NE(TestLog::FirstLineContaining(lines, "'" + utf8Name + "' is not loaded: it is not JSON"), "");
}

// The bake's hand record is stored only when set, the thumb's roll only with it, and both load back.
TEST(HumanoidRigTest, HandTurnRecordKeepsAcrossSaveAndLoad)
{
    HumanoidRig original(GUID(), std::filesystem::path("test://hands.humanoidrig.json"));
    const Mathematics::Quaternion roll(glm::angleAxis(0.5f, glm::vec3(1.0f, 0.0f, 0.0f)));
    original.BoneMapMutable() = {
        {HumanBone::LeftHand, "Hand_L", ~0u, Mathematics::Quaternion::Identity(), 0, HandTurn::FingersAndThumb, roll},
        {HumanBone::RightHand, "Hand_R", ~0u, Mathematics::Quaternion::Identity(), 0, HandTurn::Fingers},
        {HumanBone::Hips, "Hips", ~0u, Mathematics::Quaternion::Identity()}};
    std::vector<uint8> bytes;
    ASSERT_TRUE(original.SaveToData(bytes));
    const std::string text(bytes.begin(), bytes.end());
    EXPECT_EQ(text.find("\"asWritten\""), std::string::npos) << "a row used as written stores no record";
    EXPECT_EQ(text.find("\"handThumbRoll\""), text.rfind("\"handThumbRoll\"")) << "only a row rolled by its thumb stores the roll";

    HumanoidRig loaded(GUID(), std::filesystem::path("test://hands.humanoidrig.json"));
    ASSERT_TRUE(loaded.LoadFromData(bytes));
    ASSERT_EQ(loaded.BoneMap().size(), 3u);
    EXPECT_EQ(loaded.BoneMap()[0].HandTurnSource, HandTurn::FingersAndThumb);
    EXPECT_NEAR(std::abs(glm::dot(loaded.BoneMap()[0].HandThumbRoll.GetGLM(), roll.GetGLM())), 1.0f, 1e-5f);
    EXPECT_EQ(loaded.BoneMap()[1].HandTurnSource, HandTurn::Fingers);
    EXPECT_EQ(loaded.BoneMap()[2].HandTurnSource, HandTurn::AsWritten);

    original.BoneMapMutable()[1].HandTurnSource = HandTurn::Forearm;
    ASSERT_TRUE(original.SaveToData(bytes));
    ASSERT_TRUE(loaded.LoadFromData(bytes));
    EXPECT_EQ(loaded.BoneMap()[1].HandTurnSource, HandTurn::Forearm);
}

namespace
{

// Loads a one-row rig whose sourceBoneOccurrence holds `value`; the log lines go to `lines`.
bool LoadsWithOccurrence(const std::string& value, std::vector<std::string>& lines)
{
    const std::string text = R"({"boneMap": [{"canonical": "LeftThumbProximal", "sourceBoneName": "Thumb_01", "sourceBoneOccurrence": )" + value + "}]}";
    TestLog::ScopedLogCapture capture(&lines);
    HumanoidRig rig(GUID(), std::filesystem::path("Animations/Occurrence.humanoidrig.json"));
    return rig.LoadFromData(Vector<uint8>(text.begin(), text.end()));
}

// The refusal names the file and the row's field.
void ExpectOccurrenceRefused(const std::string& value)
{
    std::vector<std::string> lines;
    EXPECT_FALSE(LoadsWithOccurrence(value, lines)) << value;
    ASSERT_FALSE(lines.empty()) << value;
    EXPECT_NE(lines.back().find("Occurrence.humanoidrig.json"), std::string::npos) << lines.back();
    EXPECT_NE(lines.back().find("boneMap[0].sourceBoneOccurrence"), std::string::npos) << lines.back();
}

} // namespace

TEST(HumanoidRigTest, ANegativeOccurrenceIsRefused) { ExpectOccurrenceRefused("-1"); }
TEST(HumanoidRigTest, AFractionalOccurrenceIsRefused) { ExpectOccurrenceRefused("1.5"); }
TEST(HumanoidRigTest, ABooleanOccurrenceIsRefused) { ExpectOccurrenceRefused("true"); }
TEST(HumanoidRigTest, AnOccurrencePastTheUnsigned32BitRangeIsRefused) { ExpectOccurrenceRefused("4294967296"); }

namespace
{

// True when a one-row rig of `canonical` with the extra `fields` is refused by a line
// that names the file and the row's `field` and does not hold `unwanted`.
bool HandRowRefused(const std::string& canonical, const std::string& fields, const std::string& field,
                    const std::string& unwanted = {})
{
    const std::string text = R"({"boneMap": [{"canonical": ")" + canonical + R"(", "sourceBoneName": "B", )" + fields + "}]}";
    std::vector<std::string> lines;
    bool loaded = true;
    {
        TestLog::ScopedLogCapture capture(&lines);
        HumanoidRig rig(GUID(), std::filesystem::path("Animations/HandRow.humanoidrig.json"));
        loaded = rig.LoadFromData(Vector<uint8>(text.begin(), text.end()));
    }
    return !loaded && !lines.empty() && lines.back().find("HandRow.humanoidrig.json") != std::string::npos &&
           lines.back().find("boneMap[0]." + field) != std::string::npos &&
           (unwanted.empty() || lines.back().find(unwanted) == std::string::npos);
}

const std::string kThumbRoll = R"("handThumbRoll": [1, 0, 0, 0])";

} // namespace

TEST(HumanoidRigTest, AHandRecordOnARowThatIsNotAHandIsRefused)
{
    EXPECT_TRUE(HandRowRefused("Head", R"("handTurn": "forearm")", "handTurn"));
}

TEST(HumanoidRigTest, AThumbRecordWithoutItsRollIsRefused)
{
    EXPECT_TRUE(HandRowRefused("LeftHand", R"("handTurn": "fingersAndThumb")", "handThumbRoll"));
}

TEST(HumanoidRigTest, AThumbRollWithoutItsRecordIsRefused)
{
    EXPECT_TRUE(HandRowRefused("LeftHand", R"("handTurn": "fingers", )" + kThumbRoll, "handThumbRoll"));
    // A row without handTurn: the line names no handTurn value, because the reader refuses "asWritten".
    EXPECT_TRUE(HandRowRefused("LeftHand", kThumbRoll, "handThumbRoll", "asWritten"));
}

TEST(HumanoidRigTest, AnAsWrittenRecordIsRefused)
{
    EXPECT_TRUE(HandRowRefused("LeftHand", R"("handTurn": "asWritten")", "handTurn"));
}

TEST(HumanoidRigTest, MissingFieldsHaveSensibleDefaults)
{
    HumanoidRig rig(GUID(), std::filesystem::path("test://minimal.humanoidrig.json"));
    const std::string minimal = R"({"version":1})";
    Vector<uint8> bytes(minimal.begin(), minimal.end());
    ASSERT_TRUE(rig.LoadFromData(bytes));
    EXPECT_TRUE(rig.ProfileRef().IsNull());
    EXPECT_TRUE(rig.BoneMap().empty());
    EXPECT_TRUE(rig.Chains().empty());
    // TranslationBones defaults to {Hips} when omitted.
    ASSERT_EQ(rig.TranslationBones().size(), 1u);
    EXPECT_EQ(rig.TranslationBones()[0], HumanBone::Hips);
}

// A humanoid rig that is not JSON, or whose field holds a value of the wrong type, is refused with
// the file and the place or the field named, and never throws: the web build has no exception
// catching.
TEST(HumanoidRigTest, AnUnreadableFileIsRefusedNamingThePlaceOrTheField)
{
    std::vector<std::string> lines;
    bool truncatedLoaded = true;
    bool mistypedLoaded = true;
    {
        TestLog::ScopedLogCapture capture(&lines);
        const std::string truncatedText = R"({"name": [)";
        const std::string mistypedText = R"({"boneMap": [{"canonical": 5}]})";
        HumanoidRig truncated(GUID(), std::filesystem::path("Animations/Truncated.humanoidrig.json"));
        truncatedLoaded = truncated.LoadFromData(Vector<uint8>(truncatedText.begin(), truncatedText.end()));
        HumanoidRig mistyped(GUID(), std::filesystem::path("Animations/Mistyped.humanoidrig.json"));
        mistypedLoaded = mistyped.LoadFromData(Vector<uint8>(mistypedText.begin(), mistypedText.end()));
    }
    EXPECT_FALSE(truncatedLoaded);
    EXPECT_FALSE(mistypedLoaded);
    EXPECT_NE(TestLog::FirstLineContaining(
                  lines, "'Animations/Truncated.humanoidrig.json' is not loaded: it is not JSON (parse error at line 1, column"),
              "");
    EXPECT_NE(TestLog::FirstLineContaining(lines, "'Animations/Mistyped.humanoidrig.json' is not loaded: 'boneMap[0].canonical' is a number; write it as a string"), "");
}

// A save puts a new file in place of the rig's file and never writes into the old one, so a save that fails keeps
// the old file whole. A hard link to the old file keeps its bytes.
TEST(HumanoidRig, ASaveReplacesTheFileAndDoesNotWriteIntoIt)
{
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "ge_humanoid_rig_save_replaces";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder);
    const std::filesystem::path file = folder / "Saved.humanoidrig.json";
    std::ofstream(file, std::ios::binary) << "{}";
    std::filesystem::create_hard_link(file, folder / "Saved.link");

    HumanoidRig asset(GUID(), file);
    ASSERT_TRUE(asset.Load());
    ASSERT_TRUE(asset.SaveToPath(file));

    std::ifstream link(folder / "Saved.link", std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(link), std::istreambuf_iterator<char>()), "{}");
    link.close();
    std::ifstream saved(file, std::ios::binary);
    EXPECT_NE(std::string(std::istreambuf_iterator<char>(saved), std::istreambuf_iterator<char>()), "{}");
    saved.close();
    std::filesystem::remove_all(folder, ec);
}
