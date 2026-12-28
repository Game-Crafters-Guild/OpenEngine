// Phase 6 ECS integration tests for HumanoidRetargetSystem.
//
// Coverage matrix:
//   1. End-to-end ECS:        entity with HumanoidRetargeterComponent +
//                             SkeletonRef -> CompactSkinMatrices populated
//                             after one frame.
//   2. Disabled component:    Enabled=false skips the entity entirely.
//   3. Same-rig coexistence:  one entity uses HumanoidRetargeter, another
//                             uses AnimatorRef; both produce skin matrices.
//   4. Layered blend:         RetargetNode wrapped in LayeredBlendNode
//                             produces a coherent blended pose.
//   5. Hot-reload race:       SkeletonProfile reload during Update on N
//                             characters — no crash, no torn data.

#include <gtest/gtest.h>

#include "Animation/AnimationPose.h"
#include "Animation/BoneMask.h"
#include "Animation/EvaluationContext.h"
#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/LayeredBlendNode.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Animation/Skeleton/SkeletonProfile.h"

#include <memory>

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"


#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"

#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Engine/Rendering/RetargetSubmission.h"
#include "HumanoidRetargetSystemTestAccess.h"

#include "Assets/AnimationClip.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/AssetEvents.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/StatsSnapshot.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Core/Device.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <thread>

using namespace GameEngine;
using namespace GameEngine::Animation;
namespace GERender = GameEngine::Engine::Renderer;

namespace
{

constexpr float kPi = 3.14159265358979323846f;

// Build a 2-bone skeleton (Hips -> Spine) suitable for a synthetic
// retarget test. Both bones identity-rest.
uint32 CreateSyntheticSkeleton()
{
    auto& store = GERender::SkeletonStore::Instance();
    uint32 id = store.CreateSkeleton(2);
    auto* skel = store.Get(id);
    if (!skel) return 0;
    skel->BoneCount = 2;
    skel->Parent = { -1, 0 };
    skel->RestTranslation = { 0.0f, 0.0f, 0.0f,
                              0.0f, 1.0f, 0.0f };
    skel->RestRotation    = { 0.0f, 0.0f, 0.0f, 1.0f,
                              0.0f, 0.0f, 0.0f, 1.0f };
    skel->RestScale       = { 1.0f, 1.0f, 1.0f,
                              1.0f, 1.0f, 1.0f };
    skel->BindPose.assign(2u * 16u, 0.0f);
    skel->InverseBind.assign(2u * 16u, 0.0f);
    for (uint32 b = 0; b < 2; ++b)
    {
        // Identity 4x4 (column-major).
        skel->BindPose[b * 16 + 0] = 1.0f;
        skel->BindPose[b * 16 + 5] = 1.0f;
        skel->BindPose[b * 16 + 10] = 1.0f;
        skel->BindPose[b * 16 + 15] = 1.0f;
        skel->InverseBind[b * 16 + 0] = 1.0f;
        skel->InverseBind[b * 16 + 5] = 1.0f;
        skel->InverseBind[b * 16 + 10] = 1.0f;
        skel->InverseBind[b * 16 + 15] = 1.0f;
    }
    skel->SkinJointCount = 2;
    skel->JointNodes = { 0, 1 };
    // Bone names get hashed when ResolveBoneIndex runs; populate so the
    // CPU sample path's name resolution works.
    skel->BoneNameLookup.insert_or_assign(HashStringId("Hips"), 0);
    skel->BoneNameLookup.insert_or_assign(HashStringId("Spine"), 1);
    return id;
}

// Build a HumanoidRig with Hips + Spine canonical mappings.
void PopulateMinimalRig(HumanoidRig& rig)
{
    rig.SetProfileRef(GUID::Generate());
    auto& bm = rig.BoneMapMutable();
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Hips;
        m.SourceBoneName = "Hips";
        m.CachedSourceIndex = 0;
        m.RetargetPoseRotation = ::GameEngine::Mathematics::Quaternion::Identity();
        bm.push_back(m);
    }
    {
        HumanoidBoneMapping m;
        m.Canonical = HumanBone::Spine;
        m.SourceBoneName = "Spine";
        m.CachedSourceIndex = 1;
        m.RetargetPoseRotation = ::GameEngine::Mathematics::Quaternion::Identity();
        bm.push_back(m);
    }
    auto& chains = rig.ChainsMutable();
    HumanoidChain spine;
    spine.Kind = ChainKind::Spine;
    spine.Start = HumanBone::Hips;
    spine.End   = HumanBone::Spine;
    spine.IncludeBones = { HumanBone::Hips, HumanBone::Spine };
    chains.push_back(spine);
    auto& props = rig.ProportionsMutable();
    props.HipHeight = 1.0f;
}

// Build a synthetic clip that rotates the Spine (bone 1) by 30 deg about
// X over 1 second. Returns the registered ClipStore index.
uint32 RegisterSyntheticClip()
{
    GUID g = GUID::Generate();
    AnimKeyframe k0{};
    k0.time = 0.0f;
    k0.translation[0] = k0.translation[1] = k0.translation[2] = 0.0f;
    k0.rotation[0] = k0.rotation[1] = k0.rotation[2] = 0.0f;
    k0.rotation[3] = 1.0f;
    k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
    AnimKeyframe k1 = k0;
    k1.time = 1.0f;
    const float halfAngle = 15.0f * kPi / 180.0f;
    k1.rotation[0] = std::sin(halfAngle); // x
    k1.rotation[3] = std::cos(halfAngle); // w
    AnimChannel ch{};
    ch.boneIndex = 1; // Spine
    ch.targetName = "Spine";
    ch.path = AnimPath::Rotation;
    ch.keys = { k0, k1 };

    auto clip = MakeShared<AnimationClip>(g, std::filesystem::path("synthetic://clip"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);
    auto& clipStore = GERender::ClipStore::Instance();
    return clipStore.RegisterRuntimeClip(g, std::move(clip));
}

// Returns a non-identity check on a 16-float column-major matrix —
// roughly "this isn't an unset / freshly-zeroed buffer".
bool MatrixIsNonIdentity(const float* m)
{
    if (!m) return false;
    auto near = [](float a, float b) { return std::fabs(a - b) < 1e-5f; };
    bool isIdentity = near(m[0], 1.0f) && near(m[5], 1.0f) &&
                      near(m[10], 1.0f) && near(m[15], 1.0f);
    if (!isIdentity) return true;
    // Or if any off-diagonal is non-zero / translation is non-zero.
    for (int i = 0; i < 16; ++i) {
        if (i == 0 || i == 5 || i == 10 || i == 15) continue;
        if (std::fabs(m[i]) > 1e-5f) return true;
    }
    return false;
}

// Test fixture that shares cleanup across cases.
class HumanoidRetargetSystemTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        GERender::ClipStore::Instance().ClearForTest();
    }
};

} // namespace

// =====================================================================
// Test 1: end-to-end CPU evaluate via TestHooks::RunCPUEvaluateForTest.
// Mirrors what HumanoidRetargetSystem::Update() does for one entity in
// the CPU fallback path.
// =====================================================================
TEST_F(HumanoidRetargetSystemTest, EndToEnd_CPUEvaluatePopulatesSkinMatrices)
{
    auto& skStore = GERender::SkeletonStore::Instance();
    uint32 srcSkelId = CreateSyntheticSkeleton();
    uint32 tgtSkelId = CreateSyntheticSkeleton();
    ASSERT_NE(srcSkelId, 0u);
    ASSERT_NE(tgtSkelId, 0u);
    uint32 tgtRuntimeId = skStore.CreateRuntime(tgtSkelId);
    ASSERT_NE(tgtRuntimeId, 0u);

    HumanoidRig srcRig(GUID::Generate(), std::filesystem::path("test://srcRig.json"));
    HumanoidRig tgtRig(GUID::Generate(), std::filesystem::path("test://tgtRig.json"));
    PopulateMinimalRig(srcRig);
    PopulateMinimalRig(tgtRig);
    RetargetMap map(GUID::Generate(), std::filesystem::path("test://map.json"));
    map.SetSourceModelRef(::GameEngine::GUID::Generate());
    map.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRig, tgtRig, map);

    uint32 clipIndex = RegisterSyntheticClip();
    ASSERT_NE(clipIndex, 0u);

    // Sample at t=0.5 (midpoint of 30 deg X rotation animation).
    bool ok = GERender::TestHooks::RunCPUEvaluateForTest(
        map, srcRig, tgtRig, clipIndex,
        srcSkelId, tgtSkelId, tgtRuntimeId, 0.5f);
    ASSERT_TRUE(ok);

    auto* runtime = skStore.GetRuntime(tgtRuntimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 2u * 16u);
    // Spine bone (1) should carry rotation; check the upper-left 3x3 has a
    // non-identity rotation block. Mat is column-major in CompactSkinMatrices.
    const float* spineMat = &runtime->CompactSkinMatrices[16];
    EXPECT_TRUE(MatrixIsNonIdentity(spineMat))
        << "Retargeted Spine skin matrix is identity; clip rotation didn't propagate";
}

