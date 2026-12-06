// Cross-format retargeting onto a written FBX character. The Ellie test takes its clip from the fetched Ellie bundle
// and skips without it; its twin takes a 22-bone armature and a walk action written in memory as a .blend.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AnimationClip.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"

#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidNameMatcher.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/PoseStack.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Animation/Skeleton/SkeletonProfile.h"

#include "Components/Animation/HumanoidRetargeterComponent.h"

#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"

#include "Logger/Logger.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>
#include "BlendArmatureTestFiles.h"
#include "FbxTestFiles.h"
#include "HumanoidRetargetTestUtils.h"
#include "StagedTestPaths.h"

namespace fs = std::filesystem;
using namespace GameEngine;
using namespace GameEngine::Animation;
namespace GERender = GameEngine::Engine::Renderer;
using namespace GameEngine::TestUtils;

namespace
{

constexpr const char* kSkeletonProfile  = "Assets/SkeletonProfiles/HumanoidStandard.profile.json";
constexpr const char* kEllieBlendRel    =
    "Tests/BlendSamples/ellie/asset-demo-bundle-4.0-ellie-animation/ellie_animation/ellie_animation.blend";
constexpr int kFrameCount = 30;

fs::path StagedRoot()
{
    return TestPaths::StagedRoot();
}

// The written walk's bones in Blender's deform names, by row of TestFiles::FbxHumanoidBones().
constexpr const char* kBlendBoneNames[] = {
    "hips",    "spine",      "chest",     "upper_chest", "neck",       "head",      "shoulder.L", "upper_arm.L",
    "forearm.L", "hand.L",   "shoulder.R", "upper_arm.R", "forearm.R", "hand.R",    "thigh.L",    "shin.L",
    "foot.L",  "toe.L",      "thigh.R",   "shin.R",      "foot.R",     "toe.R",
};
static_assert(std::size(kBlendBoneNames) == 22);

// The walk's rest pose: an A-pose in meters. Blender's frame is +X right, +Y forward, +Z up.
constexpr TestFiles::FbxHumanoid kBlendWalkPose{TestFiles::FbxBoneNaming::Canonical, 45.0f, 1.0f, 0.0f};
constexpr float kBlendFramesPerSecond = 24.0f; // the loader's rate when the file holds no scene

// One animation curve of the walk: a bone's Euler rotation on one Blender axis, rest at the first and last frame and
// the peak at the middle frame.
struct BlendSwing
{
    int Bone;
    int Axis;
    float PeakDegrees;
};

// The bone's rest matrix as Blender stores it: no turn, the translation in row 3.
TestFiles::SyntheticBlendBone BlendBone(int bone)
{
    TestFiles::SyntheticBlendBone out{};
    TestFiles::CopyFixedBoneName(out.Name, kBlendBoneNames[bone]);
    const Mathematics::Vector3 position = TestFiles::FbxHumanoidRestPosition(kBlendWalkPose, bone);
    out.ArmMatRows[0] = Mathematics::Vector4(1.0f, 0.0f, 0.0f, 0.0f);
    out.ArmMatRows[1] = Mathematics::Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    out.ArmMatRows[2] = Mathematics::Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    out.ArmMatRows[3] = Mathematics::Vector4(position.x, position.z, position.y, 1.0f);
    return out;
}

constexpr std::uint64_t kBlendAddressStep = 0x100;

// The address the file gives the bone's block.
std::uint64_t BlendBoneAddress(int bone)
{
    constexpr std::uint64_t kBoneAddress = 0x10000;
    return kBoneAddress + kBlendAddressStep * static_cast<std::uint64_t>(bone);
}

// A .blend with one 22-bone armature and one action "ACWalk" of kFbxWalkSeconds that swings the left shoulder, the
// left thigh and the spine as the FBX walk does, in Blender's axes. Built in memory with BlendArmatureTestFiles.h.
Vector<uint8> WalkingHumanoidBlend()
{
    using namespace TestFiles;
    const auto& bones = FbxHumanoidBones();
    constexpr std::uint64_t kArmatureAddress = 0x20000;
    constexpr std::uint64_t kPoseAddress = 0x20100;
    constexpr std::uint64_t kObjectAddress = 0x20200;
    constexpr std::uint64_t kRnaPathAddress = 0x30000;
    constexpr std::uint64_t kBeztAddress = 0x31000;
    constexpr std::uint64_t kFCurveAddress = 0x32000;
    constexpr std::uint64_t kActionAddress = 0x33000;
    constexpr std::size_t kLinkBytes = 2 * sizeof(std::uint64_t);

    std::vector<SyntheticBlendBone> records;
    for (int bone = 0; bone < static_cast<int>(bones.size()); ++bone)
        records.push_back(BlendBone(bone));
    // Children in row order: each bone's ChildBase spans its first and last child, siblings link by Next and Prev.
    for (int bone = 0; bone < static_cast<int>(bones.size()); ++bone)
    {
        int previous = -1;
        for (int child = 0; child < static_cast<int>(bones.size()); ++child)
        {
            if (bones[static_cast<std::size_t>(child)].Parent != bone)
                continue;
            if (previous < 0)
                records[static_cast<std::size_t>(bone)].ChildBase.First = BlendBoneAddress(child);
            else
            {
                records[static_cast<std::size_t>(previous)].Next = BlendBoneAddress(child);
                records[static_cast<std::size_t>(child)].Prev = BlendBoneAddress(previous);
            }
            records[static_cast<std::size_t>(bone)].ChildBase.Last = BlendBoneAddress(child);
            previous = child;
        }
    }

    SyntheticBlendArmature armature{};
    CopyFixedIdName(armature.Id.Name, "ARWalker");
    armature.BoneBase = {BlendBoneAddress(kFbxHips), BlendBoneAddress(kFbxHips)};
    SyntheticBlendPose pose{};
    SyntheticBlendArmatureObject object{};
    CopyFixedIdName(object.Id.Name, "OBWalker");
    object.PoseAddress = kPoseAddress;
    object.DataAddress = kArmatureAddress;

    std::vector<DataBlock> blocks;
    for (int bone = 0; bone < static_cast<int>(bones.size()); ++bone)
        blocks.push_back(MakeStructBlock("DATA", kRigBoneStructIndex, BlendBoneAddress(bone),
                                         std::vector<SyntheticBlendBone>{records[static_cast<std::size_t>(bone)]}));
    blocks.push_back(MakeStructBlock(kArmatureBlockCode, kRigArmatureStructIndex, kArmatureAddress,
                                     std::vector<SyntheticBlendArmature>{armature}));
    blocks.push_back(MakeStructBlock("DATA", kRigPoseStructIndex, kPoseAddress, std::vector<SyntheticBlendPose>{pose}));
    blocks.push_back(MakeStructBlock(kObjectBlockCode, kRigObjectStructIndex, kObjectAddress,
                                     std::vector<SyntheticBlendArmatureObject>{object}));

    const float lastFrame = kFbxWalkSeconds * kBlendFramesPerSecond;
    const BlendSwing swings[] = {{kFbxLeftShoulder, 1, kFbxWalkShoulderSwingDegrees},
                                 {kFbxLeftUpperLeg, 0, kFbxWalkUpperLegSwingDegrees},
                                 {kFbxSpine, 0, kFbxWalkSpineSwingDegrees}};
    const std::uint64_t swingCount = std::size(swings);
    for (std::uint64_t swingIndex = 0; swingIndex < swingCount; ++swingIndex)
    {
        const BlendSwing& swing = swings[swingIndex];
        const std::string rnaPath = std::string("pose.bones[\"") + kBlendBoneNames[swing.Bone] + "\"].rotation_euler";
        DataBlock path;
        path.StructIndex = kRigLinkStructIndex;
        path.Address = kRnaPathAddress + kBlendAddressStep * swingIndex;
        path.Bytes.assign(rnaPath.begin(), rnaPath.end());
        path.Bytes.resize((path.Bytes.size() + 1 + kLinkBytes - 1) / kLinkBytes * kLinkBytes, 0);
        path.Count = static_cast<std::uint32_t>(path.Bytes.size() / kLinkBytes);
        blocks.push_back(path);

        const float peak = Mathematics::ToRadians(swing.PeakDegrees);
        std::vector<SyntheticBlendBezTriple> keys(3);
        keys[0].Knot = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
        keys[1].Knot = Mathematics::Vector3(0.5f * lastFrame, peak, 0.0f);
        keys[2].Knot = Mathematics::Vector3(lastFrame, 0.0f, 0.0f);
        blocks.push_back(MakeStructBlock("DATA", kRigBezTripleStructIndex, kBeztAddress + kBlendAddressStep * swingIndex, keys));

        SyntheticBlendFCurve curve{};
        curve.Next = swingIndex + 1 < swingCount ? kFCurveAddress + kBlendAddressStep * (swingIndex + 1) : 0;
        curve.Prev = swingIndex > 0 ? kFCurveAddress + kBlendAddressStep * (swingIndex - 1) : 0;
        curve.BeztAddress = kBeztAddress + kBlendAddressStep * swingIndex;
        curve.RnaPathAddress = path.Address;
        curve.TotVert = static_cast<std::int32_t>(keys.size());
        curve.ArrayIndex = swing.Axis;
        blocks.push_back(MakeStructBlock("DATA", kRigFCurveStructIndex, kFCurveAddress + kBlendAddressStep * swingIndex,
                                         std::vector<SyntheticBlendFCurve>{curve}));
    }

    SyntheticBlendAction action{};
    CopyFixedIdName(action.Id.Name, "ACWalk");
    action.Curves = {kFCurveAddress, kFCurveAddress + kBlendAddressStep * (swingCount - 1)};
    action.FrameStart = 0.0f;
    action.FrameEnd = lastFrame;
    blocks.push_back(MakeStructBlock(kActionBlockCode, kRigActionStructIndex, kActionAddress,
                                     std::vector<SyntheticBlendAction>{action}));

    const std::vector<unsigned char> blend = BlendWithTables(ArmatureActionSdna(), blocks);
    return Vector<uint8>(blend.begin(), blend.end());
}

// The peaks of the target's measured bones against frame 0 over kFrameCount frames of retarget.
struct RetargetPeaks
{
    int FramesEvaluated = 0;
    bool EveryFrameFinite = true;
    float ShoulderDegrees = 0.0f;
    float UpperArmDegrees = 0.0f;
    float SpineDegrees = 0.0f;
    Mathematics::Matrix4x4 Frame0HipSkin = Mathematics::Matrix4x4::Identity(); // the target hip's skin matrix at frame 0
};

// Writes the target character and the in-memory walk into a temporary project, and mounts the staged Assets folder
// as the editor source, where SkeletonProfiles/ holds the profile that PostLoad reads.
class BlenderToFbxFixture : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_StagedRoot       = StagedRoot();
        m_EllieBlend     = m_StagedRoot / kEllieBlendRel;
        m_ProfilePath    = m_StagedRoot / kSkeletonProfile;

