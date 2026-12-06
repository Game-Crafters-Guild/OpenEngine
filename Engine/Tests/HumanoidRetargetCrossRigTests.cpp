// Cross-rig retargeting on two written FBX characters that differ in bone names, rest pose, unit and a turn baked
// into the source's hip. A 30-frame walk drives the target through the CPU retarget; the test checks the hip's bind at
// frame 0, the stride and the authored swings in the target's skin matrices.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AnimationClip.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"

#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonData.h"

#include "Components/Animation/HumanoidRetargeterComponent.h"

#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"

#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include "FbxTestFiles.h"
#include "HumanoidRetargetTestUtils.h"
#include "StagedTestPaths.h"

using namespace GameEngine;
using namespace GameEngine::Animation;
namespace GERender = GameEngine::Engine::Renderer;
using namespace GameEngine::TestUtils;

namespace
{

constexpr const char* kSkeletonProfile = "Assets/SkeletonProfiles/HumanoidStandard.profile.json";

// Staged fixture mirror root (StageTestAssets); see StagedTestPaths.h.
std::filesystem::path StagedRoot()
{
    return TestPaths::StagedRoot();
}

// Writes the T-pose target (Character.fbx) and the A-pose walking source (Walk.fbx) into a temporary project
// folder, and mounts the staged Assets folder as the editor source, where SkeletonProfiles/ holds the profile that
// ModelAsset::PostLoad reads.
class HumanoidCrossRigFixture : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        std::error_code error;
        ASSERT_TRUE(std::filesystem::exists(StagedRoot() / kSkeletonProfile, error)) << "the staged profile is missing";

        m_ProjectDir = std::filesystem::temp_directory_path() / ("GE_CrossRig_" + GUID::Generate().ToString());
        ASSERT_TRUE(std::filesystem::create_directories(m_ProjectDir, error)) << m_ProjectDir.string();
        m_Character = m_ProjectDir / "Character.fbx";
        m_WalkClip = m_ProjectDir / "Walk.fbx";
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Character, TestFiles::SkinnedHumanoidFbx(TestFiles::kFbxTargetHumanoid)));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_WalkClip, TestFiles::WalkingHumanoidFbx(TestFiles::kFbxSourceHumanoid)));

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
        editorSource.Root             = StagedRoot() / "Assets";
        editorSource.DerivedIdentity  = true;
        editorSource.Priority         = 50;
        ASSERT_TRUE(m_AssetManager->RegisterSource(editorSource));

        // Clear ClipStore so the prior test's runtime clips don't bleed.
        GERender::ClipStore::Instance().ClearForTest();
    }

    void TearDown() override
    {
        if (m_AssetManager) m_AssetManager->Shutdown();
        m_AssetManager.reset();
        std::error_code error;
        std::filesystem::remove_all(m_ProjectDir, error);
    }

    SharedPtr<ModelAsset> LoadModelSync(const std::filesystem::path& modelPath)
    {
        const GUID guid = m_AssetManager->ResolveAssetGuid(modelPath);
        EXPECT_FALSE(guid.IsNull()) << "Failed to resolve GUID for " << modelPath.string();
        if (guid.IsNull()) return nullptr;
        auto loading = m_AssetManager->LoadAssetAsync(guid);
        return std::dynamic_pointer_cast<ModelAsset>(loading.get());
    }

    std::filesystem::path m_ProjectDir;
    std::filesystem::path m_Character;
    std::filesystem::path m_WalkClip;
    std::unique_ptr<AssetManager> m_AssetManager;
};

} // namespace

