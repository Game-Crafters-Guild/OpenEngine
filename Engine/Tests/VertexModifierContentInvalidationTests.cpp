// VertexModifierContentInvalidationTests — a submitted renderable whose
// material moves its own vertices must advance the world's per-frame content
// versions, whichever producer submitted it.
//
// A vertex modifier displaces the surface from the shared animation clock, so
// the rasterized depth differs from last frame's while every instance record
// stays byte-identical. Both depth-derived cache families key on the scalar
// versions below: the shadow caches (CascadeShadowCache, the point/spot atlas
// planner, the RT mask) and the idle-recompute-elision families (HZB/P2
// occlusion, DepthMinMax, ClusteredLightCull, SDSM).
//
// The per-view batch-key derivation is where every producer's records meet —
// the ECS extraction lane and the packages that build their own GPUScene
// instances alike — so these pin the term there rather than per producer:
// submit, derive with BuildWorldBatchKeys, then read the versions.

#include "Engine/Rendering/CascadeMotionScheduler.h"
#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/WorldDrawBuilder.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "ShadowMapRenderFeatureTestAccess.h"
#include "SharedHeadlessDevice.h"

#include <gtest/gtest.h>

#include <span>

using GameEngine::Engine::Renderer::CascadeCacheDirtyCause;
using GameEngine::Engine::Renderer::CascadeRenderInputs;
using GameEngine::Engine::Renderer::CascadeShadowCache;
using GameEngine::Engine::Renderer::CascadeUpdateClass;
using GameEngine::Engine::Renderer::ClassifyCascadeDirtyCause;
using GameEngine::Engine::Renderer::Material;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::WorldDrawBuilder;
using GameEngine::Engine::Renderer::WorldSubmissionRecord;
using GameEngine::Engine::Renderer::kSubmissionFlagCastShadows;
namespace Rendering = GameEngine::Rendering;

namespace
{

constexpr GameEngine::uint64 kWorld = 7;
constexpr GameEngine::uint64 kOtherWorld = 9;

Material MakeMaterial(Rendering::MaterialKeyword keywords)
{
    Material mat = Material::TestFactory::Create(GameEngine::GUID::Generate(), "Mat", 32u);
    Rendering::ShaderVariantKey key{};
    key.materialKeywords = keywords;
    Material::TestFactory::SetVariantKey(mat, key);
    return mat;
}

// A view the submission can be attributed to: the record names a view, and the
// world it belongs to is the registry's answer.
Rendering::ViewId MakeView(RenderServices& rs, GameEngine::uint64 worldId)
{
    const Rendering::ViewId viewId =
        rs.Views().AllocateView("Test.View", Rendering::CameraId{1u});
    rs.Views().SetViewWorldId(viewId, worldId);
    return viewId;
}

WorldSubmissionRecord MakeRecord(Rendering::ViewId viewId, const Material& mat, bool castsShadows)
{
    WorldSubmissionRecord rec{};
    rec.viewId = viewId;
    rec.material = &mat;
    rec.flags = castsShadows ? kSubmissionFlagCastShadows : 0u;
    return rec;
}

TEST(VertexModifierContentInvalidation, DeformingCasterAdvancesBothVersions)
{
    // Both keyword forms displace the surface in the vertex stage.
    for (const Rendering::MaterialKeyword keyword :
         {Rendering::MaterialKeyword::HasVertexMod, Rendering::MaterialKeyword::HasVertexOutputMod})
    {
        RenderServices rs;
        const Rendering::ViewId view = MakeView(rs, kWorld);
        const Material deformer = MakeMaterial(keyword);
        const WorldSubmissionRecord rec = MakeRecord(view, deformer, /*castsShadows=*/true);

        const uint64_t casterBefore = rs.ReadShadowCasterContentVersion(kWorld);
        const uint64_t renderBefore = rs.RenderContentVersion(kWorld);

        // A foliage scene reaches the frame as many submitted batches, and the
        // atlas planner's one-step attribution reads the size of the advance —
        // so the frame must produce exactly one.
        for (int i = 0; i < 5; ++i)
            rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&rec, 1u));
        rs.BuildWorldBatchKeys();

        EXPECT_EQ(rs.ReadShadowCasterContentVersion(kWorld), casterBefore + 1u)
            << "a deforming caster must invalidate the shadow caches, once for the frame";
        EXPECT_EQ(rs.RenderContentVersion(kWorld), renderBefore + 1u)
            << "a deforming renderable must invalidate the depth-derived elision families";