        std::error_code error;
        ASSERT_TRUE(fs::exists(m_ProfilePath, error)) << "the staged profile is missing";
        m_HasEllie = fs::exists(m_EllieBlend, error) && !error;
        // Wipe generated sidecars so each run regenerates them through
        // ModelAsset::PostLoad and we cover the full auto-import path.
        if (m_HasEllie)
            ForceDelete(SidecarFor(m_EllieBlend));

        m_ProjectDir = fs::temp_directory_path() / ("GE_BlendToFbx_" + GUID::Generate().ToString());
        ASSERT_TRUE(fs::create_directories(m_ProjectDir, error)) << m_ProjectDir.string();
        m_Character = m_ProjectDir / "Character.fbx";
        m_WalkBlend = m_ProjectDir / "Walk.blend";
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Character, TestFiles::SkinnedHumanoidFbx(TestFiles::kFbxTargetHumanoid)));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_WalkBlend, WalkingHumanoidBlend()));

        m_AssetManager = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_AssetManager->Initialize());

        AssetSourceDesc projectSource;
        projectSource.Alias            = std::string(kAssetSourceAliasProject);
        projectSource.Root             = m_ProjectDir;
        projectSource.DerivedIdentity  = true;
        projectSource.Priority         = 100;
        ASSERT_TRUE(m_AssetManager->RegisterSource(projectSource));

        AssetSourceDesc editorSource;
        editorSource.Alias            = std::string(kAssetSourceAliasEditor);
        editorSource.Root             = m_StagedRoot / "Assets";
        editorSource.DerivedIdentity  = true;
        editorSource.Priority         = 50;
        ASSERT_TRUE(m_AssetManager->RegisterSource(editorSource));

        // ClipStore reset so prior tests don't bleed registered clips.
        GERender::ClipStore::Instance().ClearForTest();
    }

    void TearDown() override
    {
        if (m_AssetManager) m_AssetManager->Shutdown();
        m_AssetManager.reset();
        std::error_code error;
        if (!m_ProjectDir.empty())
            fs::remove_all(m_ProjectDir, error);
    }

    static void ForceDelete(const fs::path& path)
    {
        std::error_code error;
        if (fs::exists(path, error) && !error) fs::remove(path, error);
    }

    SharedPtr<ModelAsset> LoadModelSync(const fs::path& modelPath)
    {
        const GUID guid = m_AssetManager->ResolveAssetGuid(modelPath);
        EXPECT_FALSE(guid.IsNull()) << "Failed to resolve GUID for " << modelPath.string();
        if (guid.IsNull()) return nullptr;
        auto loading = m_AssetManager->LoadAssetAsync(guid);
        return std::dynamic_pointer_cast<ModelAsset>(loading.get());
    }

    // Loads the written character; it keeps its automatic rig and its load writes no rig file.
    void LoadTarget(SharedPtr<ModelAsset>& outModel)
    {
        outModel = LoadModelSync(m_Character);
        ASSERT_NE(outModel, nullptr);
        ASSERT_EQ(outModel->GetState(), AssetState::Loaded);
        ASSERT_NE(outModel->GetSkeletonId(), 0u) << "The target model has no skeleton.";
        std::error_code error;
        EXPECT_FALSE(fs::exists(SidecarFor(m_Character), error));
        const auto& rig = outModel->GetHumanoidRig();
        ASSERT_NE(rig, nullptr) << "The target has no humanoid rig after its load.";
        EXPECT_TRUE(rig->AutoGenerated());
        EXPECT_GE(rig->BoneMap().size(), 20u)
            << "The target auto-rig has <20 mapped bones; coverage gate is too lax.";
        std::printf("[B4] target rig: %zu bones mapped, %zu chains\n",
                    rig->BoneMap().size(), rig->Chains().size());
    }

    // The longest clip the source registered. Many pose-library entries have 1-frame duration, which is
    // uninteresting for the rotation-amplitude assertion; the longest clip is the cheapest "pick something with
    // motion" heuristic.
    static void PickLongestClip(const ModelAsset& source, uint32_t& outIndex, SharedPtr<AnimationClip>& outClip)
    {
        ASSERT_FALSE(source.GetEmbeddedClipGuids().empty())
            << "The source produced no embedded clips; Action extraction didn't run.";
        auto& clipStore = GERender::ClipStore::Instance();
        outIndex = 0;
        float bestDuration = 0.0f;
        for (const GUID& clipGuid : source.GetEmbeddedClipGuids())
        {
            const uint32_t clipIndex = clipStore.GetIndexIfPresent(clipGuid);
            if (clipIndex == 0) continue;
            auto candidate = clipStore.Get(clipIndex);
            if (!candidate) continue;
            if (candidate->GetDuration() > bestDuration)
            {
                bestDuration = candidate->GetDuration();
                outIndex = clipIndex;
                outClip = candidate;
            }
        }
        ASSERT_NE(outIndex, 0u) << "The source produced no registered clips in ClipStore.";
        ASSERT_NE(outClip, nullptr);
        std::printf("[B4] Source clip: index=%u duration=%.2fs channels=%zu\n",
                    outIndex, outClip->GetDuration(), outClip->GetChannels().size());
    }

    // Builds the automatic retarget map of the two models and drives kFrameCount frames of the clip at `clipIndex`
    // through HumanoidRetargetSystem's TestHooks::RunCPUEvaluateForTest, measuring the target's left shoulder, left
    // upper arm and spine against frame 0.
    static void DriveAndMeasure(const ModelAsset& source, const ModelAsset& target, const fs::path& sourceModelPath,
                                const fs::path& targetModelPath, uint32_t clipIndex, float duration, RetargetPeaks& out)
    {
        const HumanoidRig& sourceRig = *source.GetHumanoidRig();
        const HumanoidRig& targetRig = *target.GetHumanoidRig();
        auto retargetMap = std::make_shared<RetargetMap>(GUID(), RetargetMapPath(targetModelPath, sourceModelPath));
        retargetMap->SetSourceModelRef(source.GetGUID());
        retargetMap->SetTargetModelRef(target.GetGUID());
        AutoCreateRetargetMap(sourceRig, targetRig, *retargetMap);
        EXPECT_GT(retargetMap->ChainMap().size(), 0u)
            << "AutoCreateRetargetMap produced no chain pairings; the source and target rigs "
               "share no chains.";
        std::printf("[B4] RetargetMap: %zu chain pairings\n",
                    retargetMap->ChainMap().size());

        auto& skeletonStore = GERender::SkeletonStore::Instance();
        const uint32_t sourceSkeletonId = source.GetSkeletonId();
        const uint32_t targetSkeletonId = target.GetSkeletonId();
        const uint32_t targetRuntimeId = skeletonStore.CreateRuntime(targetSkeletonId);
        ASSERT_NE(targetRuntimeId, 0u);

        auto* targetSkeleton = skeletonStore.Get(targetSkeletonId);
        ASSERT_NE(targetSkeleton, nullptr);
        ASSERT_GT(targetSkeleton->BoneCount, 0u);
        std::printf("[B4] Target skeleton: %u bones, SkinJointCount=%u\n",
                    targetSkeleton->BoneCount, targetSkeleton->SkinJointCount);

        // Resolve canonical -> target-skeleton bone indices we'll measure.
        const uint32_t leftShoulderBone = ResolveCanonicalToTargetIndex(
            targetRig, HumanBone::LeftShoulder, *targetSkeleton);
        const uint32_t leftUpperArmBone = ResolveCanonicalToTargetIndex(
            targetRig, HumanBone::LeftUpperArm, *targetSkeleton);
        const uint32_t spineBone        = ResolveCanonicalToTargetIndex(
            targetRig, HumanBone::Spine, *targetSkeleton);

        const bool haveShoulder = (leftShoulderBone != ~0u && leftShoulderBone < targetSkeleton->BoneCount);
        const bool haveUpperArm = (leftUpperArmBone != ~0u && leftUpperArmBone < targetSkeleton->BoneCount);
        const bool haveSpine    = (spineBone        != ~0u && spineBone        < targetSkeleton->BoneCount);
        const uint32_t hipsBone = ResolveCanonicalToTargetIndex(targetRig, HumanBone::Hips, *targetSkeleton);
        ASSERT_LT(hipsBone, targetSkeleton->BoneCount) << "Target rig has no Hips mapping.";
        EXPECT_TRUE(haveShoulder || haveUpperArm)
            << "Target rig has no LeftShoulder or LeftUpperArm mapping; can't measure motion.";

        std::printf("[B4] Bone indices: LeftShoulder=%u, LeftUpperArm=%u, Spine=%u\n",
                    leftShoulderBone, leftUpperArmBone, spineBone);

        const float frameSeconds = (duration > 0.0f) ? (duration / static_cast<float>(kFrameCount)) : (1.0f / 30.0f);

        Mathematics::Quaternion frame0Shoulder = Mathematics::Quaternion::Identity();
        Mathematics::Quaternion frame0UpperArm = Mathematics::Quaternion::Identity();
        Mathematics::Quaternion frame0Spine    = Mathematics::Quaternion::Identity();

        for (int frame = 0; frame < kFrameCount; ++frame)
        {
            const float clipTime = static_cast<float>(frame) * frameSeconds;

            bool evaluated = false;
            ASSERT_NO_THROW({
                evaluated = GERender::TestHooks::RunCPUEvaluateForTest(
                    *retargetMap, sourceRig, targetRig, clipIndex,
                    /*sourceSkeletonId=*/sourceSkeletonId,
                    /*targetSkeletonId=*/targetSkeletonId,
                    /*targetRuntimeId=*/targetRuntimeId,
                    /*clipTime=*/clipTime);
            }) << "Frame " << frame << " threw an exception";
            if (!evaluated)
            {
                ADD_FAILURE() << "Frame " << frame << " evaluation returned false";
                continue;
            }
            ++out.FramesEvaluated;

            auto* runtime = skeletonStore.GetRuntime(targetRuntimeId);
            ASSERT_NE(runtime, nullptr);
            ASSERT_GE(runtime->CompactSkinMatrices.size(),
                      static_cast<size_t>(targetSkeleton->BoneCount) * 16u);

            // NaN / Inf sanity across all bones.
            for (uint32_t bone = 0; bone < targetSkeleton->BoneCount; ++bone)
            {
                const Mathematics::Matrix4x4 skinMatrix =
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[bone * 16]);
                if (!MatrixIsFinite(skinMatrix))
                {
                    out.EveryFrameFinite = false;
                    ADD_FAILURE() << "Frame " << frame << " bone " << bone
                                  << " skin matrix contains NaN/Inf";
                }
            }

            if (haveShoulder)
            {
                const Mathematics::Quaternion rotation = ExtractRotation(
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[leftShoulderBone * 16]));
                if (frame == 0) frame0Shoulder = rotation;
                out.ShoulderDegrees = std::max(out.ShoulderDegrees, AngleBetweenDegrees(rotation, frame0Shoulder));
            }
            if (haveUpperArm)
            {
                const Mathematics::Quaternion rotation = ExtractRotation(
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[leftUpperArmBone * 16]));
                if (frame == 0) frame0UpperArm = rotation;
                out.UpperArmDegrees = std::max(out.UpperArmDegrees, AngleBetweenDegrees(rotation, frame0UpperArm));
            }
            if (haveSpine)
            {
                const Mathematics::Quaternion rotation = ExtractRotation(
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[spineBone * 16]));
                if (frame == 0) frame0Spine = rotation;
                out.SpineDegrees = std::max(out.SpineDegrees, AngleBetweenDegrees(rotation, frame0Spine));
            }
            if (frame == 0)
                out.Frame0HipSkin = Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[hipsBone * 16]);
        }

        std::printf("[B4] Per-bone rotation amplitude (vs frame 0):\n");
        std::printf("  LeftShoulder: peak = %.2f degrees\n", out.ShoulderDegrees);
        std::printf("  LeftUpperArm: peak = %.2f degrees\n", out.UpperArmDegrees);
        std::printf("  Spine:        peak = %.2f degrees\n", out.SpineDegrees);
    }

    fs::path m_StagedRoot;
    fs::path m_ProjectDir;
    fs::path m_Character;
    fs::path m_WalkBlend;
    fs::path m_EllieBlend;
    fs::path m_ProfilePath;
    bool m_HasEllie = false;
    std::unique_ptr<AssetManager> m_AssetManager;
};

} // namespace