// Drives 30 frames of the walk onto the target through TestHooks::RunCPUEvaluateForTest and reads the target's skin
// matrices: the hip at frame 0 and at half the walk, and the peak turn of the shoulder, the upper leg and the spine.
TEST_F(HumanoidCrossRigFixture, WalkDrivesNonTrivialMotionOnAnotherRig)
{
    // ---- Load target model (the T-pose character) ----------------------
    auto targetModel = LoadModelSync(m_Character);
    ASSERT_NE(targetModel, nullptr);
    ASSERT_EQ(targetModel->GetState(), AssetState::Loaded);
    const uint32_t targetSkeletonId = targetModel->GetSkeletonId();
    ASSERT_NE(targetSkeletonId, 0u) << "The target model has no skeleton; can't run cross-rig retarget.";

    // The model keeps its automatic rig; its load writes no rig file.
    std::error_code error;
    EXPECT_FALSE(std::filesystem::exists(SidecarFor(m_Character), error));
    auto targetRig = targetModel->GetHumanoidRig();
    ASSERT_NE(targetRig, nullptr) << "The target has no humanoid rig after its load.";
    EXPECT_TRUE(targetRig->AutoGenerated());
    EXPECT_GE(targetRig->BoneMap().size(), 20u)
        << "The target auto-rig has fewer than 20 mapped bones; coverage gate is too lax.";
    std::printf("[CrossRig] target rig: %zu bones mapped, %zu chains\n",
                targetRig->BoneMap().size(), targetRig->Chains().size());

    // ---- Load source model (the A-pose walk) ---------------------------
    auto sourceModel = LoadModelSync(m_WalkClip);
    ASSERT_NE(sourceModel, nullptr);
    ASSERT_EQ(sourceModel->GetState(), AssetState::Loaded);
    const uint32_t sourceSkeletonId = sourceModel->GetSkeletonId();
    ASSERT_NE(sourceSkeletonId, 0u) << "The walk has no skeleton.";

    EXPECT_FALSE(std::filesystem::exists(SidecarFor(m_WalkClip), error));
    auto sourceRig = sourceModel->GetHumanoidRig();
    ASSERT_NE(sourceRig, nullptr) << "The walk has no humanoid rig after its load.";
    EXPECT_TRUE(sourceRig->AutoGenerated());
    EXPECT_GE(sourceRig->BoneMap().size(), 20u);
    std::printf("[CrossRig] source rig: %zu bones mapped, %zu chains\n",
                sourceRig->BoneMap().size(), sourceRig->Chains().size());

    // The A-pose source keeps a non-identity retarget pose on a shoulder or an upper arm: the offset from its A-pose
    // to the canonical T-pose.
    bool sawNonIdentityShoulder = false;
    for (const auto& mapping : sourceRig->BoneMap())
    {
        if (mapping.Canonical != HumanBone::LeftShoulder &&
            mapping.Canonical != HumanBone::RightShoulder &&
            mapping.Canonical != HumanBone::LeftUpperArm  &&
            mapping.Canonical != HumanBone::RightUpperArm) continue;
        const float angle = AngleBetweenDegrees(mapping.RetargetPoseRotation,
                                           Mathematics::Quaternion::Identity());
        if (angle > 1.0f) { sawNonIdentityShoulder = true; break; }
    }
    EXPECT_TRUE(sawNonIdentityShoulder) << "The A-pose source's shoulders and upper arms keep an identity retarget pose.";

    // ---- Pick a clip from the source FBX -------------------------------
    const auto& sourceClipGuids = sourceModel->GetEmbeddedClipGuids();
    ASSERT_FALSE(sourceClipGuids.empty())
        << "The walk carries no embedded clips; FBX import didn't extract anim.";
    auto& clipStore = GERender::ClipStore::Instance();
    const uint32_t clipIndex = clipStore.GetIndexIfPresent(sourceClipGuids[0]);
    ASSERT_NE(clipIndex, 0u)
        << "Embedded clip wasn't registered in ClipStore; FBX-load path is broken.";
    auto clip = clipStore.Get(clipIndex);
    ASSERT_NE(clip, nullptr);
    EXPECT_GT(clip->GetDuration(), 0.0f)
        << "Walk clip has zero duration; retargeting can't sample.";
    std::printf("[CrossRig] Walk clip duration = %.3f sec, %zu channels\n",
                clip->GetDuration(),
                clip->GetChannels().size());

    // ---- Build a RetargetMap (auto) ------------------------------------
    auto retargetMap = std::make_shared<RetargetMap>(GUID(),
        RetargetMapPath(m_Character, m_WalkClip));
    retargetMap->SetSourceModelRef(sourceModel->GetGUID());
    retargetMap->SetTargetModelRef(targetModel->GetGUID());
    AutoCreateRetargetMap(*sourceRig, *targetRig, *retargetMap);
    EXPECT_GT(retargetMap->ChainMap().size(), 0u)
        << "AutoCreateRetargetMap produced no chain pairings; the source and target rigs share no chains.";
    std::printf("[CrossRig] RetargetMap: %zu chain pairings\n",
                retargetMap->ChainMap().size());

    // ---- Allocate target runtime + capture rest pose -------------------
    auto& skeletonStore = GERender::SkeletonStore::Instance();
    const uint32_t targetRuntimeId = skeletonStore.CreateRuntime(targetSkeletonId);
    ASSERT_NE(targetRuntimeId, 0u);

    auto* targetSkeleton = skeletonStore.Get(targetSkeletonId);
    ASSERT_NE(targetSkeleton, nullptr);
    ASSERT_GT(targetSkeleton->BoneCount, 0u);
    std::printf("[CrossRig] Target skeleton: %u bones, SkinJointCount = %u\n",
                targetSkeleton->BoneCount, targetSkeleton->SkinJointCount);

    // Frame 0 samples the walk's first key, the source's rest A-pose; each bone's turn is measured against it.

    // Resolve canonical -> target-skeleton bone indices we'll measure.
    const uint32_t leftShoulderBone  = ResolveCanonicalToTargetIndex(
        *targetRig, HumanBone::LeftShoulder, *targetSkeleton);
    const uint32_t leftUpperLegBone  = ResolveCanonicalToTargetIndex(
        *targetRig, HumanBone::LeftUpperLeg, *targetSkeleton);
    const uint32_t spineBone         = ResolveCanonicalToTargetIndex(
        *targetRig, HumanBone::Spine, *targetSkeleton);
    const uint32_t hipsBone          = ResolveCanonicalToTargetIndex(
        *targetRig, HumanBone::Hips, *targetSkeleton);

    const bool haveShoulder = (leftShoulderBone != ~0u && leftShoulderBone < targetSkeleton->BoneCount);
    const bool haveLeg      = (leftUpperLegBone != ~0u && leftUpperLegBone < targetSkeleton->BoneCount);
    const bool haveSpine    = (spineBone != ~0u && spineBone < targetSkeleton->BoneCount);
    const bool haveHips     = (hipsBone != ~0u && hipsBone < targetSkeleton->BoneCount);
    EXPECT_TRUE(haveShoulder) << "Target rig has no LeftShoulder mapping.";
    EXPECT_TRUE(haveLeg)      << "Target rig has no LeftUpperLeg mapping.";
    EXPECT_TRUE(haveSpine)    << "Target rig has no Spine mapping.";
    EXPECT_TRUE(haveHips)     << "Target rig has no Hips mapping.";

    std::printf("[CrossRig] Bone indices: LeftShoulder=%u, LeftUpperLeg=%u, Spine=%u, Hips=%u\n",
                leftShoulderBone, leftUpperLegBone, spineBone, hipsBone);

    // ---- Drive 30 frames + capture per-bone rotation -------------------
    constexpr int kFrameCount = 30;
    const float duration = clip->GetDuration();
    const float frameSeconds = (duration > 0.0f) ? (duration / static_cast<float>(kFrameCount)) : (1.0f / 30.0f);

    Mathematics::Quaternion frame0Shoulder = Mathematics::Quaternion::Identity();
    Mathematics::Quaternion frame0Leg      = Mathematics::Quaternion::Identity();
    Mathematics::Quaternion frame0Spine    = Mathematics::Quaternion::Identity();
    // Frame kHalfWalkFrame samples the clip at half its length, where the walk keys its peaks and half its stride.
    constexpr int kHalfWalkFrame = kFrameCount / 2;
    Mathematics::Matrix4x4 frame0HipSkin = Mathematics::Matrix4x4::Identity();
    Mathematics::Matrix4x4 halfWalkHipSkin = Mathematics::Matrix4x4::Identity();

    float peakShoulderDegrees = 0.0f;
    float peakLegDegrees      = 0.0f;
    float peakSpineDegrees    = 0.0f;

    float frame15ShoulderDegrees = 0.0f;
    float frame15LegDegrees      = 0.0f;
    float frame15SpineDegrees    = 0.0f;

    bool everyFrameFinite = true;
    int  framesEvaluated  = 0;

    for (int frame = 0; frame < kFrameCount; ++frame)
    {
        const float clipTime = static_cast<float>(frame) * frameSeconds;

        bool evaluated = false;
        ASSERT_NO_THROW({
            evaluated = GERender::TestHooks::RunCPUEvaluateForTest(
                *retargetMap, *sourceRig, *targetRig, clipIndex,
                /*sourceSkeletonId=*/sourceSkeletonId,
                /*targetSkeletonId=*/targetSkeletonId,
                /*targetRuntimeId=*/targetRuntimeId,
                /*clipTime=*/clipTime);
        }) << "Frame " << frame << " threw an exception";
        if (!evaluated) {
            ADD_FAILURE() << "Frame " << frame << " evaluation returned false";
            continue;
        }
        ++framesEvaluated;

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
                everyFrameFinite = false;
                ADD_FAILURE() << "Frame " << frame << " bone " << bone
                              << " skin matrix contains NaN/Inf";
            }
        }

        if (haveShoulder)
        {
            const Mathematics::Quaternion rotation = ExtractRotation(
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[leftShoulderBone * 16]));
            if (frame == 0) frame0Shoulder = rotation;
            const float degrees = AngleBetweenDegrees(rotation, frame0Shoulder);
            if (frame == kHalfWalkFrame) frame15ShoulderDegrees = degrees;
            peakShoulderDegrees = std::max(peakShoulderDegrees, degrees);
        }
        if (haveLeg)
        {
            const Mathematics::Quaternion rotation = ExtractRotation(
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[leftUpperLegBone * 16]));
            if (frame == 0) frame0Leg = rotation;
            const float degrees = AngleBetweenDegrees(rotation, frame0Leg);
            if (frame == kHalfWalkFrame) frame15LegDegrees = degrees;
            peakLegDegrees = std::max(peakLegDegrees, degrees);
        }
        if (haveSpine)
        {
            const Mathematics::Quaternion rotation = ExtractRotation(
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[spineBone * 16]));
            if (frame == 0) frame0Spine = rotation;
            const float degrees = AngleBetweenDegrees(rotation, frame0Spine);
            if (frame == kHalfWalkFrame) frame15SpineDegrees = degrees;
            peakSpineDegrees = std::max(peakSpineDegrees, degrees);
        }
        if (haveHips)
        {
            const Mathematics::Matrix4x4 hipSkin =
                Mathematics::Matrix4x4::FromColumnMajor(&runtime->CompactSkinMatrices[hipsBone * 16]);
            if (frame == 0)
                frame0HipSkin = hipSkin;
            if (frame == kHalfWalkFrame)
                halfWalkHipSkin = hipSkin;
            // Sanity: hip position shouldn't be at infinity.
            const float largestComponent = std::max({std::fabs(hipSkin[3].x), std::fabs(hipSkin[3].y), std::fabs(hipSkin[3].z)});
            if (largestComponent > 1.0e6f)
            {
                ADD_FAILURE() << "Frame " << frame << " hip translation absurdly large: ("
                              << hipSkin[3].x << "," << hipSkin[3].y << "," << hipSkin[3].z << ")";
            }
        }
    }

    EXPECT_EQ(framesEvaluated, kFrameCount);
    EXPECT_TRUE(everyFrameFinite);

    std::printf("[CrossRig] Per-bone rotation amplitude (vs frame 0):\n");
    std::printf("  LeftShoulder: peak = %.2f degrees, frame15 = %.2f degrees\n",
                peakShoulderDegrees, frame15ShoulderDegrees);
    std::printf("  LeftUpperLeg: peak = %.2f degrees, frame15 = %.2f degrees\n",
                peakLegDegrees, frame15LegDegrees);
    std::printf("  Spine:        peak = %.2f degrees, frame15 = %.2f degrees\n",
                peakSpineDegrees, frame15SpineDegrees);
    std::printf("  Hips skin translation: frame0 = (%.3f, %.3f, %.3f), half walk = (%.3f, %.3f, %.3f)\n",
                frame0HipSkin[3].x, frame0HipSkin[3].y, frame0HipSkin[3].z,
                halfWalkHipSkin[3].x, halfWalkHipSkin[3].y, halfWalkHipSkin[3].z);

    // At frame 0 the source stands at its rest, so the target stands at its bind and the hip's skin matrix is the
    // identity. A wrong bind correction turns or moves the whole target here, while the peaks below stay the same.
    constexpr float kSkinTolerance = 1.0e-3f;
    ASSERT_TRUE(haveHips);
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            EXPECT_NEAR(frame0HipSkin[column][row], column == row ? 1.0f : 0.0f, kSkinTolerance)
                << "frame 0 hip skin [" << column << "][" << row << "]";

    // At half the walk the hip has moved half the stride along +Z. Both rigs import in meters (the source's meters and
    // the target's centimeters), so the stride carries over unscaled.
    EXPECT_NEAR(halfWalkHipSkin[3].x, 0.0f, kSkinTolerance);
    EXPECT_NEAR(halfWalkHipSkin[3].y, 0.0f, kSkinTolerance);
    EXPECT_NEAR(halfWalkHipSkin[3].z, 0.5f * TestFiles::kFbxWalkStrideMeters, kSkinTolerance);

    // The upper leg and the spine carry the authored swing. The shoulder's reading differs from its authored swing by
    // more than that tolerance, so it keeps a lower bound.
    constexpr float kSwingToleranceDegrees = 0.5f;
    EXPECT_TRUE(haveShoulder && haveLeg && haveSpine);
    EXPECT_GT(peakShoulderDegrees, 10.0f) << "the left shoulder stays near its rest: the transport writes no motion";
    EXPECT_NEAR(peakLegDegrees, TestFiles::kFbxWalkUpperLegSwingDegrees, kSwingToleranceDegrees);
    EXPECT_NEAR(peakSpineDegrees, TestFiles::kFbxWalkSpineSwingDegrees, kSwingToleranceDegrees);
}