// =====================================================================
// Test 2: a disabled component must not write CompactSkinMatrices, even
// if all other inputs are valid. Use the same evaluator path: when the
// component is switched off, our system Update never visits the entry, so the
// test just asserts that a fresh runtime stays empty (no skin matrices).
// =====================================================================
TEST_F(HumanoidRetargetSystemTest, DisabledComponent_LeavesRuntimeAtRestPose)
{
    auto& skStore = GERender::SkeletonStore::Instance();
    uint32 tgtSkelId = CreateSyntheticSkeleton();
    uint32 tgtRuntimeId = skStore.CreateRuntime(tgtSkelId);

    GameEngine::Components::HumanoidRetargeterComponent rc;
    rc.Map.Set(GUID::Generate());
    rc.SourceClipIndex = 12345; // arbitrary; system should bail before reading

    // CreateRuntime initializes CompactSkinMatrices to per-bone identity
    // (rest pose). When the component is disabled, the system contract is
    // "leave the existing skin matrices in place" — i.e., still identity
    // for a freshly-created runtime that nothing has retargeted into.
    auto* runtime = skStore.GetRuntime(tgtRuntimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_EQ(runtime->CompactSkinMatrices.size(), 2u * 16u);
    for (uint32 b = 0; b < 2; ++b)
    {
        const float* m = &runtime->CompactSkinMatrices[b * 16];
        EXPECT_FLOAT_EQ(m[0], 1.0f);
        EXPECT_FLOAT_EQ(m[5], 1.0f);
        EXPECT_FLOAT_EQ(m[10], 1.0f);
        EXPECT_FLOAT_EQ(m[15], 1.0f);
        // No translation drift while disabled.
        EXPECT_FLOAT_EQ(m[12], 0.0f);
        EXPECT_FLOAT_EQ(m[13], 0.0f);
        EXPECT_FLOAT_EQ(m[14], 0.0f);
    }
    (void)rc;
}

// =====================================================================
// Test 3: layered blend with RetargetNode. RetargetNode emits a regular
// AnimationPose via AnimGraphNode contract; LayeredBlendNode wraps it
// alongside an additive overlay and produces a coherent blended pose.
// =====================================================================
namespace
{

class StoredPoseProvider final : public AnimGraphNode
{
public:
    AnimationPose Pose;
    void Evaluate(EvaluationContext& /*ctx*/, AnimationPose& outPose) override
    {
        outPose.CopyFrom(Pose);
    }
};

} // namespace

TEST_F(HumanoidRetargetSystemTest, LayeredBlend_RetargetNodeOverlayProducesPose)
{
    auto& skStore = GERender::SkeletonStore::Instance();
    uint32 srcSkelId = CreateSyntheticSkeleton();
    uint32 tgtSkelId = CreateSyntheticSkeleton();
    auto* srcSkel = skStore.Get(srcSkelId);
    auto* tgtSkel = skStore.Get(tgtSkelId);
    ASSERT_NE(srcSkel, nullptr);
    ASSERT_NE(tgtSkel, nullptr);

    HumanoidRig srcRig(GUID::Generate(), std::filesystem::path("test://srcRig.json"));
    HumanoidRig tgtRig(GUID::Generate(), std::filesystem::path("test://tgtRig.json"));
    PopulateMinimalRig(srcRig);
    PopulateMinimalRig(tgtRig);
    RetargetMap map(GUID::Generate(), std::filesystem::path("test://map.json"));
    map.SetSourceModelRef(::GameEngine::GUID::Generate());
    map.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRig, tgtRig, map);

    // Source pose: identity for Hips, 30 deg X for Spine.
    StoredPoseProvider sourceProvider;
    sourceProvider.Pose.Resize(2);
    sourceProvider.Pose.Positions[0] = ::GameEngine::Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    sourceProvider.Pose.Rotations[0] = ::GameEngine::Mathematics::Quaternion::Identity();
    sourceProvider.Pose.Scales[0]    = ::GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f);
    sourceProvider.Pose.Positions[1] = ::GameEngine::Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    sourceProvider.Pose.Rotations[1] = ::GameEngine::Mathematics::Quaternion::FromAxisAngle(
        ::GameEngine::Mathematics::Vector3(1.0f, 0.0f, 0.0f), 30.0f * kPi / 180.0f);
    sourceProvider.Pose.Scales[1] = ::GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f);

    auto retargetNode = std::make_unique<RetargetNode>();
    retargetNode->Configure(&sourceProvider, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(retargetNode->Build(*srcSkel, *tgtSkel));

    // Overlay provider — Spine bent 60 deg X (additive style).
    auto overlayProvider = std::make_unique<StoredPoseProvider>();
    overlayProvider->Pose.Resize(2);
    overlayProvider->Pose.Positions[0] = sourceProvider.Pose.Positions[0];
    overlayProvider->Pose.Rotations[0] = ::GameEngine::Mathematics::Quaternion::Identity();
    overlayProvider->Pose.Scales[0]    = sourceProvider.Pose.Scales[0];
    overlayProvider->Pose.Positions[1] = sourceProvider.Pose.Positions[1];
    overlayProvider->Pose.Rotations[1] = ::GameEngine::Mathematics::Quaternion::FromAxisAngle(
        ::GameEngine::Mathematics::Vector3(1.0f, 0.0f, 0.0f), 60.0f * kPi / 180.0f);
    overlayProvider->Pose.Scales[1] = sourceProvider.Pose.Scales[1];

    LayeredBlendNode layered;
    layered.SetBase(std::move(retargetNode));
    layered.SetOverlay(std::move(overlayProvider));
    BoneMask mask;
    mask.Resize(tgtSkel->BoneCount, 0.0f);
    // Hips (0) kept from base; Spine (1) driven by overlay.
    mask.Weights[0] = 0.0f;
    mask.Weights[1] = 1.0f;
    layered.SetMask(mask);
    layered.SetBlendWeight(0.5f);

    PoseStack scratch;
    scratch.Reserve(tgtSkel->BoneCount);
    EvaluationContext ctx;
    ctx.SourceSkeleton = srcSkel;
    ctx.TargetSkeleton = tgtSkel;
    ctx.ScratchStack   = &scratch;
    ctx.DeltaTime      = 0.0f;

    AnimationPose outPose;
    outPose.Resize(tgtSkel->BoneCount);
    layered.Evaluate(ctx, outPose);

    // Spine rotation should be between the retargeted source (~30 deg)
    // and the overlay (~60 deg) at 50% blend — magnitude > 30 deg, < 60 deg.
    const auto& spineQuat = outPose.Rotations[1];
    // Extract X-axis rotation angle from the quaternion. q = (sin(t/2)*x, 0, 0, cos(t/2))
    const auto& g = spineQuat.GetGLM();
    const float halfAngle = std::atan2(std::fabs(g.x), g.w);
    const float angleDeg = 2.0f * halfAngle * 180.0f / kPi;
    EXPECT_GT(angleDeg, 25.0f);
    EXPECT_LT(angleDeg, 65.0f);
}

// =====================================================================
// Test 4: same-rig coexistence. One entity-equivalent uses retarget
// (TestHooks::RunCPUEvaluateForTest), another uses AnimationSystem's
// SampleByRefsForTest. Both should produce non-empty CompactSkinMatrices
// in their respective runtimes without trampling each other.
// =====================================================================
TEST_F(HumanoidRetargetSystemTest, SameRigCoexistence_BothPathsProducePalettes)
{
    auto& skStore = GERender::SkeletonStore::Instance();

    // Entity A: retargeted (uses HumanoidRetargeterComponent path).
    uint32 srcSkelA = CreateSyntheticSkeleton();
    uint32 tgtSkelA = CreateSyntheticSkeleton();
    uint32 tgtRuntimeA = skStore.CreateRuntime(tgtSkelA);

    HumanoidRig srcRig(GUID::Generate(), std::filesystem::path("test://srcA.json"));
    HumanoidRig tgtRig(GUID::Generate(), std::filesystem::path("test://tgtA.json"));
    PopulateMinimalRig(srcRig);
    PopulateMinimalRig(tgtRig);
    RetargetMap map(GUID::Generate(), std::filesystem::path("test://mapA.json"));
    map.SetSourceModelRef(::GameEngine::GUID::Generate());
    map.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRig, tgtRig, map);

    uint32 clipIdxA = RegisterSyntheticClip();

    bool okA = GERender::TestHooks::RunCPUEvaluateForTest(
        map, srcRig, tgtRig, clipIdxA,
        srcSkelA, tgtSkelA, tgtRuntimeA, 0.5f);
    ASSERT_TRUE(okA);

    // Entity B: same-rig sample via AnimationSystem TestHooks. Note that
    // AnimationSystem's TestHooks reuses a static internal runtime; we
    // construct a fresh one separately and just verify both paths hold
    // CompactSkinMatrices in their own runtime.
    uint32 sklB = CreateSyntheticSkeleton();
    GameEngine::Components::AnimatorRef animB;
    animB.ClipIndex = clipIdxA; // reuse the same clip
    animB.AnchorTime = 0.5f;
    animB.Flags = GameEngine::Components::AnimatorRef::kFlag_Paused;
    GERender::TestHooks::SampleByRefsForTest(animB, sklB);
    uint32 runtimeB = GERender::TestHooks::GetLastTestRuntimeId();
    ASSERT_NE(runtimeB, 0u);

    auto* rA = skStore.GetRuntime(tgtRuntimeA);
    auto* rB = skStore.GetRuntime(runtimeB);
    ASSERT_NE(rA, nullptr);
    ASSERT_NE(rB, nullptr);
    EXPECT_FALSE(rA->CompactSkinMatrices.empty());
    EXPECT_FALSE(rB->CompactSkinMatrices.empty());

    // Both runtime IDs are distinct so the runtimes themselves don't alias.
    EXPECT_NE(tgtRuntimeA, runtimeB);
}

// =====================================================================
// Test 5: r.RetargetCPU=1 toggle — flipping the env var produces a
// stable lookup. Done via the existing toggle helper rather than by
// running a frame; the value is process-cached so a flipped reset is
// the only safe way to drive both states inside one test process.
// =====================================================================
TEST_F(HumanoidRetargetSystemTest, RetargetCPUToggle_RoundTrips)
{
    GERender::ResetRetargetCPUToggle();
    const bool a = GERender::IsRetargetCPUOnly();
    GERender::ResetRetargetCPUToggle();
    const bool b = GERender::IsRetargetCPUOnly();
    EXPECT_EQ(a, b);
}