// The longest Ellie clip drives the written character for 30 frames: the output stays finite and a measured bone moves.
TEST_F(BlenderToFbxFixture, EllieClipDrivesFbxCharacterSkeleton)
{
    if (!m_HasEllie)
    {
        GTEST_SKIP() << "Ellie .blend bundle not present at " << m_EllieBlend.string()
                     << "; skipping cross-format E2E.";
    }

    SharedPtr<ModelAsset> targetModel;
    ASSERT_NO_FATAL_FAILURE(LoadTarget(targetModel));

    // ---- Load SOURCE .blend (Ellie animation bundle) --------------------
    auto sourceModel = LoadModelSync(m_EllieBlend);
    ASSERT_NE(sourceModel, nullptr);
    ASSERT_EQ(sourceModel->GetState(), AssetState::Loaded);
    const uint32_t sourceSkeletonId = sourceModel->GetSkeletonId();
    ASSERT_NE(sourceSkeletonId, 0u) << "Ellie .blend has no skeleton; B2 importer bug.";

    const auto* sourceSkeleton = GERender::SkeletonStore::Instance().Get(sourceSkeletonId);
    ASSERT_NE(sourceSkeleton, nullptr);
    EXPECT_GT(sourceSkeleton->BoneCount, 100u)
        << "Ellie .blend should produce a large rig (BlenRig has ~1800 bones).";
    std::printf("[B4] Ellie skeleton: %u bones\n", sourceSkeleton->BoneCount);

    // The .blend model keeps its automatic rig when the BlenRig name coverage passes. Its load writes no
    // rig file.
    std::error_code error;
    EXPECT_FALSE(fs::exists(SidecarFor(m_EllieBlend), error));
    auto sourceRig = sourceModel->GetHumanoidRig();
    if (!sourceRig)
    {
        // Diagnose by re-running the heuristic here so we can dump coverage
        // numbers into the test log — makes failures obvious.
        SkeletonProfile profile(::GameEngine::GUID(), m_ProfilePath);
        ASSERT_TRUE(profile.Load()) << m_ProfilePath.string();
        HumanoidNameMatcher matcher;
        const auto matchResult = matcher.MatchSkeleton(sourceSkeleton->BoneNames, sourceSkeleton->Parent, profile);
        std::printf("[B4] Ellie auto-import coverage: %.0f%% (required %u/%u)\n",
                    matchResult.Coverage * 100.0f,
                    matchResult.RequiredMatched, matchResult.RequiredTotal);
        // Print which canonical bones DID get mapped, so a real-failure
        // bisect can tell what slipped.
        for (const auto& mapping : matchResult.Mappings)
        {
            std::printf("[B4]   %-22s -> %s\n",
                        HumanBoneToString(mapping.Canonical),
                        mapping.SourceBoneName.c_str());
        }
        FAIL() << "Ellie .blend model has no humanoid rig. Heuristic "
                  "coverage was below the 80% threshold; see [B4] log lines "
                  "above for which bones missed.";
    }
    EXPECT_TRUE(sourceRig->AutoGenerated());
    EXPECT_GE(sourceRig->BoneMap().size(), 15u)
        << "Ellie auto-rig has <15 mapped bones; BlenRig matcher patterns are weak.";
    std::printf("[B4] Ellie rig: %zu bones mapped, %zu chains\n",
                sourceRig->BoneMap().size(), sourceRig->Chains().size());

    // Pick the longest registered clip across all 57+ Actions.
    uint32_t clipIndex = 0;
    SharedPtr<AnimationClip> clip;
    ASSERT_NO_FATAL_FAILURE(PickLongestClip(*sourceModel, clipIndex, clip));
    EXPECT_GT(clip->GetDuration(), 0.5f)
        << "Longest Ellie clip is too short (<0.5s) to drive a meaningful "
           "rotation across 30 frames.";

    RetargetPeaks peaks;
    ASSERT_NO_FATAL_FAILURE(
        DriveAndMeasure(*sourceModel, *targetModel, m_EllieBlend, m_Character, clipIndex, clip->GetDuration(), peaks));
    EXPECT_EQ(peaks.FramesEvaluated, kFrameCount);
    EXPECT_TRUE(peaks.EveryFrameFinite);

    // ---- Discrimination: at least ONE measurable bone moved ------------
    // Ellie's longest clip may be a face / pose-library entry that doesn't
    // animate the body. The cross-rig retargeting machinery should still
    // pass valid output through (no NaN, finite matrices), but motion
    // amplitude can legitimately be tiny. The threshold is permissive:
    // we want at least 5° of motion on the shoulder OR upper arm OR spine
    // across the 30-frame run. If everything stays below 0.5° we know the
    // retarget pipeline is silently zeroing.
    const float bestPeak = std::max({peaks.ShoulderDegrees, peaks.UpperArmDegrees, peaks.SpineDegrees});
    EXPECT_GT(bestPeak, 0.5f)
        << "Cross-format retarget produced near-T-pose output across all "
           "measured bones (peak: shoulder=" << peaks.ShoulderDegrees
        << ", upperArm=" << peaks.UpperArmDegrees << ", spine=" << peaks.SpineDegrees
        << "). Either the source clip animates only fingers / face, or the "
           "retarget pipeline is silently zeroing on cross-format input.";
}