        // A late view (thumbnail, preview) derives its keys on its own; the
        // world has already advanced this frame and must not advance again.
        rs.BuildWorldBatchKeysForView(view);
        EXPECT_EQ(rs.ReadShadowCasterContentVersion(kWorld), casterBefore + 1u)
            << "one advance per world per frame, not one per derivation";
    }
}

TEST(VertexModifierContentInvalidation, LateViewAfterAReadStartsANewAdvance)
{
    using GameEngine::Engine::Renderer::ShadowCasterChangeScope;
    using GameEngine::Engine::Renderer::ShadowCasterChangeSphere;
    RenderServices rs;
    const Rendering::ViewId view = MakeView(rs, kWorld);
    const Material deformer = MakeMaterial(Rendering::MaterialKeyword::HasVertexMod);
    const WorldSubmissionRecord rec = MakeRecord(view, deformer, /*castsShadows=*/true);

    // A mover this frame, and a shadow cache that reads the frame's changes.
    const ShadowCasterChangeSphere mover{{1.0f, 0.0f, 0.0f}, 0.5f};
    rs.NotifyShadowCasterContentChanged(kWorld, std::span(&mover, 1u), ShadowCasterChangeScope::Bounded);
    const uint64_t seenVersion = rs.ReadShadowCasterChanges(kWorld).Version;

    // A thumbnail or preview view derives its keys after that read.
    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&rec, 1u));
    rs.BuildWorldBatchKeysForView(view);

    const auto late = rs.ReadShadowCasterChanges(kWorld);
    EXPECT_EQ(late.Version, seenVersion + 1u)
        << "a change after a reader read the version must not join the advance it saw";
    EXPECT_TRUE(late.VertexDeformation);
}

TEST(VertexModifierContentInvalidation, NonCastingDeformerLeavesTheShadowCachesAlone)
{
    RenderServices rs;
    const Rendering::ViewId view = MakeView(rs, kWorld);
    const Material grass = MakeMaterial(Rendering::MaterialKeyword::HasVertexMod);
    const WorldSubmissionRecord rec = MakeRecord(view, grass, /*castsShadows=*/false);

    const uint64_t casterBefore = rs.ReadShadowCasterContentVersion(kWorld);
    const uint64_t renderBefore = rs.RenderContentVersion(kWorld);

    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&rec, 1u));
    rs.BuildWorldBatchKeys();

    // Positive control first: a submission that bumps nothing at all would
    // satisfy the shadow assertion below and prove nothing.
    EXPECT_GT(rs.RenderContentVersion(kWorld), renderBefore)
        << "wind grass still re-rasterizes its depth every frame";
    EXPECT_EQ(rs.ReadShadowCasterContentVersion(kWorld), casterBefore)
        << "a non-casting deformer must not force cached shadow maps to re-render";
}

TEST(VertexModifierContentInvalidation, RigidSubmissionAdvancesNeither)
{
    RenderServices rs;
    const Rendering::ViewId view = MakeView(rs, kWorld);
    const Material rigid = MakeMaterial(Rendering::MaterialKeyword::None);
    const Material wind = MakeMaterial(Rendering::MaterialKeyword::HasVertexMod);

    const uint64_t casterBefore = rs.ReadShadowCasterContentVersion(kWorld);
    const uint64_t renderBefore = rs.RenderContentVersion(kWorld);

    const WorldSubmissionRecord rigidRec = MakeRecord(view, rigid, /*castsShadows=*/true);
    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&rigidRec, 1u));
    rs.BuildWorldBatchKeys();

    EXPECT_EQ(rs.ReadShadowCasterContentVersion(kWorld), casterBefore)
        << "a static caster must not defeat the shadow caches";
    EXPECT_EQ(rs.RenderContentVersion(kWorld), renderBefore)
        << "a static renderable must not defeat the elision gates";

    // Positive control: the same seam does fire for a deforming material, so
    // the equalities above are the signal being silent rather than absent.
    const WorldSubmissionRecord windRec = MakeRecord(view, wind, /*castsShadows=*/true);
    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&windRec, 1u));
    rs.BuildWorldBatchKeys();
    EXPECT_GT(rs.ReadShadowCasterContentVersion(kWorld), casterBefore);
}