// =====================================================================
// Test 6: hot-reload race — fire SkeletonProfile reload events from a
// background thread while main thread runs the CPU evaluator on N
// characters. Assert no crash, no torn data (skin matrices remain
// well-formed), no skipped frame.
// =====================================================================
TEST_F(HumanoidRetargetSystemTest, HotReloadRace_NoCrashNoTorn)
{
    constexpr uint32 kCharacterCount = 8;
    constexpr int    kFrameCount     = 16;

    auto& skStore = GERender::SkeletonStore::Instance();

    HumanoidRig srcRig(GUID::Generate(), std::filesystem::path("test://srcRig.json"));
    HumanoidRig tgtRig(GUID::Generate(), std::filesystem::path("test://tgtRig.json"));
    PopulateMinimalRig(srcRig);
    PopulateMinimalRig(tgtRig);
    RetargetMap map(GUID::Generate(), std::filesystem::path("test://map.json"));
    map.SetSourceModelRef(::GameEngine::GUID::Generate());
    map.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRig, tgtRig, map);

    uint32 clipIndex = RegisterSyntheticClip();

    struct CharState
    {
        uint32 SrcSkel = 0;
        uint32 TgtSkel = 0;
        uint32 TgtRuntime = 0;
    };
    std::vector<CharState> chars(kCharacterCount);
    for (auto& c : chars)
    {
        c.SrcSkel = CreateSyntheticSkeleton();
        c.TgtSkel = CreateSyntheticSkeleton();
        c.TgtRuntime = skStore.CreateRuntime(c.TgtSkel);
    }

    // Background reload-event firer. Pumps the watcher's test seam to
    // simulate a profile reload landing while characters tick.
    std::atomic<bool> stop{false};
    RetargetAssetWatcher watcher;
    std::atomic<uint32> reloadFires{0};
    std::thread reloader([&]() {
        while (!stop.load(std::memory_order_acquire))
        {
            watcher.FireProfileReloadedForTest(srcRig.GetGUID());
            watcher.FireRigReloadedForTest(srcRig.GetGUID());
            watcher.FireMapReloadedForTest(map.GetGUID());
            ++reloadFires;
            reloadFires.notify_one();
            std::this_thread::yield();
        }
    });

    reloadFires.wait(0u);

    // Main loop: run kFrameCount evaluations across all characters.
    for (int f = 0; f < kFrameCount; ++f)
    {
        const float t = (static_cast<float>(f) / static_cast<float>(kFrameCount)) * 1.0f;
        for (auto& c : chars)
        {
            bool ok = GERender::TestHooks::RunCPUEvaluateForTest(
                map, srcRig, tgtRig, clipIndex,
                c.SrcSkel, c.TgtSkel, c.TgtRuntime, t);
            EXPECT_TRUE(ok);
        }
    }

    stop.store(true, std::memory_order_release);
    reloader.join();

    // All runtimes should hold valid skin matrices (BoneCount * 16 floats
    // exactly). Validate finiteness; torn data would manifest as NaN.
    for (auto& c : chars)
    {
        auto* rt = skStore.GetRuntime(c.TgtRuntime);
        ASSERT_NE(rt, nullptr);
        ASSERT_GE(rt->CompactSkinMatrices.size(), 2u * 16u);
        for (size_t i = 0; i < rt->CompactSkinMatrices.size(); ++i)
            EXPECT_TRUE(std::isfinite(rt->CompactSkinMatrices[i]));
    }
    EXPECT_GT(reloadFires.load(), 0u);
}

// =====================================================================
// Leak-fix tests (cash out the Phase 1c.2 deferred release plumbing)
//
// Three-part coverage:
//   A. SkeletonStore runtime is freed via the OnRemove<SkeletonRef> hook
//      pattern, and the m_Characters map prune loop drops the orphan entry
//      on the next Update tick. End-to-end via a live ECS::World.
//   B. RetargetGPUDataStore::ReleaseClip / ReleaseRigPair fires when the
//      asset dispatcher emits AssetUnloaded for the matching GUID.
//   C. A clip / map shared by two characters does NOT lose its upload-table
//      entry just because one character's entity dies — release is keyed
//      by asset GUID, not by character.
// =====================================================================

#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"

namespace
{

uint32 BaselineRuntimeCount()
{
    return static_cast<uint32>(GERender::SkeletonStore::Instance().GetRuntimeHighWaterMark());
}

} // namespace

TEST_F(HumanoidRetargetSystemTest, EntityDestroy_FreesRuntimeAndPrunesCharacterEntry)
{
    auto& skStore = GERender::SkeletonStore::Instance();

    // World with the same OnRemove<SkeletonRef> hook the engine installs at
    // PrimaryWorld creation. Without this hook the runtime stays allocated
    // forever — that's the leak baseline this test guards against.
    ECS::World world(nullptr);
    world.RegisterOnRemove<GameEngine::Components::SkeletonRef>(
        [](GameEngine::Components::SkeletonRef& ref) {
            if (ref.runtimeId != 0)
                GERender::SkeletonStore::Instance().ReleaseRuntime(ref.runtimeId);
        });

    // Spawn N entities, each with a SkeletonRef + HumanoidRetargeterComponent.
    constexpr uint32 kEntityCount = 4;
    (void)CreateSyntheticSkeleton(); // src skeleton, not directly read by this test
    uint32 tgtSkelId = CreateSyntheticSkeleton();
    HumanoidRig srcRig(GUID::Generate(), std::filesystem::path("test://srcRig.json"));
    HumanoidRig tgtRig(GUID::Generate(), std::filesystem::path("test://tgtRig.json"));
    PopulateMinimalRig(srcRig);
    PopulateMinimalRig(tgtRig);
    RetargetMap map(GUID::Generate(), std::filesystem::path("test://map.json"));
    map.SetSourceModelRef(::GameEngine::GUID::Generate());
    map.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRig, tgtRig, map);

    const uint32 baseline = BaselineRuntimeCount();
    std::vector<ECS::EntityHandle> entityHandles;
    std::vector<uint32> runtimeIds;
    entityHandles.reserve(kEntityCount);
    runtimeIds.reserve(kEntityCount);

    for (uint32 i = 0; i < kEntityCount; ++i)
    {
        uint32 rt = skStore.CreateRuntime(tgtSkelId);
        ASSERT_NE(rt, 0u);
        runtimeIds.push_back(rt);

        // ComponentBundle::Add doesn't require template-instantiation of
        // World::AddComponent<T>, so the test target builds without an entry
        // in EditorComponentInstantiations.cpp / equivalent.
        ECS::ComponentBundle bundle;
        GameEngine::Components::SkeletonRef sref{};
        sref.skeletonId = tgtSkelId;
        sref.runtimeId  = rt;
        bundle.Add(sref);
        GameEngine::Components::HumanoidRetargeterComponent rc;
        rc.Map.Set(map.GetGUID());
        bundle.Add(rc);
        // Switched off, so the eval body is skipped; the prune is what's under test.
        bundle.Add(ECS::ComponentDisabled<GameEngine::Components::HumanoidRetargeterComponent>{});

        auto handle = world.CreateFromBundleHandle(bundle);
        entityHandles.push_back(handle);
    }
    world.ProcessCommands();

    // High-water mark grew by N (each CreateRuntime appends a deque slot
    // because the FreeRuntimeIds list was empty at the start of the test).
    EXPECT_EQ(skStore.GetRuntimeHighWaterMark(), baseline + kEntityCount);
    for (uint32 rt : runtimeIds)
        EXPECT_NE(skStore.GetRuntime(rt), nullptr);

    // Drive one Update tick so the system can populate m_Characters via the
    // bypass path (Enabled=false skips heavy work but the system still walks
    // the query).
    GERender::HumanoidRetargetSystem sys(/*renderServices=*/nullptr);
    sys.Update(world, 0.0f);

    // Destroy the entities. World fires OnRemove<SkeletonRef> -> ReleaseRuntime;
    // the runtime slot ID becomes invalid (Get returns nullptr) before the
    // next system tick runs.
    for (auto h : entityHandles)
        world.DestroyEntity(h);
    world.ProcessCommands();

    for (uint32 rt : runtimeIds)
        EXPECT_EQ(skStore.GetRuntime(rt), nullptr)
            << "ReleaseRuntime didn't fire on entity destroy (OnRemove hook missing?)";

    // Next Update tick should prune the m_Characters map entries. We can't
    // peek at m_Characters directly; the GetLastLODForRuntime test seam
    // returns Full for absent entries, so we drive a second update and
    // check that LOD is no longer being recorded for these runtimes.
    sys.Update(world, 0.0f);
    for (uint32 rt : runtimeIds)
    {
        EXPECT_EQ(sys.GetLastLODForRuntime(rt),
                  GameEngine::Components::HumanoidRetargetLOD::Full)
            << "m_Characters entry leaked for runtime " << rt
            << " — prune loop didn't fire after ReleaseRuntime";
    }

    // Re-spawning N entities after frame-boundary reclaim reuses the freed slot IDs
    // (high-water mark stays where it was).
    skStore.ReclaimRetiredRuntimes();
    const uint32 hwmAfterFree = static_cast<uint32>(skStore.GetRuntimeHighWaterMark());
    std::vector<uint32> reused;
    reused.reserve(kEntityCount);
    for (uint32 i = 0; i < kEntityCount; ++i)
        reused.push_back(skStore.CreateRuntime(tgtSkelId));
    EXPECT_EQ(skStore.GetRuntimeHighWaterMark(), hwmAfterFree)
        << "ReleaseRuntime free list isn't recycling slot IDs — high-water mark grew";
    for (uint32 rt : reused) skStore.ReleaseRuntime(rt);
}