// The Ellie test's twin on every machine: a 22-bone armature in Blender's deform names and its walk action,
// written in memory as a .blend, drive the written FBX character. The walk has no stride, and the twin measures no
// upper leg: it checks the shoulder, the spine's authored swing and the bind at frame 0.
TEST_F(BlenderToFbxFixture, WrittenBlendWalkDrivesFbxCharacterSkeleton)
{
    SharedPtr<ModelAsset> targetModel;
    ASSERT_NO_FATAL_FAILURE(LoadTarget(targetModel));

    auto sourceModel = LoadModelSync(m_WalkBlend);
    ASSERT_NE(sourceModel, nullptr);
    ASSERT_EQ(sourceModel->GetState(), AssetState::Loaded);
    const auto* sourceSkeleton = GERender::SkeletonStore::Instance().Get(sourceModel->GetSkeletonId());
    ASSERT_NE(sourceSkeleton, nullptr) << "The written .blend has no skeleton.";
    EXPECT_EQ(sourceSkeleton->BoneCount, TestFiles::FbxHumanoidBones().size());

    std::error_code error;
    EXPECT_FALSE(fs::exists(SidecarFor(m_WalkBlend), error));
    const auto& sourceRig = sourceModel->GetHumanoidRig();
    ASSERT_NE(sourceRig, nullptr) << "The written .blend has no humanoid rig after its load.";
    EXPECT_TRUE(sourceRig->AutoGenerated());
    EXPECT_GE(sourceRig->BoneMap().size(), 20u);
    std::printf("[B4] written .blend rig: %zu bones mapped, %zu chains\n",
                sourceRig->BoneMap().size(), sourceRig->Chains().size());

    uint32_t clipIndex = 0;
    SharedPtr<AnimationClip> clip;
    ASSERT_NO_FATAL_FAILURE(PickLongestClip(*sourceModel, clipIndex, clip));
    EXPECT_NEAR(clip->GetDuration(), TestFiles::kFbxWalkSeconds, 1.0e-3f);

    RetargetPeaks peaks;
    ASSERT_NO_FATAL_FAILURE(
        DriveAndMeasure(*sourceModel, *targetModel, m_WalkBlend, m_Character, clipIndex, clip->GetDuration(), peaks));
    EXPECT_EQ(peaks.FramesEvaluated, kFrameCount);
    EXPECT_TRUE(peaks.EveryFrameFinite);
    EXPECT_GT(peaks.ShoulderDegrees, 10.0f) << "the left shoulder stays near its rest across the walk";
    EXPECT_NEAR(peaks.SpineDegrees, TestFiles::kFbxWalkSpineSwingDegrees, 0.5f);

    // At frame 0 the source stands at its rest, so the target stands at its bind: the hip's skin matrix is the
    // identity. A wrong bind correction turns or moves the whole target here, while the peaks stay the same.
    constexpr float kSkinTolerance = 1.0e-3f;
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            EXPECT_NEAR(peaks.Frame0HipSkin[column][row], column == row ? 1.0f : 0.0f, kSkinTolerance)
                << "frame 0 hip skin [" << column << "][" << row << "]";
}