// One cascade evaluation the way the declare site runs it: track this frame's
// caster change set, evaluate, commit when it renders.
CascadeShadowCache::Decision EvaluateCascade(RenderServices& rs, CascadeShadowCache& cache,
                                             Rendering::ViewId view, CascadeRenderInputs& in,
                                             uint64_t frame)
{
    const CascadeShadowCache::CasterEpochs epochs =
        cache.TrackCasterChanges(view, 0u, in, rs.ReadShadowCasterChanges(kWorld), {});
    in.CasterEpoch = epochs.Content;
    in.DeformationEpoch = epochs.Deformation;
    const CascadeShadowCache::Decision decision =
        cache.Evaluate(view, 0u, frame, in, /*enabled=*/true, /*includeCameraInSettle=*/false);
    if (!decision.Skip)
        cache.OnRendered(view, 0u, in);
    return decision;
}

// A swaying canopy is the only change at a static camera. The cascade must stay
// in the motion budget (stale by a bounded drift), not render every frame as a
// correctness change.
TEST(VertexModifierContentInvalidation, SwayAloneLeavesASettledCascadeDeferrable)
{
    RenderServices rs;
    const Rendering::ViewId view = MakeView(rs, kWorld);
    CascadeShadowCache cache;
    CascadeRenderInputs in{};
    in.LightVP.Data()[0] = in.LightVP.Data()[5] = 0.1f;
    in.LightVP.Data()[10] = 0.01f;
    in.LightVP.Data()[15] = 1.0f;
    in.WorldId = kWorld;
    in.Resolution = 2048;
    for (uint64_t frame = 1; frame <= 3; ++frame)
        EvaluateCascade(rs, cache, view, in, frame);
    ASSERT_TRUE(EvaluateCascade(rs, cache, view, in, 4).Skip) << "the static cascade settles";

    const Material wind = MakeMaterial(Rendering::MaterialKeyword::HasVertexMod);
    const WorldSubmissionRecord rec = MakeRecord(view, wind, /*castsShadows=*/true);
    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&rec, 1u));
    rs.BuildWorldBatchKeys();

    const CascadeCacheDirtyCause cause = EvaluateCascade(rs, cache, view, in, 5).Cause;
    EXPECT_EQ(cause, CascadeCacheDirtyCause::CasterDeformed);
    EXPECT_EQ(ClassifyCascadeDirtyCause(cause), CascadeUpdateClass::Motion);
}

// The point shadow planner tests every deforming caster of a view against the
// lights it renders, so the derivation lists each one, not only the first.
TEST(VertexModifierContentInvalidation, DerivationListsEveryDeformingCasterOfTheView)
{
    RenderServices rs;
    const Material wind = MakeMaterial(Rendering::MaterialKeyword::HasVertexMod);
    const Material rigid = MakeMaterial(Rendering::MaterialKeyword::None);
    constexpr Rendering::ViewId kView{3u};
    WorldSubmissionRecord records[] = {MakeRecord(kView, wind, /*castsShadows=*/true),
                                       MakeRecord(kView, wind, /*castsShadows=*/false),
                                       MakeRecord(kView, rigid, /*castsShadows=*/true),
                                       MakeRecord(kView, wind, /*castsShadows=*/true)};
    records[0].instanceIndex = 5u;
    records[1].instanceIndex = 6u;
    records[2].instanceIndex = 7u;
    records[3].instanceIndex = 9u;

    WorldDrawBuilder builder(nullptr);
    builder.BeginFrame();
    builder.Submit(std::span<const WorldSubmissionRecord>(records));
    builder.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, /*drawnStateGeneration=*/0u);

    const std::span<const uint32_t> casters = builder.GetDeformingCasterInstances(kView);
    ASSERT_EQ(casters.size(), 2u);
    EXPECT_EQ(casters[0], 5u);
    EXPECT_EQ(casters[1], 9u);
    EXPECT_TRUE(builder.HasAnimatedVertexModifierCasterSubmissions(kView));

    // A deforming caster that leaves the view changes the set the planner keys on.
    const uint64_t setWithBoth = builder.GetDeformingCasterSetHash(kView);
    builder.BeginFrame();
    builder.Submit(std::span<const WorldSubmissionRecord>(records, 3u));
    builder.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, /*drawnStateGeneration=*/0u);
    ASSERT_EQ(builder.GetDeformingCasterInstances(kView).size(), 1u);
    EXPECT_NE(builder.GetDeformingCasterSetHash(kView), setWithBoth);

    // The merge order of the submissions moves from frame to frame: the same set
    // in another order keeps its hash.
    const WorldSubmissionRecord reordered[] = {records[3], records[2], records[1], records[0]};
    builder.BeginFrame();
    builder.Submit(std::span<const WorldSubmissionRecord>(reordered));
    builder.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, /*drawnStateGeneration=*/0u);
    ASSERT_EQ(builder.GetDeformingCasterInstances(kView).size(), 2u);
    EXPECT_EQ(builder.GetDeformingCasterSetHash(kView), setWithBoth);
}