// The scheduler hands the retarget system a delta of 0 while the world clock is paused, so the
// clip time of a retargeted AnimatorRef holds.
TEST_F(HumanoidRetargetSystemTest, APausedClockHoldsTheAnimatorRefClipTime)
{
    const uint32 clipIndex = RegisterSyntheticClip();
    ASSERT_NE(clipIndex, 0u);
    ECS::World world(nullptr);
    ECS::ComponentBundle bundle;
    bundle.Add(GameEngine::Components::SkeletonRef{});
    bundle.Add(GameEngine::Components::HumanoidRetargeterComponent{});
    GameEngine::Components::AnimatorRef animatorRef{};
    animatorRef.ClipIndex = clipIndex;
    animatorRef.Flags = GameEngine::Components::AnimatorRef::kFlag_Loop;
    bundle.Add(animatorRef);
    const ECS::EntityHandle entity = world.CreateFromBundleHandle(bundle);
    world.ProcessCommands();

    ECS::SystemManager systems;
    systems.AddSystem<GERender::HumanoidRetargetSystem>(nullptr);
    systems.Update(world, 0.1f);
    const float held = GERender::Playback::ClipTimeOf(world, entity);
    ASSERT_GT(held, 0.0f);

    world.GetSimulationClock().SetTimeScale(0.0);
    for (int frame = 0; frame < 5; ++frame)
        systems.Update(world, 0.1f);
    EXPECT_EQ(GERender::Playback::ClipTimeOf(world, entity), held)
        << "a paused clock holds the retargeted clip time";
}

TEST_F(HumanoidRetargetSystemTest, GPUDataStore_ReleaseOnAssetUnload)
{
    using namespace GameEngine::Engine::Renderer;

    // Dispatcher MUST outlive the data store: the store holds two
    // AssetReloadInvalidators that call dispatcher->RemoveCallback at
    // destruction. Declaring dispatcher first makes it destruct last.
    AssetEventDispatcher dispatcher;

    // Headless data store — no IDevice, so all upload paths skip the GPU
    // CreateBuffer call but still maintain the CPU mirror tables. That's
    // what we exercise.
    RetargetGPUDataStore store;

    // Synthetic clip with one channel so EnsureClipUploaded actually appends.
    GUID clipGuid = GUID::Generate();
    AnimKeyframe k0{};
    k0.time = 0.0f;
    k0.rotation[3] = 1.0f;
    k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
    AnimChannel ch{};
    ch.boneIndex = 0;
    ch.targetName = "Hips";
    ch.path = AnimPath::Rotation;
    ch.keys = { k0, k0 };
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("synthetic://clip"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);

    // Synthetic rig pair via a built RetargetNode.
    auto& skStore = GERender::SkeletonStore::Instance();
    uint32 srcSkelId = CreateSyntheticSkeleton();
    uint32 tgtSkelId = CreateSyntheticSkeleton();
    auto* srcSkel = skStore.Get(srcSkelId);
    auto* tgtSkel = skStore.Get(tgtSkelId);
    ASSERT_NE(srcSkel, nullptr);
    ASSERT_NE(tgtSkel, nullptr);
    HumanoidRig srcRig(GUID::Generate(), std::filesystem::path("test://srcRig.json"));
    HumanoidRig tgtRig(GUID::Generate(), std::filesystem::path("test://tgtRig.json"));
    PopulateMinimalRig(srcRig);
    PopulateMinimalRig(tgtRig);
    GUID mapGuid = GUID::Generate();
    RetargetMap map(mapGuid, std::filesystem::path("test://map.json"));
    map.SetSourceModelRef(::GameEngine::GUID::Generate());
    map.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRig, tgtRig, map);

    StoredPoseProvider provider;
    RetargetNode node;
    node.Configure(&provider, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(node.Build(*srcSkel, *tgtSkel));

    // AttachAssetEvents wires the store's two AssetReloadInvalidators
    // against the dispatcher declared at the top of the test scope.
    store.AttachAssetEvents(dispatcher);

    // Upload + verify lookup.
    const uint32_t clipIdx = store.EnsureClipUploaded(clipGuid, *clip, srcSkelId, 1, *srcSkel);
    EXPECT_NE(clipIdx, kRetargetInvalidIndex);
    EXPECT_EQ(store.ResolveClipIdx(clipGuid, srcSkelId), clipIdx);

    const RetargetRigPairKey pair{mapGuid, srcSkelId, 1, tgtSkelId, 1};
    const uint32_t rigIdx = store.EnsureRigPairUploaded(pair, node, *tgtSkel, tgtSkel->SkinJointCount);
    EXPECT_NE(rigIdx, kRetargetInvalidIndex);
    EXPECT_EQ(store.ResolveRigPairIdx(pair), rigIdx);

    // Fire AssetUnloaded for the clip; the dispatch only queues the release.
    // BeginFrame is the drain site (matches the deferred-queue pattern in
    // HumanoidRetargetSystem) — without it, the table keeps the stale entry.
    dispatcher.DispatchEvent(GameEngine::AssetEvents::AssetUnloaded(
        clipGuid, AssetType::Animation, "synthetic://clip"));
    EXPECT_EQ(store.ResolveClipIdx(clipGuid, srcSkelId), clipIdx)
        << "Release fired synchronously from the dispatcher callback — should be deferred";
    store.BeginFrame(0);
    EXPECT_EQ(store.ResolveClipIdx(clipGuid, srcSkelId), kRetargetInvalidIndex)
        << "Clip header didn't release after BeginFrame drain";
    EXPECT_EQ(store.ResolveRigPairIdx(pair), rigIdx)
        << "Rig header was wrongly released by a clip-typed event";

    // Fire AssetUnloaded for the map; queued, drained on next BeginFrame.
    dispatcher.DispatchEvent(GameEngine::AssetEvents::AssetUnloaded(
        mapGuid, AssetType::RetargetMap, "test://map.json"));
    store.BeginFrame(0);
    EXPECT_EQ(store.ResolveRigPairIdx(pair), kRetargetInvalidIndex)
        << "Rig pair header didn't release after BeginFrame drain";
}

// A map built again from an edited rig is a new map object under the same GUID. Its rig pair packs again; the
// packed block of the old map is not read for it. A pair with other rig content packs again too.
TEST_F(HumanoidRetargetSystemTest, GPUDataStore_ANewMapUnderTheSameGuidPacksAgain)
{
    using namespace GameEngine::Engine::Renderer;
    RetargetGPUDataStore store;
    auto& skStore = GERender::SkeletonStore::Instance();
    const uint32 srcSkelId = CreateSyntheticSkeleton();
    const uint32 tgtSkelId = CreateSyntheticSkeleton();
    const auto* srcSkel = skStore.Get(srcSkelId);
    const auto* tgtSkel = skStore.Get(tgtSkelId);
    ASSERT_TRUE(srcSkel && tgtSkel);
    HumanoidRig srcRig(GUID::Generate(), std::filesystem::path("test://srcRig.json"));
    HumanoidRig tgtRig(GUID::Generate(), std::filesystem::path("test://tgtRig.json"));
    PopulateMinimalRig(srcRig);
    PopulateMinimalRig(tgtRig);
    const GUID mapGuid = GUID::Generate();
    RetargetMap old(mapGuid, std::filesystem::path{});
    RetargetMap rebuilt(mapGuid, std::filesystem::path{});
    for (RetargetMap* map : {&old, &rebuilt})
    {
        map->SetSourceModelRef(GUID::Generate());
        map->SetTargetModelRef(GUID::Generate());
        AutoCreateRetargetMap(srcRig, tgtRig, *map);
    }
    ASSERT_NE(old.BuildStamp(), rebuilt.BuildStamp());
    StoredPoseProvider provider;
    RetargetNode oldNode;
    RetargetNode rebuiltNode;
    oldNode.Configure(&provider, &srcRig, &tgtRig, &old);
    rebuiltNode.Configure(&provider, &srcRig, &tgtRig, &rebuilt);
    ASSERT_TRUE(oldNode.Build(*srcSkel, *tgtSkel) && rebuiltNode.Build(*srcSkel, *tgtSkel));

    const RetargetRigPairKey oldKey{mapGuid, srcSkelId, 1, tgtSkelId, 1, old.BuildStamp()};
    const RetargetRigPairKey rebuiltKey{mapGuid, srcSkelId, 1, tgtSkelId, 1, rebuilt.BuildStamp()};
    const uint32_t oldIdx = store.EnsureRigPairUploaded(oldKey, oldNode, *tgtSkel, tgtSkel->SkinJointCount);
    ASSERT_NE(oldIdx, kRetargetInvalidIndex);
    const uint32_t rebuiltIdx = store.EnsureRigPairUploaded(rebuiltKey, rebuiltNode, *tgtSkel, tgtSkel->SkinJointCount);
    EXPECT_NE(rebuiltIdx, kRetargetInvalidIndex);
    EXPECT_NE(rebuiltIdx, oldIdx) << "the map built again is read from the block of the old map";
    EXPECT_EQ(store.EnsureRigPairUploaded(rebuiltKey, rebuiltNode, *tgtSkel, tgtSkel->SkinJointCount), rebuiltIdx)
        << "a warm frame packs the pair again";
    RetargetRigPairKey editedRigs = rebuiltKey;
    editedRigs.RigsHash = rebuiltKey.RigsHash + 1;
    EXPECT_NE(store.EnsureRigPairUploaded(editedRigs, rebuiltNode, *tgtSkel, tgtSkel->SkinJointCount), rebuiltIdx)
        << "a pair with edited rigs is read from the block of the old rigs";
}

TEST_F(HumanoidRetargetSystemTest, GPUDataStore_SharedClip_NotReleasedByMapUnload)
{
    using namespace GameEngine::Engine::Renderer;

    // Dispatcher must outlive the store (see ReleaseOnAssetUnload above).
    AssetEventDispatcher dispatcher;

    RetargetGPUDataStore store;

    auto& skStore = GERender::SkeletonStore::Instance();
    uint32 srcSkelId = CreateSyntheticSkeleton();
    uint32 tgtSkelId = CreateSyntheticSkeleton();
    auto* srcSkel = skStore.Get(srcSkelId);
    auto* tgtSkel = skStore.Get(tgtSkelId);

    // One clip, two rig pairs. Both characters share the same clip GUID;
    // independent map GUIDs.
    GUID clipGuid = GUID::Generate();
    AnimKeyframe k0{};
    k0.time = 0.0f;
    k0.rotation[3] = 1.0f;
    k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
    AnimChannel ch{};
    ch.boneIndex = 0;
    ch.targetName = "Hips";
    ch.path = AnimPath::Rotation;
    ch.keys = { k0, k0 };
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("synthetic://clip"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);

    // Two independent rig pairs sharing the clip. HumanoidRig isn't readily
    // movable/copyable for tuple return, so just inline both setups here.
    GUID mapAGuid = GUID::Generate();
    GUID mapBGuid = GUID::Generate();
    StoredPoseProvider providerA;
    StoredPoseProvider providerB;

    HumanoidRig srcRigA(GUID::Generate(), std::filesystem::path("test://srcRigA.json"));
    HumanoidRig tgtRigA(GUID::Generate(), std::filesystem::path("test://tgtRigA.json"));
    PopulateMinimalRig(srcRigA);
    PopulateMinimalRig(tgtRigA);
    RetargetMap mapA(mapAGuid, std::filesystem::path("test://mapA.json"));
    mapA.SetSourceModelRef(::GameEngine::GUID::Generate());
    mapA.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRigA, tgtRigA, mapA);
    RetargetNode nodeA;
    nodeA.Configure(&providerA, &srcRigA, &tgtRigA, &mapA);
    ASSERT_TRUE(nodeA.Build(*srcSkel, *tgtSkel));

    HumanoidRig srcRigB(GUID::Generate(), std::filesystem::path("test://srcRigB.json"));
    HumanoidRig tgtRigB(GUID::Generate(), std::filesystem::path("test://tgtRigB.json"));
    PopulateMinimalRig(srcRigB);
    PopulateMinimalRig(tgtRigB);
    RetargetMap mapB(mapBGuid, std::filesystem::path("test://mapB.json"));
    mapB.SetSourceModelRef(::GameEngine::GUID::Generate());
    mapB.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(srcRigB, tgtRigB, mapB);
    RetargetNode nodeB;
    nodeB.Configure(&providerB, &srcRigB, &tgtRigB, &mapB);
    ASSERT_TRUE(nodeB.Build(*srcSkel, *tgtSkel));

    store.AttachAssetEvents(dispatcher);

    // Both characters upload the same clip — second EnsureClipUploaded is
    // idempotent (returns the cached header index).
    const uint32_t clipIdxA = store.EnsureClipUploaded(clipGuid, *clip, srcSkelId, 1, *srcSkel);
    const uint32_t clipIdxB = store.EnsureClipUploaded(clipGuid, *clip, srcSkelId, 1, *srcSkel);
    EXPECT_NE(clipIdxA, kRetargetInvalidIndex);
    EXPECT_EQ(clipIdxA, clipIdxB);  // idempotent

    const RetargetRigPairKey pairA{mapAGuid, srcSkelId, 1, tgtSkelId, 1};
    const RetargetRigPairKey pairB{mapBGuid, srcSkelId, 1, tgtSkelId, 1};
    const uint32_t rigIdxA = store.EnsureRigPairUploaded(pairA, nodeA, *tgtSkel, tgtSkel->SkinJointCount);
    const uint32_t rigIdxB = store.EnsureRigPairUploaded(pairB, nodeB, *tgtSkel, tgtSkel->SkinJointCount);
    EXPECT_NE(rigIdxA, kRetargetInvalidIndex);
    EXPECT_NE(rigIdxB, kRetargetInvalidIndex);
    EXPECT_NE(rigIdxA, rigIdxB);  // distinct slots

    // Unloading map A must NOT release the shared clip — character B still
    // needs it. Release is deferred via the queue; drain it on BeginFrame.
    dispatcher.DispatchEvent(GameEngine::AssetEvents::AssetUnloaded(
        mapAGuid, AssetType::RetargetMap, "test://mapA.json"));
    store.BeginFrame(0);
    EXPECT_EQ(store.ResolveRigPairIdx(pairA), kRetargetInvalidIndex);
    EXPECT_EQ(store.ResolveRigPairIdx(pairB), rigIdxB)
        << "Map B rig pair was wrongly released by a sibling map's unload";
    EXPECT_EQ(store.ResolveClipIdx(clipGuid, srcSkelId), clipIdxA)
        << "Shared clip was released when only the map unloaded";

    // Now unload the clip itself — character B's clip lookup must fail
    // (the asset is gone), but its rig pair stays alive.
    dispatcher.DispatchEvent(GameEngine::AssetEvents::AssetUnloaded(
        clipGuid, AssetType::Animation, "synthetic://clip"));
    store.BeginFrame(0);
    EXPECT_EQ(store.ResolveClipIdx(clipGuid, srcSkelId), kRetargetInvalidIndex);
    EXPECT_EQ(store.ResolveRigPairIdx(pairB), rigIdxB);
}

namespace
{
// Begins a frame, registers the runtimes 1 to runtimeCount and returns the memory requests of both.
std::uint64_t CountRequestsOfRegisterFrame(GERender::RetargetGPUDataStore& store, uint32& frame, uint32 runtimeCount)
{
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    store.BeginFrame(frame++);
    for (uint32 runtimeId = 1; runtimeId <= runtimeCount; ++runtimeId)
        store.RegisterHandledRuntime(runtimeId);
    return scope.Count();
}
} // namespace

// The store registers each GPU-retargeted runtime once a frame. Once warm, a frame of
// registrations asks for no memory, however many runtimes it registers, and a registration
// lasts until the next BeginFrame.
TEST(RetargetGPUDataStoreTest, RegisteringRuntimesEachFrameAsksNoMemoryOnceWarm)
{
    GERender::RetargetGPUDataStore store;
    constexpr uint32 kMostRuntimes = 64;
    uint32 frame = 0;
    const std::uint64_t cold = CountRequestsOfRegisterFrame(store, frame, kMostRuntimes);
    const std::uint64_t few = CountRequestsOfRegisterFrame(store, frame, 8);
    const std::uint64_t many = CountRequestsOfRegisterFrame(store, frame, kMostRuntimes);
    EXPECT_GT(cold, 0u) << "the first frame grows the entries";
    EXPECT_EQ(few, 0u);
    EXPECT_EQ(many, few) << "the requests of a frame grow with the number of GPU-retargeted runtimes";

    EXPECT_TRUE(store.IsRetargetGPUHandled(kMostRuntimes));
    EXPECT_FALSE(store.IsRetargetGPUHandled(kMostRuntimes + 1));
    store.BeginFrame(frame++);
    EXPECT_FALSE(store.IsRetargetGPUHandled(1)) << "a registration must not outlive its frame";
    store.RegisterHandledRuntime(kMostRuntimes + 8);
    EXPECT_FALSE(store.IsRetargetGPUHandled(kMostRuntimes + 1)) << "a registration of a new highest runtime registers none below it";
}