// A cascade fit by an orthographic light projection that covers x and y in [center - 10, center + 10].
GameEngine::Mathematics::Matrix4x4 OrthoLightAt(float centerX)
{
    constexpr float kHalfWidth = 10.0f;
    constexpr float kHalfDepth = 50.0f;
    return GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ(centerX - kHalfWidth, centerX + kHalfWidth,
                                                                   -kHalfWidth, kHalfWidth, -kHalfDepth, kHalfDepth);
}

// The declare site hands the cache the view's deforming casters and their GPU scene rows: a sway moves only the
// cascade that holds the swaying caster.
TEST(VertexModifierContentInvalidation, ASwayMovesOnlyTheCascadeThatHoldsTheDeformingCasterOfTheView)
{
    using GameEngine::Engine::Renderer::CascadeFrameData;
    using GameEngine::Engine::Renderer::ShadowMapRenderFeatureTestAccess;
    Rendering::DeviceDesc deviceDesc{};
#if defined(__APPLE__)
    deviceDesc.preferredAPI = Rendering::GraphicsAPI::Metal;
#else
    deviceDesc.preferredAPI = Rendering::GraphicsAPI::Vulkan;
#endif
    deviceDesc.enableDebugLayer = false;
    deviceDesc.enableDynamicRendering = true;
    auto device = CreateTestDevice(deviceDesc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";
    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        const Rendering::ViewId view = MakeView(rs, kWorld);
        Rendering::GPUInstance row{};
        row.boundingRadius = 1.0f;
        const uint32_t treeRow = rs.GetGPUScene()->AddInstance(row);
        ASSERT_NE(treeRow, Rendering::GPUScene::kInvalidInstanceIndex);

        // Cascade 0 holds the tree at the origin; cascade 1 covers x in [490, 510].
        CascadeFrameData fd{};
        fd.NumCascades = 2;
        fd.LightVP[0] = fd.LightVPRel[0] = OrthoLightAt(0.0f);
        fd.LightVP[1] = fd.LightVPRel[1] = OrthoLightAt(500.0f);
        CascadeShadowCache cache;
        for (uint32_t c = 0; c < fd.NumCascades; ++c)
        {
            const CascadeRenderInputs in =
                ShadowMapRenderFeatureTestAccess::BuildCascadeCacheInputs(rs, view, fd, c, false, cache);
            cache.OnRendered(view, c, in);
        }

        const Material wind = MakeMaterial(Rendering::MaterialKeyword::HasVertexMod);
        WorldSubmissionRecord rec = MakeRecord(view, wind, /*castsShadows=*/true);
        rec.instanceIndex = treeRow;
        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&rec, 1u));
        rs.BuildWorldBatchKeys();
        ASSERT_TRUE(rs.ReadShadowCasterChanges(kWorld).VertexDeformation);

        const CascadeRenderInputs near =
            ShadowMapRenderFeatureTestAccess::BuildCascadeCacheInputs(rs, view, fd, 0, false, cache);
        const CascadeRenderInputs far =
            ShadowMapRenderFeatureTestAccess::BuildCascadeCacheInputs(rs, view, fd, 1, false, cache);
        EXPECT_EQ(near.DeformationEpoch, rs.ReadShadowCasterChanges(kWorld).Version) << "the tree sways in cascade 0";
        EXPECT_NE(far.DeformationEpoch, near.DeformationEpoch) << "no deforming caster reaches cascade 1";
        rs.Shutdown();
    }
    device->Shutdown();
}

TEST(VertexModifierContentInvalidation, DeformerIsScopedToItsWorld)
{
    RenderServices rs;
    const Rendering::ViewId view = MakeView(rs, kWorld);
    MakeView(rs, kOtherWorld);
    const Material wind = MakeMaterial(Rendering::MaterialKeyword::HasVertexMod);
    const WorldSubmissionRecord rec = MakeRecord(view, wind, /*castsShadows=*/true);

    const uint64_t ownBefore = rs.ReadShadowCasterContentVersion(kWorld);
    const uint64_t otherBefore = rs.ReadShadowCasterContentVersion(kOtherWorld);

    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&rec, 1u));
    rs.BuildWorldBatchKeys();

    EXPECT_GT(rs.ReadShadowCasterContentVersion(kWorld), ownBefore)
        << "the submitted world must advance";
    EXPECT_EQ(rs.ReadShadowCasterContentVersion(kOtherWorld), otherBefore)
        << "a swaying tree in one world must not invalidate another world's shadows";
}

} // namespace