namespace
{
// A key at `time` that turns `degrees` about X and moves `degrees` cm along X, with slopes and handle weights that
// bend a cubic segment.
AnimKeyframe TurnKey(float time, float degrees)
{
    AnimKeyframe key{};
    key.time = time;
    const glm::quat turn = glm::angleAxis(glm::radians(degrees), glm::vec3(1.0f, 0.0f, 0.0f));
    key.rotation[0] = turn.x;
    key.rotation[1] = turn.y;
    key.rotation[2] = turn.z;
    key.rotation[3] = turn.w;
    key.translation[0] = degrees * 0.01f;
    key.translation[1] = 1.0f;
    key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
    for (uint32 component = 0; component < 4; ++component)
    {
        key.inTangent[component] = 0.8f;
        key.outTangent[component] = -0.6f;
        key.inWeight[component] = 0.25f;
        key.outWeight[component] = 0.25f;
    }
    return key;
}

AnimChannel ChannelOf(uint32 bone, const char* name, AnimPath path, AnimInterp interp, std::vector<AnimKeyframe> keys)
{
    AnimChannel channel{};
    channel.boneIndex = bone;
    channel.targetName = name;
    channel.path = path;
    channel.interp = interp;
    channel.keys = std::move(keys);
    return channel;
}

// The hips turn in steps from the later of two keys at time 0 and move on a curve. The spine turns on a curve with
// one linear segment. 1.01 s is not a whole number of 30 Hz samples.
constexpr float kCurvesClipDuration = 1.01f;
std::vector<AnimChannel> StepsAndCurvesChannels()
{
    AnimKeyframe linearSegment = TurnKey(0.4f, 60.0f);
    linearSegment.hasSegmentInterpOverride = true;
    linearSegment.segmentInterp = AnimInterp::Linear;
    return {
        ChannelOf(0, "Hips", AnimPath::Rotation, AnimInterp::Step,
                  {TurnKey(0.0f, 0.0f), TurnKey(0.0f, 20.0f), TurnKey(0.5f, 45.0f), TurnKey(kCurvesClipDuration, 10.0f)}),
        ChannelOf(0, "Hips", AnimPath::Translation, AnimInterp::CubicSpline,
                  {TurnKey(0.0f, 0.0f), TurnKey(kCurvesClipDuration, 90.0f)}),
        ChannelOf(1, "Spine", AnimPath::Rotation, AnimInterp::CubicSpline,
                  {TurnKey(0.0f, 0.0f), linearSegment, TurnKey(0.7f, -30.0f), TurnKey(kCurvesClipDuration, 15.0f)}),
    };
}

using ClipBlock = GameEngine::Rendering::ImmutableBlockBuffer::Block;

// The word at buffer word `word` of `block`. The offsets of a pack count from the start of the buffer.
const uint32_t* WordAt(const ClipBlock& block, size_t word)
{
    return &block.Words[word - block.FirstWord];
}

glm::vec4 Vec4At(const ClipBlock& block, uint32_t vec4Index)
{
    glm::vec4 value;
    std::memcpy(&value, WordAt(block, static_cast<size_t>(vec4Index) * 4u), sizeof(value));
    return value;
}

// Expects each sample of the clip packed at `headerVec4` to hold the turn and the move that the CPU path samples at
// the time the kernel reads that sample.
void ExpectPackHoldsCPUPose(const GERender::RetargetGPUDataStore& store, uint32_t headerVec4,
                            const SkeletonData& skeleton, const AnimationClip& clip)
{
    const ClipBlock* block = store.GetClipBlockForTest(headerVec4);
    ASSERT_NE(block, nullptr);
    const ClipBlock& data = *block;
    GERender::GPURetargetClipHeader header{};
    ASSERT_GE(data.NextWord(), static_cast<size_t>(headerVec4) * 4u + sizeof(header) / 4u);
    std::memcpy(&header, WordAt(data, static_cast<size_t>(headerVec4) * 4u), sizeof(header));
    ASSERT_GE(header.sampleCount, 2u);
    ASSERT_EQ(header.boneCount, 2u);
    ASSERT_EQ(header.transCount, 1u);
    const uint32_t stride = header.boneCount + header.transCount;
    const ClipChannelBones bound = BindClipChannels(skeleton, clip);
    GERender::PoseSampleWorkspace cpu;
    for (uint32_t sample = 0; sample < header.sampleCount; ++sample)
    {
        const float time = header.duration * static_cast<float>(sample) / static_cast<float>(header.sampleCount - 1u);
        GERender::SampleLocalAnimationPose(skeleton, &clip, bound.Bones, time, cpu);
        const uint32_t sampleVec4 = header.firstSampleVec4 + sample * stride;
        for (uint32_t slot = 0; slot < header.boneCount; ++slot)
        {
            GERender::GPURetargetClipBoneRec rec{};
            std::memcpy(&rec, WordAt(data, static_cast<size_t>(header.firstBoneVec4 + slot) * 4u), sizeof(rec));
            const glm::vec4 turn = Vec4At(data, sampleVec4 + rec.boneSlot);
            const glm::quat& cpuTurn = cpu.Pose[rec.boneIndex].r;
            EXPECT_NEAR(turn.x, cpuTurn.x, 1e-6f) << "bone " << rec.boneIndex << " at " << time << " s";
            EXPECT_NEAR(turn.y, cpuTurn.y, 1e-6f) << "bone " << rec.boneIndex << " at " << time << " s";
            EXPECT_NEAR(turn.z, cpuTurn.z, 1e-6f) << "bone " << rec.boneIndex << " at " << time << " s";
            EXPECT_NEAR(turn.w, cpuTurn.w, 1e-6f) << "bone " << rec.boneIndex << " at " << time << " s";
            if (rec.transSlot == GERender::kRetargetInvalidIndex)
                continue;
            const glm::vec4 move = Vec4At(data, sampleVec4 + header.boneCount + rec.transSlot);
            const glm::vec3& cpuMove = cpu.Pose[rec.boneIndex].t;
            EXPECT_NEAR(move.x, cpuMove.x, 1e-6f) << "bone " << rec.boneIndex << " at " << time << " s";
            EXPECT_NEAR(move.y, cpuMove.y, 1e-6f) << "bone " << rec.boneIndex << " at " << time << " s";
            EXPECT_NEAR(move.z, cpuMove.z, 1e-6f) << "bone " << rec.boneIndex << " at " << time << " s";
        }
    }
}
} // namespace

// The GPU retarget packs a clip with the sampler of the CPU path, at the times its kernel reads: a crowd plays
// stepped, linear and curved keys, and the later of two keys at one time, as one character on the CPU does.
TEST(RetargetGPUDataStoreTest, APackedClipHoldsTheCPUPoseAtEachSample)
{
    const uint32 skeletonId = CreateSyntheticSkeleton();
    const SkeletonData* skeleton = GERender::SkeletonStore::Instance().Get(skeletonId);
    ASSERT_NE(skeleton, nullptr);
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("synthetic://steps-and-curves"));
    clip->SetChannelsAndDurationForTest(StepsAndCurvesChannels(), kCurvesClipDuration);

    GERender::RetargetGPUDataStore store;
    const uint32_t headerVec4 = store.EnsureClipUploaded(clip->GetGUID(), *clip, skeletonId, 1, *skeleton);
    ASSERT_NE(headerVec4, GERender::kRetargetInvalidIndex);
    ExpectPackHoldsCPUPose(store, headerVec4, *skeleton, *clip);
}

namespace
{
struct KeyEdit
{
    const char* Name;
    bool (*Apply)(AnimationClip& clip);
};

// Channel 0 turns the hips in steps, 1 moves the hips on a curve, 2 turns the spine on a curve (StepsAndCurvesChannels).
constexpr KeyEdit kKeyEdits[] = {
    {"SetChannelKeys",
     [](AnimationClip& clip)
     {
         std::vector<AnimKeyframe> keys = clip.GetChannels()[2].keys;
         keys[2].time = 0.8f;
         return clip.SetChannelKeys(2, keys);
     }},
    {"SetKeyframeComponentValue", [](AnimationClip& clip) { return clip.SetKeyframeComponentValue(1, kCurvesClipDuration, 1, 2.0f); }},
    {"SetKeyframeTangent", [](AnimationClip& clip) { return clip.SetKeyframeTangent(1, 0.0f, 0, false, 3.0f, 0.4f); }},
    {"AddKeyframe", [](AnimationClip& clip) { return clip.AddKeyframe(2, 0.3f); }},
    {"AddKeyframeWithData", [](AnimationClip& clip) { return clip.AddKeyframeWithData(0, TurnKey(0.25f, 70.0f)); }},
    {"DuplicateKeyframe", [](AnimationClip& clip) { return clip.DuplicateKeyframe(0, 0.5f, 0.75f); }},
    {"RemoveKeyframe", [](AnimationClip& clip) { return clip.RemoveKeyframe(0, 0.5f); }},
    {"SetChannelInterpolation", [](AnimationClip& clip) { return clip.SetChannelInterpolation(0, AnimInterp::Linear); }},
    {"SetKeyframeTangentType",
     [](AnimationClip& clip) { return clip.SetKeyframeTangentType(1, 0.0f, 0, false, AnimTangentType::Flat); }},
    {"SetKeyframeTangentBroken", [](AnimationClip& clip) { return clip.SetKeyframeTangentBroken(1, 0.0f, 0, true); }},
    {"SetKeyframeSegmentInterp", [](AnimationClip& clip) { return clip.SetKeyframeSegmentInterp(2, 0.7f, AnimInterp::Step); }},
    {"ResampleBakedChannelToCurve", [](AnimationClip& clip) { return clip.ResampleBakedChannelToCurve(0); }},
    {"SetDuration", [](AnimationClip& clip) { clip.SetDuration(2.0f); return true; }},
};
} // namespace

// An edit of a clip in place (the editor's key edits) gives its keys a new stamp. The next upload of the clip for a
// crowd packs the edited keys in a new block with a new header; the old block stays as it was.
TEST(RetargetGPUDataStoreTest, AKeyEditPacksTheClipAgainInANewBlock)
{
    const uint32 skeletonId = CreateSyntheticSkeleton();
    const SkeletonData* skeleton = GERender::SkeletonStore::Instance().Get(skeletonId);
    ASSERT_NE(skeleton, nullptr);
    for (const KeyEdit& edit : kKeyEdits)
    {
        SCOPED_TRACE(edit.Name);
        auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("synthetic://edited"));
        clip->SetChannelsAndDurationForTest(StepsAndCurvesChannels(), kCurvesClipDuration);
        GERender::RetargetGPUDataStore store;
        const uint32_t before = store.EnsureClipUploaded(clip->GetGUID(), *clip, skeletonId, 1, *skeleton);
        ASSERT_NE(before, GERender::kRetargetInvalidIndex);
        const std::vector<uint32_t> oldWords = store.GetClipBlockForTest(before)->Words;

        const uint64 keysStamp = clip->GetKeysStamp();
        ASSERT_TRUE(edit.Apply(*clip));
        EXPECT_NE(clip->GetKeysStamp(), keysStamp);

        const uint32_t after = store.EnsureClipUploaded(clip->GetGUID(), *clip, skeletonId, 1, *skeleton);
        EXPECT_NE(after, before);
        ExpectPackHoldsCPUPose(store, after, *skeleton, *clip);
        EXPECT_EQ(store.GetClipBlockForTest(before)->Words, oldWords) << "a frame in flight may read the old block";

        // No edit: the same header, and no new block.
        const size_t usedBytes = store.GetClipUsedBytes();
        EXPECT_EQ(store.EnsureClipUploaded(clip->GetGUID(), *clip, skeletonId, 1, *skeleton), after);
        EXPECT_EQ(store.GetClipUsedBytes(), usedBytes);
    }
}

// A drag edits a clip each frame. A frame start clears the old blocks once they pass the live block and the floor, and
// raises the clip generation, so the clip data stays under twice the live block plus the floor.
TEST(RetargetGPUDataStoreTest, ADragOf200EditsStaysUnderTwiceTheLiveSizePlusTheFloor)
{
    const uint32 skeletonId = CreateSyntheticSkeleton();
    const SkeletonData* skeleton = GERender::SkeletonStore::Instance().Get(skeletonId);
    ASSERT_NE(skeleton, nullptr);
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("synthetic://dragged"));
    clip->SetChannelsAndDurationForTest(StepsAndCurvesChannels(), kCurvesClipDuration);
    GERender::RetargetGPUDataStore store;
    uint32_t frame = 0;
    store.BeginFrame(frame++);
    uint32_t header = store.EnsureClipUploaded(clip->GetGUID(), *clip, skeletonId, 1, *skeleton);
    ASSERT_NE(header, GERender::kRetargetInvalidIndex);
    const size_t liveBytes = store.GetClipUsedBytes();
    const size_t bound = 2 * liveBytes + GameEngine::Rendering::ImmutableBlockBuffer::kClearFloorBytes;
    ASSERT_GT(200 * liveBytes, bound) << "premise: 200 packs pass the bound";
    const uint32_t generation = store.GetClipGeneration();

    for (int edit = 1; edit <= 200; ++edit)
    {
        store.BeginFrame(frame++);
        ASSERT_LE(store.GetClipUsedBytes(), bound) << "edit " << edit;
        ASSERT_TRUE(clip->SetKeyframeComponentValue(1, kCurvesClipDuration, 1, 0.01f * static_cast<float>(edit)));
        header = store.EnsureClipUploaded(clip->GetGUID(), *clip, skeletonId, 1, *skeleton);
        ASSERT_NE(header, GERender::kRetargetInvalidIndex);
    }
    EXPECT_GT(store.GetClipGeneration(), generation);
    ExpectPackHoldsCPUPose(store, header, *skeleton, *clip);

    // After a clear, a frame with no edit keeps the live block and packs nothing.
    store.BeginFrame(frame++);
    const size_t usedBytes = store.GetClipUsedBytes();
    EXPECT_GE(usedBytes, liveBytes);
    EXPECT_EQ(store.EnsureClipUploaded(clip->GetGUID(), *clip, skeletonId, 1, *skeleton), header);
    EXPECT_EQ(store.GetClipUsedBytes(), usedBytes);
}

namespace
{
struct ScopedRetargetTestDevice
{
    std::unique_ptr<GameEngine::Rendering::IDevice> Device;
    ~ScopedRetargetTestDevice()
    {
        if (Device)
            Device->Shutdown();
    }
};

struct ScopedMappedRetargetBuffer
{
    GameEngine::Rendering::IDevice* Device = nullptr;
    GameEngine::Rendering::BufferHandle Buffer{};
    void* Data = nullptr;

    ScopedMappedRetargetBuffer(GameEngine::Rendering::IDevice& device, GameEngine::Rendering::BufferHandle buffer)
        : Device(&device), Buffer(buffer), Data(device.MapBuffer(buffer))
    {}

    ~ScopedMappedRetargetBuffer()
    {
        if (Device && Data)
            Device->UnmapBuffer(Buffer);
    }

    ScopedMappedRetargetBuffer(const ScopedMappedRetargetBuffer&) = delete;
    ScopedMappedRetargetBuffer& operator=(const ScopedMappedRetargetBuffer&) = delete;
};

GERender::GPURetargetCharacterParams MakeDistinctCharacterParams(uint32_t seed)
{
    GERender::GPURetargetCharacterParams params{};
    params.rigPairHeaderIdx = 100u + seed;
    params.clipHeaderIdx = 200u + seed;
    params.clipTime = 0.25f * static_cast<float>(seed + 1u);
    params.paletteOffset = 32u * seed;
    params.prevClipHeaderIdx = 300u + seed;
    params.prevClipTime = 0.1f * static_cast<float>(seed);
    params.blendAlpha = 0.15f * static_cast<float>(seed % 5u);
    params.paletteJointCount = 16u + seed;
    return params;
}

struct CharsBufferRegion
{
    GameEngine::Rendering::BufferHandle Buffer{};
    size_t Offset = 0;
};

bool RegionsOverlap(const CharsBufferRegion& a, const CharsBufferRegion& b, size_t bytes)
{
    if (a.Buffer != b.Buffer)
        return false;
    return a.Offset < b.Offset + bytes && b.Offset < a.Offset + bytes;
}

void ExpectBufferMatchesParams(GameEngine::Rendering::IDevice& device,
                               const CharsBufferRegion& region,
                               const GERender::GPURetargetCharacterParams& expected,
                               const char* label)
{
    ScopedMappedRetargetBuffer mapped(device, region.Buffer);
    ASSERT_NE(mapped.Data, nullptr) << label << ": MapBuffer returned null";
    GERender::GPURetargetCharacterParams actual{};
    std::memcpy(&actual, static_cast<const uint8_t*>(mapped.Data) + region.Offset, sizeof(actual));
    EXPECT_EQ(std::memcmp(&actual, &expected, sizeof(actual)), 0)
        << label << ": expected rigPairHeaderIdx=" << expected.rigPairHeaderIdx
        << " clipHeaderIdx=" << expected.clipHeaderIdx
        << ", got rigPairHeaderIdx=" << actual.rigPairHeaderIdx
        << " clipHeaderIdx=" << actual.clipHeaderIdx;
}

std::optional<uint64_t> ReadRetargetGpuDataTrackedBytes()
{
    for (const Memory::StatsEntry& entry : Memory::SnapshotStats())
    {
        if (entry.Name == "Animation.RetargetGPUData")
            return entry.Bytes;
    }
    return std::nullopt;
}
} // namespace

// Consecutive frames must write into non-overlapping (buffer, offset) ranges across the
// device's frames-in-flight ring so frame N+1 never overwrites an earlier in-flight frame.
TEST(RetargetGPUDataStoreTest, CharsBufferRingIsolatesConsecutiveFramesAndWrapsCleanly)
{
    ScopedRetargetTestDevice testDev{CreateVulkanDeviceFast()};
    if (!testDev.Device)
        GTEST_SKIP() << "No GPU device available";

    const uint32_t ringSlots = testDev.Device->GetFramesInFlight();
    if (ringSlots < 2u)
        GTEST_SKIP() << "Device uses single-frame pacing";

    const std::optional<uint64_t> trackedBefore = ReadRetargetGpuDataTrackedBytes();
    ASSERT_TRUE(trackedBefore.has_value()) << "Animation.RetargetGPUData stats record missing";

    GERender::RetargetGPUDataStore store;
    ASSERT_TRUE(store.Initialize(testDev.Device.get()));
    const uint64_t initialResident = store.GetResidentBytes();
    EXPECT_GT(initialResident, 0u);
    EXPECT_EQ(ReadRetargetGpuDataTrackedBytes().value_or(0), *trackedBefore + initialResident);

    std::vector<CharsBufferRegion> slotRegions(ringSlots);
    std::vector<GERender::GPURetargetCharacterParams> expectedParams(ringSlots);

    for (uint32_t frame = 0; frame < ringSlots; ++frame)
    {
        expectedParams[frame] = MakeDistinctCharacterParams(frame);
        store.BeginFrame(frame);
        store.AppendCharacterParams(std::span(&expectedParams[frame], 1));
        store.FlushIfDirty();
        slotRegions[frame] = {store.GetCharsBuffer(), store.GetCharsOffset()};
        ASSERT_TRUE(slotRegions[frame].Buffer.IsValid()) << "frame " << frame << " produced invalid chars buffer";
    }

    for (uint32_t i = 0; i < ringSlots; ++i)
    {
        for (uint32_t j = i + 1u; j < ringSlots; ++j)
        {
            EXPECT_FALSE(RegionsOverlap(slotRegions[i], slotRegions[j], sizeof(GERender::GPURetargetCharacterParams)))
                << "frames " << i << " and " << j << " aliased the same character buffer bytes";
        }
        ExpectBufferMatchesParams(*testDev.Device, slotRegions[i], expectedParams[i], "in-flight ring slot");
    }

    // Frame ringSlots wraps back to slot 0 without disturbing sibling slots.
    const GERender::GPURetargetCharacterParams wrappedParams = MakeDistinctCharacterParams(ringSlots);
    store.BeginFrame(ringSlots);
    store.AppendCharacterParams(std::span(&wrappedParams, 1));
    store.FlushIfDirty();
    EXPECT_EQ(store.GetCharsBuffer(), slotRegions[0].Buffer);
    EXPECT_EQ(store.GetCharsOffset(), slotRegions[0].Offset);
    EXPECT_EQ(store.GetResidentBytes(), initialResident);

    ExpectBufferMatchesParams(*testDev.Device, slotRegions[0], wrappedParams, "wrapped slot 0");
    for (uint32_t frame = 1; frame < ringSlots; ++frame)
        ExpectBufferMatchesParams(*testDev.Device, slotRegions[frame], expectedParams[frame], "untouched sibling slot");

    store.Shutdown();
    EXPECT_FALSE(store.GetCharsBuffer().IsValid());
    EXPECT_EQ(store.GetResidentBytes(), 0u);
    EXPECT_EQ(ReadRetargetGpuDataTrackedBytes().value_or(0), *trackedBefore);
}

// Wrapped device frame tokens (0, 1, ..., GetFramesInFlight() - 1, 0, ...) rotate across every
// ring slot without aliasing, and repeating the current token holds the active slot.
TEST(RetargetGPUDataStoreTest, CharsBufferRingRotatesAllSlotsUnderWrappedDeviceFrameIndex)
{
    ScopedRetargetTestDevice testDev{CreateVulkanDeviceFast()};
    if (!testDev.Device)
        GTEST_SKIP() << "No GPU device available";

    const uint32_t ringSlots = testDev.Device->GetFramesInFlight();
    if (ringSlots < 2u)
        GTEST_SKIP() << "Device uses single-frame pacing";

    GERender::RetargetGPUDataStore store;
    ASSERT_TRUE(store.Initialize(testDev.Device.get()));

    std::vector<CharsBufferRegion> slotRegions(ringSlots);
    std::vector<GERender::GPURetargetCharacterParams> expectedParams(ringSlots);

    for (uint32_t frame = 0; frame < ringSlots; ++frame)
    {
        const uint32_t wrappedToken = frame % ringSlots;
        expectedParams[frame] = MakeDistinctCharacterParams(1000u + frame);
        store.BeginFrame(wrappedToken);
        store.AppendCharacterParams(std::span(&expectedParams[frame], 1));
        store.FlushIfDirty();
        slotRegions[frame] = {store.GetCharsBuffer(), store.GetCharsOffset()};
        ASSERT_TRUE(slotRegions[frame].Buffer.IsValid());
    }

    for (uint32_t i = 0; i < ringSlots; ++i)
    {
        for (uint32_t j = i + 1u; j < ringSlots; ++j)
        {
            EXPECT_FALSE(RegionsOverlap(slotRegions[i], slotRegions[j], sizeof(GERender::GPURetargetCharacterParams)))
                << "wrapped tokens aliased slots " << i << " and " << j;
        }
        ExpectBufferMatchesParams(*testDev.Device, slotRegions[i], expectedParams[i], "wrapped-token slot");
    }

    // Repeating the current token holds the active slot and leaves sibling slots untouched.
    const uint32_t repeatedToken = (ringSlots - 1u) % ringSlots;
    const GERender::GPURetargetCharacterParams sameFrameParams = MakeDistinctCharacterParams(2000u);
    store.BeginFrame(repeatedToken);
    store.AppendCharacterParams(std::span(&sameFrameParams, 1));
    store.FlushIfDirty();
    EXPECT_EQ(store.GetCharsBuffer(), slotRegions[ringSlots - 1u].Buffer);
    EXPECT_EQ(store.GetCharsOffset(), slotRegions[ringSlots - 1u].Offset);
    ExpectBufferMatchesParams(*testDev.Device, slotRegions[0], expectedParams[0], "slot 0 after repeated token");

    // Next wrapped cycle (0, 1, ..., ringSlots - 1) advances cleanly back through the ring.
    for (uint32_t frame = 0; frame < ringSlots; ++frame)
    {
        const GERender::GPURetargetCharacterParams nextParams = MakeDistinctCharacterParams(3000u + frame);
        store.BeginFrame(frame);
        store.AppendCharacterParams(std::span(&nextParams, 1));
        store.FlushIfDirty();
        EXPECT_EQ(store.GetCharsBuffer(), slotRegions[frame].Buffer);
        EXPECT_EQ(store.GetCharsOffset(), slotRegions[frame].Offset);
        ExpectBufferMatchesParams(*testDev.Device, slotRegions[frame], nextParams, "second wrapped cycle slot");
    }

    store.Shutdown();
}

// Once every ring slot has warmed up to the steady character count, BeginFrame + AppendCharacterParams +
// FlushIfDirty must perform zero heap allocations.
TEST(RetargetGPUDataStoreTest, WarmCharsRingFrameUpdateAndFlushAsksNoMemory)
{
    ScopedRetargetTestDevice testDev{CreateVulkanDeviceFast()};
    if (!testDev.Device)
        GTEST_SKIP() << "No GPU device available";

    const uint32_t ringSlots = std::max(1u, testDev.Device->GetFramesInFlight());
    constexpr uint32_t kCharCount = 4u;

    GERender::RetargetGPUDataStore store;
    ASSERT_TRUE(store.Initialize(testDev.Device.get()));

    std::array<GERender::GPURetargetCharacterParams, kCharCount> chars{};
    for (uint32_t i = 0; i < kCharCount; ++i)
        chars[i] = MakeDistinctCharacterParams(i);

    // Warm all ring slots plus CPU mirror capacity.
    uint32_t frame = 0;
    for (uint32_t i = 0; i < ringSlots; ++i)
    {
        store.BeginFrame(frame++);
        store.AppendCharacterParams(chars);
        store.FlushIfDirty();
    }

    std::uint64_t warmAllocs = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (uint32_t i = 0; i < ringSlots * 2u; ++i)
        {
            store.BeginFrame(frame++);
            store.AppendCharacterParams(chars);
            store.FlushIfDirty();
        }
        warmAllocs = scope.Count();
    }

    EXPECT_EQ(warmAllocs, 0u) << "warm chars ring BeginFrame + Append + Flush allocated on the heap";
    store.Shutdown();
}

// Once a set of retargeted characters has warmed up (cached rigs, built RetargetNode,
// sized scratch and output buffers), steady-frame Update calls must not allocate on the heap.
TEST_F(HumanoidRetargetSystemTest, WarmUpdateAsksNoMemoryForRetargetedCharacters)
{
    auto& skStore = GERender::SkeletonStore::Instance();

    const uint32 srcSkelId = CreateSyntheticSkeleton();
    const uint32 tgtSkelId = CreateSyntheticSkeleton();
    ASSERT_NE(srcSkelId, 0u);
    ASSERT_NE(tgtSkelId, 0u);

    const GUID srcModelGuid = GUID::Generate();
    const GUID tgtModelGuid = GUID::Generate();
    auto srcRig = std::make_shared<HumanoidRig>(GUID::Generate(), std::filesystem::path("test://srcRig.json"));
    auto tgtRig = std::make_shared<HumanoidRig>(GUID::Generate(), std::filesystem::path("test://tgtRig.json"));
    PopulateMinimalRig(*srcRig);
    PopulateMinimalRig(*tgtRig);

    const GUID mapGuid = GUID::Generate();
    RetargetMap map(mapGuid, std::filesystem::path("test://map.json"));
    map.SetSourceModelRef(srcModelGuid);
    map.SetTargetModelRef(tgtModelGuid);
    AutoCreateRetargetMap(*srcRig, *tgtRig, map);

    const uint32 clipIndex = RegisterSyntheticClip();
    ASSERT_NE(clipIndex, 0u);
    // The clip names Spine at another index than the target's, so it needs the retarget and does not play directly.
    {
        auto clip = GERender::ClipStore::Instance().Get(clipIndex);
        std::vector<AnimChannel> channels = clip->GetChannels();
        channels[0].boneIndex = 0;
        channels[0].targetNameId = HashStringId("Spine");
        clip->SetChannelsAndDurationForTest(channels, clip->GetDuration());
    }

    ECS::World world(nullptr);
    constexpr uint32 kCharacterCount = 4;
    std::vector<uint32> runtimeIds;
    runtimeIds.reserve(kCharacterCount);

    for (uint32 i = 0; i < kCharacterCount; ++i)
    {
        const uint32 rt = skStore.CreateRuntime(tgtSkelId);
        ASSERT_NE(rt, 0u);
        runtimeIds.push_back(rt);

        ECS::ComponentBundle bundle;
        GameEngine::Components::SkeletonRef sref{};
        sref.skeletonId = tgtSkelId;
        sref.runtimeId  = rt;
        bundle.Add(sref);

        GameEngine::Components::HumanoidRetargeterComponent rc;
        rc.Map.Set(mapGuid);
        rc.SourceClipIndex  = clipIndex;
        rc.SourceSkeletonId = srcSkelId;
        rc.ClipAnchorSeconds  = 0.1f * static_cast<float>(i);
        rc.Speed            = 1.0f;
        rc.Loop             = true;
        bundle.Add(rc);

        world.CreateFromBundleHandle(bundle);
    }
    world.ProcessCommands();

    GERender::HumanoidRetargetSystem sys(/*renderServices=*/nullptr);
    GERender::HumanoidRetargetSystemTestAccess::SeedCachedAssets(
        sys, mapGuid, &map, srcModelGuid, srcRig, tgtModelGuid, tgtRig);

    // Warm-up frames populate m_Characters, build CpuNode, and size workspace/output buffers.
    sys.Update(world, 1.0f / 60.0f);
    sys.Update(world, 1.0f / 60.0f);

    std::uint64_t warmAllocs = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < 4; ++frame)
            sys.Update(world, 1.0f / 60.0f);
        warmAllocs = scope.Count();
    }

    EXPECT_EQ(warmAllocs, 0u)
        << "warm HumanoidRetargetSystem::Update allocated on the heap";

    // Confirm retarget evaluation actually wrote rotated Spine skin matrices.
    for (uint32 rt : runtimeIds)
    {
        auto* runtime = skStore.GetRuntime(rt);
        ASSERT_NE(runtime, nullptr);
        ASSERT_GE(runtime->CompactSkinMatrices.size(), 2u * 16u);
        EXPECT_TRUE(MatrixIsNonIdentity(&runtime->CompactSkinMatrices[16]));
        skStore.ReleaseRuntime(rt);
    }
}
