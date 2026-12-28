// CascadeShadowCacheTests — the static-scene cascade shadow cache's
// invalidation state machine (GE_SHADOW_STATIC_CACHE lane). Pure CPU: no
// device, no RenderServices. Covers the settle rule (one-frame cull lag with
// frame-stamp gap detection), every dirty cause in priority order, the
// exec→declare under-draw feedback, contributor pin + disappearance, the
// disabled-measurement mode, and the physical-lifetime invalidation hooks.
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/CascadeCacheLogFormat.h"
#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/FeatureDeclareContext.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/Pipeline/Nodes/ShadowMapNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ShadowCasterChangeStage.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "EngineLogCapture.h"
#include "RGPassQuery.h"
#include "ShadowMapRenderFeatureTestAccess.h"
#include "SharedHeadlessDevice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using GameEngine::Engine::Renderer::CascadeCacheDirtyCause;
using GameEngine::Engine::Renderer::CascadeDeformingCasters;
using GameEngine::Engine::Renderer::CascadeFrameOutcome;
using GameEngine::Engine::Renderer::CascadeRenderInputs;
using GameEngine::Engine::Renderer::CascadeShadowCache;
using GameEngine::Engine::Renderer::DepthUnderDrawKind;
using GameEngine::Engine::Renderer::ShadowCasterChangeSet;
using GameEngine::Engine::Renderer::ShadowCasterChangeScope;
using GameEngine::Engine::Renderer::ShadowCasterChangeSource;
using GameEngine::Engine::Renderer::ShadowCasterChangeSphere;
using GameEngine::Engine::Renderer::ShadowCasterClass;
using GameEngine::Engine::Renderer::StaticCasterCount;
using GameEngine::Engine::Renderer::StaticCasterLayerMode;

namespace
{

constexpr uint32_t kView = 7;
constexpr uint32_t kSlot = CascadeShadowCache::kDepthSlotBase + 1;
constexpr ShadowCasterChangeScope kBounded = ShadowCasterChangeScope::Bounded;
constexpr ShadowCasterChangeScope kUnbounded = ShadowCasterChangeScope::Unbounded;
constexpr ShadowCasterChangeScope kVertexDeformation = ShadowCasterChangeScope::VertexDeformation;

// One advance with a single cause.
ShadowCasterChangeSet Change(uint64_t version, std::span<const ShadowCasterChangeSphere> spheres,
                             ShadowCasterChangeScope scope)
{
    return {version, spheres, scope == kUnbounded, scope == kVertexDeformation};
}
CascadeRenderInputs BaseInputs()
{
    CascadeRenderInputs in{};
    for (int i = 0; i < 16; ++i)
    {
        in.LightVP.Data()[i] = static_cast<float>(i) * 0.5f;
        in.LightVPRel.Data()[i] = static_cast<float>(i) * 0.5f;
        in.CameraViewProj.Data()[i] = static_cast<float>(i) * 0.25f + 1.0f;
    }
    in.CasterFootprint.x = -0.5f;
    in.CasterFootprint.y = -0.25f;
    in.CasterFootprint.z = 0.75f;
    in.CasterFootprint.w = 0.5f;
    in.CasterEpoch = 42;
    in.PhysicalId = 0xABCDEF01u;
    in.Resolution = 2048;
    in.NumCascades = 4;
    in.LODForceLevel = 0xFFFFFFFFu;
    return in;
}

// Drives frames the way the declare site does: each Frame() advances the
// stamp by one; FrameAt() sets an explicit stamp (Evaluate-gap simulation);
// a non-skipped Evaluate commits via OnRendered. CameraInSettle mirrors the
// declare site's fit-freeze wiring (includeCameraInSettle). CullUsedFit states
// that each render's cull ran on its own fit; false is a refit after the cull.
struct CacheDriver
{
    CascadeShadowCache Cache;
    uint64_t Stamp = 0;
    bool CameraInSettle = false;
    bool CullUsedFit = false;

    CascadeShadowCache::Decision Frame(const CascadeRenderInputs& in, bool enabled = true,
                                       uint32_t slot = kSlot)
    {
        return FrameAt(Stamp + 1, in, enabled, slot);
    }
    CascadeShadowCache::Decision FrameAt(uint64_t stamp, const CascadeRenderInputs& in,
                                         bool enabled = true, uint32_t slot = kSlot)
    {
        Stamp = stamp;
        const auto d = Cache.Evaluate(kView, slot, stamp, in, enabled, CameraInSettle);
        if (!d.Skip)
            Cache.OnRendered(kView, slot, in, CascadeShadowCache::LayerUpdate::Draw, CullUsedFit);
        return d;
    }
};

TEST(CascadeShadowCache, FirstRenderThenSettleThenSkip)
{
    CacheDriver drv;
    const auto in = BaseInputs();

    // Frame 1: never rendered.
    auto d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::FirstRender);

    // Frame 2: record matches, but frame 1's cull consumed the previous fit
    // (unknown) — the settle rule demands one more render.
    d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CullNotSettled);

    // Frame 3+: settled — skip.
    d = drv.Frame(in);
    EXPECT_TRUE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::Cached);
    d = drv.Frame(in);
    EXPECT_TRUE(d.Skip);
}

TEST(CascadeShadowCache, ADrawWhoseCullUsedItsNewFitIsSkippedInTheNextFrame)
{
    CacheDriver drv;
    drv.CameraInSettle = true;
    drv.CullUsedFit = true;
    auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    in.LightVP.Data()[12] += 1.0f;
    in.CameraViewProj.Data()[12] += 1.0f;
    EXPECT_FALSE(drv.Frame(in).Skip) << "a new fit draws";
    const auto next = drv.Frame(in);
    EXPECT_TRUE(next.Skip) << "one refit draws once";
    EXPECT_EQ(next.Cause, CascadeCacheDirtyCause::Cached);
}

TEST(CascadeShadowCache, ADrawThatRefitAfterItsCullIsDrawnAgainInTheNextFrame)
{
    CacheDriver drv;
    drv.CullUsedFit = true;
    auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    in.LightVP.Data()[12] += 1.0f;
    drv.CullUsedFit = false;
    EXPECT_FALSE(drv.Frame(in).Skip);
    drv.CullUsedFit = true;
    const auto next = drv.Frame(in);
    EXPECT_FALSE(next.Skip) << "the draw's casters were culled with another fit";
    EXPECT_EQ(next.Cause, CascadeCacheDirtyCause::CullNotSettled);
    EXPECT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowCache, EachInputChangeMissesWithItsCause)
{
    struct Case
    {
        const char* Name;
        void (*Mutate)(CascadeRenderInputs&);
        CascadeCacheDirtyCause Expected;
    };
    const Case cases[] = {
        {"physical", [](CascadeRenderInputs& in) { in.PhysicalId ^= 1u; },
         CascadeCacheDirtyCause::PhysicalChanged},
        {"epoch", [](CascadeRenderInputs& in) { ++in.CasterEpoch; },
         CascadeCacheDirtyCause::CasterContentChanged},
        {"world", [](CascadeRenderInputs& in) { ++in.WorldId; },
         CascadeCacheDirtyCause::CasterContentChanged},
        {"camera", [](CascadeRenderInputs& in) { in.CameraViewProj.Data()[12] += 0.001f; },
         CascadeCacheDirtyCause::CameraChanged},
        {"lightVP", [](CascadeRenderInputs& in) { in.LightVP.Data()[12] += 0.01f; },
         CascadeCacheDirtyCause::CascadeFitChanged},
        {"lightVPRel", [](CascadeRenderInputs& in) { in.LightVPRel.Data()[13] += 0.01f; },
         CascadeCacheDirtyCause::CascadeFitChanged},
        {"casterFootprint", [](CascadeRenderInputs& in) { in.CasterFootprint.z += 0.05f; },
         CascadeCacheDirtyCause::CascadeFitChanged},
        {"casterOutline", [](CascadeRenderInputs& in) { ++in.CasterOutline.EdgeCount; },
         CascadeCacheDirtyCause::CascadeFitChanged},
        {"originSector", [](CascadeRenderInputs& in) { in.RenderOriginSector.y += 1; },
         CascadeCacheDirtyCause::CascadeFitChanged},
        {"resolution", [](CascadeRenderInputs& in) { in.Resolution = 1024; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"numCascades", [](CascadeRenderInputs& in) { in.NumCascades = 3; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"lodBias", [](CascadeRenderInputs& in) { in.ShadowLODBias = 1.0f; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"lodForce", [](CascadeRenderInputs& in) { in.LODForceLevel = 2; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"renderLayers", [](CascadeRenderInputs& in) { in.Layers = GameEngine::Rendering::RenderLayerMask::FromLayer(31); },
         CascadeCacheDirtyCause::ConfigChanged},
        // A selection-mode switch re-derives every mesh row's switch points, so a
        // retained cascade would hold LOD picks the camera pass no longer makes.
        {"lodSelectionMode", [](CascadeRenderInputs& in) { in.SelectionMode = 2u; },
         CascadeCacheDirtyCause::ConfigChanged},
        // The density budget moves the levels the cascade's slice selects, as the SSE scale does.
        {"densityToCoverage", [](CascadeRenderInputs& in) { in.DensityToCoverage += 0.001f; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"densityToRadius", [](CascadeRenderInputs& in) { in.DensityToRadius += 0.01f; },
         CascadeCacheDirtyCause::ConfigChanged},
        // The far match preset moves every far form's match radius, so the cascade's far decision moves.
        {"farMatchPreset", [](CascadeRenderInputs& in) { ++in.FarMatchPreset; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"sseCoverageScale", [](CascadeRenderInputs& in) { in.SseThresholdToCoverage += 0.001f; },
         CascadeCacheDirtyCause::ConfigChanged},
        // The tight scale moves the skinned casters' LOD picks, so a retained cascade would keep a stale skinned LOD.
        {"sseCoverageScaleTight", [](CascadeRenderInputs& in) { in.SseThresholdToCoverageTight += 0.001f; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"casterReduction", [](CascadeRenderInputs& in) { in.CasterReduction = true; },
         CascadeCacheDirtyCause::ConfigChanged},
        {"contributorAppears",
         [](CascadeRenderInputs& in) { in.HasContributorDrawCommands = true; },
         CascadeCacheDirtyCause::ContributorPresent},
    };

    for (const Case& c : cases)
    {
        CacheDriver drv;
        auto in = BaseInputs();
        drv.Frame(in);                          // FirstRender
        drv.Frame(in);                          // settle
        ASSERT_TRUE(drv.Frame(in).Skip) << c.Name;

        c.Mutate(in);
        const auto d = drv.Frame(in);
        EXPECT_FALSE(d.Skip) << c.Name;
        EXPECT_EQ(d.Cause, c.Expected) << c.Name;
    }
}

TEST(CascadeShadowCache, FitTransitionRequiresOneSettleRender)
{
    CacheDriver drv;
    auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    // Camera orbit steps the snapped fit: miss, then ONE settle render (the
    // transition frame's cull consumed the old fit), then skips again.
    in.LightVP.Data()[12] += 0.02f;
    in.CameraViewProj.Data()[14] += 0.01f;
    auto d = drv.Frame(in);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CameraChanged); // camera checked before fit
    d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CullNotSettled);
    d = drv.Frame(in);
    EXPECT_TRUE(d.Skip);
}

TEST(CascadeShadowCache, FrozenCameraStepAloneRequiresResettleUnderFreeze)
{
    // Fit-freeze settle blind spot (rev-2 F1): under the freeze the cull
    // consumes the FROZEN camera out of frameData(N-1). A refit that steps
    // only the frozen camera while landing byte-identical fit bytes (LOD-
    // bound dolly on the static-splits path) rendered against the PREVIOUS
    // frozen snapshot — it must commit UNSETTLED, costing one extra render,
    // instead of freezing a layer culled/LOD'd with the old camera.
    CacheDriver drv;
    drv.CameraInSettle = true;
    auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    in.CameraViewProj.Data()[12] += 0.01f; // frozen-camera step, fit bytes identical
    auto d = drv.Frame(in);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CameraChanged);
    d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CullNotSettled)
        << "camera-step render was culled with the previous frozen snapshot";
    EXPECT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowCache, CameraStepSettlesImmediatelyWithFreezeOff)
{
    // Flag-off exactness: without the freeze the camera stays out of the
    // settle equality — a camera-only step renders once and skips again, the
    // shipped baseline behavior (the residual is the pre-existing one-frame
    // cull lag the always-render pipeline also had).
    CacheDriver drv;
    auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    in.CameraViewProj.Data()[12] += 0.01f;
    auto d = drv.Frame(in);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CameraChanged);
    EXPECT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowCache, EpochOnlyChangeSkipsAgainWithoutResettle)
{
    CacheDriver drv;
    auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    // A caster moved (epoch bump) with an unchanged fit: the re-render's cull
    // consumed the SAME fit, so it is immediately a settled baseline — no
    // second render.
    ++in.CasterEpoch;
    auto d = drv.Frame(in);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CasterContentChanged);
    d = drv.Frame(in);
    EXPECT_TRUE(d.Skip) << "fit never changed - settle must not re-trigger";
}

TEST(CascadeShadowCache, EvaluateGapNeverCommitsSettled)
{
    // Cascade count 4→2→4: slots 2/3 stop being evaluated,
    // then return with a fit that EQUALS the last pre-gap Evaluate's. Without
    // stamp tracking the stale PrevFrame would settle the post-gap render —
    // whose cull slice was built by a frame that never scheduled the slot
    // (empty) — freezing an empty far cascade. With stamps, the gap render
    // commits UNSETTLED; only a render preceded by a CONSECUTIVE equal-fit
    // frame settles.
    CacheDriver drv;
    auto inA = BaseInputs();
    drv.FrameAt(1, inA);
    drv.FrameAt(2, inA);
    ASSERT_TRUE(drv.FrameAt(3, inA).Skip);

    auto inB = BaseInputs();
    inB.LightVP.Data()[12] += 0.02f; // fit B
    auto d = drv.FrameAt(4, inB); // transition frame: renders, unsettled (B != A)
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CascadeFitChanged);

    // Evaluate gap: stamps 5..14 never evaluated (slot dropped out). Post-gap
    // frame with fit B: PrevFrame fit matches (B) but across a gap → the
    // render must commit unsettled.
    d = drv.FrameAt(15, inB);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CullNotSettled);

    // Consecutive frame: the gap render was unsettled, so render once more —
    // this one is preceded by a consecutive equal-fit frame and settles.
    d = drv.FrameAt(16, inB);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CullNotSettled);
    d = drv.FrameAt(17, inB);
    EXPECT_TRUE(d.Skip);
}

TEST(CascadeShadowCache, ExecUnderDrawDirtiesUntilCleanRender)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    // Exec feedback: the last render silently under-drew (async publish gate).
    // The declare site consumes the tracker mark
    // and calls MarkUnderDrew BEFORE Evaluate — no skip this frame.
    drv.Cache.MarkUnderDrew(kView, kSlot, DepthUnderDrawKind::MissedDraws);
    auto d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::ExecUnderDraw);

    // The re-render cleared the flag; with a clean exec (no new mark) and an
    // unchanged fit, the very next frame skips again.
    d = drv.Frame(in);
    EXPECT_TRUE(d.Skip);

    // A repeat under-draw re-dirties — the always-render 1-frame self-heal
    // loop, one mark per bad exec.
    drv.Cache.MarkUnderDrew(kView, kSlot, DepthUnderDrawKind::MissedDraws);
    d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::ExecUnderDraw);
}

// A slice the recorder clears on a zero caster count: the declare site reports
// each render back as EmptySlice before the next Evaluate.
struct EmptySliceDriver
{
    CacheDriver Drv;
    bool Rendered = false;

    CascadeShadowCache::Decision Frame(const CascadeRenderInputs& in)
    {
        if (Rendered)
            Drv.Cache.MarkUnderDrew(kView, kSlot, DepthUnderDrawKind::EmptySlice);
        const auto d = Drv.Frame(in);
        Rendered = !d.Skip;
        return d;
    }
};

TEST(CascadeShadowCache, AStillEmptySliceSettlesAndSkips)
{
    EmptySliceDriver empty;
    const auto in = BaseInputs();
    for (int frame = 0; frame < 4; ++frame)
        empty.Frame(in);
    EXPECT_EQ(empty.Drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::EmptySlice),
              CascadeCacheDirtyCause::Cached);
    EXPECT_TRUE(empty.Frame(in).Skip) << "a still empty slice must stop re-rendering";
    EXPECT_TRUE(empty.Frame(in).Skip);
}

TEST(CascadeShadowCache, ACasterEnteringASettledEmptySliceIsDrawn)
{
    EmptySliceDriver empty;
    auto in = BaseInputs();
    for (int frame = 0; frame < 5; ++frame)
        empty.Frame(in);
    ASSERT_TRUE(empty.Frame(in).Skip);

    // The render of the entering frame reads the previous frame's zero count and
    // clears the slice, so the next renders must not settle on that layer.
    ++in.CasterEpoch;
    EXPECT_EQ(empty.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
    EXPECT_EQ(empty.Frame(in).Cause, CascadeCacheDirtyCause::ExecUnderDraw);
    EXPECT_EQ(empty.Frame(in).Cause, CascadeCacheDirtyCause::ExecUnderDraw);
}

TEST(CascadeShadowCache, ContributorCommandsPinAlwaysRender)
{
    CacheDriver drv;
    auto in = BaseInputs();
    in.HasContributorDrawCommands = true;
    for (int i = 0; i < 4; ++i)
    {
        const auto d = drv.Frame(in);
        EXPECT_FALSE(d.Skip);
        EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::ContributorPresent);
    }
}

TEST(CascadeShadowCache, ContributorDisappearanceDirties)
{
    // Terrain unload: the pin vanishes, but the retained layer still holds the
    // contributor's depth — a matching key must NOT skip until a
    // contributor-free render commits (no phantom terrain shadows).
    CacheDriver drv;
    auto in = BaseInputs();
    in.HasContributorDrawCommands = true;
    drv.Frame(in);
    drv.Frame(in); // both pinned (ContributorPresent), both rendered

    in.HasContributorDrawCommands = false;
    auto d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::ContributorChanged);

    // The contributor-free render is a valid baseline; fit never changed, so
    // the next frame skips.
    d = drv.Frame(in);
    EXPECT_TRUE(d.Skip);
}

TEST(CascadeShadowCache, DisabledNeverSkipsButCountsWouldBeHits)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    for (int i = 0; i < 5; ++i)
    {
        const auto d = drv.Frame(in, /*enabled=*/false);
        EXPECT_FALSE(d.Skip);
    }
    const auto& st = drv.Cache.GetStats(kView);
    EXPECT_EQ(st.Evaluated, 5u);
    EXPECT_EQ(st.Skipped, 0u);
    // Frames 3..5 would have been hits — the measurement mode proves the
    // achievable rate without changing behavior.
    EXPECT_EQ(st.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::Cached)], 3u);
}

TEST(CascadeShadowCache, InvalidateViewForcesFirstRenderAndResettle)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    drv.Cache.InvalidateView(kView);
    auto d = drv.Frame(in);
    EXPECT_FALSE(d.Skip);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::FirstRender);
    d = drv.Frame(in);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::CullNotSettled);
    EXPECT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowCache, ResetDropsStatsAndRecords)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    drv.Frame(in);
    drv.Cache.Reset();
    EXPECT_EQ(drv.Cache.GetStats(kView).Evaluated, 0u);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::FirstRender);
}

// --- Instrumentation window (the periodic [CascadeCache] log's deltas) ---

TEST(CascadeShadowCache, StatsWindowReportsDeltasNotTotals)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    for (int i = 0; i < 5; ++i)
        drv.Frame(in);
    EXPECT_EQ(drv.Cache.ConsumeStatsWindow(kView).View.Evaluated, 5u);

    for (int i = 0; i < 3; ++i)
        drv.Frame(in);
    const auto second = drv.Cache.ConsumeStatsWindow(kView).View;
    EXPECT_EQ(second.Evaluated, 3u);
    // Frames 6..8 are all steady-state hits, so the window's skip and Cached
    // counts move with it rather than restating the run total.
    EXPECT_EQ(second.Skipped, 3u);
    EXPECT_EQ(second.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::Cached)], 3u);
}

// The device-rebuild path (ShadowMapRenderFeature::OnDeviceRebuild -> Reset)
// clears the totals. A snapshot that outlived them would make every field of
// the next window underflow uint64 — and no equality guard can catch it,
// because a large snapshot never equals a small total.
TEST(CascadeShadowCache, StatsWindowDoesNotUnderflowAcrossReset)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    for (int i = 0; i < 8; ++i)
        drv.Frame(in);
    ASSERT_EQ(drv.Cache.ConsumeStatsWindow(kView).View.Evaluated, 8u);
    for (int i = 0; i < 6; ++i)
        drv.Frame(in);

    drv.Cache.Reset();
    for (int i = 0; i < 2; ++i)
        drv.Frame(in);

    const auto window = drv.Cache.ConsumeStatsWindow(kView).View;
    EXPECT_EQ(window.Evaluated, 2u);
    EXPECT_EQ(window.Skipped, 0u); // both post-Reset frames re-render
    EXPECT_EQ(window.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::FirstRender)], 1u);
    EXPECT_EQ(window.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::CullNotSettled)], 1u);
}

// Every counter Evaluate touches advances Evaluated too, which is what makes
// "no evaluations this window" a safe reason to emit nothing: an empty window
// carries no unreported skips or causes with it.
TEST(CascadeShadowCache, EmptyWindowIsZeroInEveryField)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    for (int i = 0; i < 4; ++i)
        drv.Frame(in);
    ASSERT_EQ(drv.Cache.ConsumeStatsWindow(kView).View.Evaluated, 4u);

    const auto empty = drv.Cache.ConsumeStatsWindow(kView).View;
    EXPECT_EQ(empty.Evaluated, 0u);
    EXPECT_EQ(empty.Skipped, 0u);
    for (size_t i = 0; i < empty.CauseCounts.size(); ++i)
        EXPECT_EQ(empty.CauseCounts[i], 0u) << "cause index " << i;

    // ...and consuming an empty window does not disturb the next real one.
    drv.Frame(in);
    EXPECT_EQ(drv.Cache.ConsumeStatsWindow(kView).View.Evaluated, 1u);
}

TEST(CascadeShadowCache, StatsWindowIsUnknownViewSafe)
{
    CacheDriver drv;
    const auto window = drv.Cache.ConsumeStatsWindow(kView + 100).View;
    EXPECT_EQ(window.Evaluated, 0u);
    EXPECT_EQ(window.Skipped, 0u);
}

TEST(CascadeShadowCache, InvalidateViewKeepsTheStatsWindow)
{
    CacheDriver drv;
    const auto in = BaseInputs();
    for (int i = 0; i < 4; ++i)
        drv.Frame(in);
    ASSERT_EQ(drv.Cache.ConsumeStatsWindow(kView).View.Evaluated, 4u);

    // A physical realloc keeps the instrumentation running (unlike Reset), so
    // the snapshot must survive with the totals it references.
    drv.Cache.InvalidateView(kView);
    drv.Frame(in);
    EXPECT_EQ(drv.Cache.ConsumeStatsWindow(kView).View.Evaluated, 1u);
}

TEST(CascadeShadowCache, StormEdgeStateExchangesAndDiesWithTheStats)
{
    CacheDriver drv;
    EXPECT_FALSE(drv.Cache.ExchangeStormActive(kView, 0, true));
    EXPECT_TRUE(drv.Cache.ExchangeStormActive(kView, 0, true));
    EXPECT_FALSE(drv.Cache.ExchangeStormActive(kView, 1, true)) << "each cascade has its own episode";
    EXPECT_TRUE(drv.Cache.ExchangeStormActive(kView, 0, false));
    EXPECT_FALSE(drv.Cache.ExchangeStormActive(kView, 0, true));

    // A device rebuild is a new episode: the next storm window must warn
    // rather than be suppressed by the pre-Reset flag.
    drv.Cache.Reset();
    EXPECT_FALSE(drv.Cache.ExchangeStormActive(kView, 0, true));
}

// --- [CascadeCache] log line composition ---

// Distinct per-cause counts, so any permutation of the format arguments shows
// up as a mismatched label rather than passing silently.
TEST(CascadeCacheLogFormat, HistogramNamesEveryCauseInPriorityOrderWithTheCasterVersion)
{
    CascadeShadowCache::StatsWindow windows{};
    CascadeShadowCache::Stats& window = windows.View;
    const auto set = [&window](CascadeCacheDirtyCause c, uint64_t v)
    { window.CauseCounts[static_cast<size_t>(c)] = v; };
    set(CascadeCacheDirtyCause::FirstRender, 1);
    set(CascadeCacheDirtyCause::ContributorPresent, 2);
    set(CascadeCacheDirtyCause::ContributorChanged, 3);
    set(CascadeCacheDirtyCause::ExecUnderDraw, 4);
    set(CascadeCacheDirtyCause::PhysicalChanged, 5);
    set(CascadeCacheDirtyCause::CasterContentChanged, 6);
    set(CascadeCacheDirtyCause::CameraChanged, 7);
    set(CascadeCacheDirtyCause::CascadeFitChanged, 8);
    set(CascadeCacheDirtyCause::ConfigChanged, 9);
    set(CascadeCacheDirtyCause::CullNotSettled, 10);
    set(CascadeCacheDirtyCause::CasterDeformed, 11);
    // The kept modes print per cascade that evaluated, in cascade order.
    CascadeShadowCache::Stats& near = windows.Cascades[0];
    near.Evaluated = 1;
    near.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Full)] = 12;
    near.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Capture)] = 13;
    near.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Restore)] = 14;
    CascadeShadowCache::Stats& last = windows.Cascades[2];
    last.Evaluated = 1;
    last.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Full)] = 15;
    last.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Capture)] = 16;
    last.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Restore)] = 17;

    EXPECT_EQ(GameEngine::Engine::Renderer::FormatCascadeCacheCauseHistogram(windows, 4242u),
              "first 1 contrib 2 contribchg 3 underdraw 4 phys 5 casters 6@v4242 camera 7 fit 8 "
              "config 9 settle 10 deformed 11 | kept c0 restore 14 capture 13 full 12 c2 restore 17 capture 16 "
              "full 15");
}

// The version is the point of the line: a caster miss count of zero next to a
// static version is exactly the state that was previously undiagnosable.
TEST(CascadeCacheLogFormat, CasterVersionPrintsWithNoCasterMisses)
{
    const CascadeShadowCache::StatsWindow window{};
    EXPECT_NE(GameEngine::Engine::Renderer::FormatCascadeCacheCauseHistogram(window, 9001u)
                  .find("casters 0@v9001"),
              std::string::npos);
}

// The storm warning names one cascade, so its histogram holds that cascade's causes and kept modes, not the view's sum.
TEST(CascadeCacheLogFormat, TheHistogramOfOneCascadeHoldsOnlyItsOwnCounts)
{
    CascadeShadowCache::StatsWindow windows{};
    CascadeShadowCache::Stats& calm = windows.Cascades[0];
    calm.Evaluated = 300;
    calm.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::CameraChanged)] = 40;
    calm.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Restore)] = 260;
    CascadeShadowCache::Stats& storm = windows.Cascades[1];
    storm.Evaluated = 300;
    storm.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::CasterContentChanged)] = 299;
    storm.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::FirstRender)] = 1;
    storm.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Full)] = 300;
    windows.View.Evaluated = 600;
    windows.View.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::CameraChanged)] = 40;
    windows.View.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::CasterContentChanged)] = 299;
    windows.View.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::FirstRender)] = 1;

    EXPECT_EQ(GameEngine::Engine::Renderer::FormatCascadeCacheCauseHistogramForCascade(windows, 1u, 77u),
              "first 1 contrib 0 contribchg 0 underdraw 0 phys 0 casters 299@v77 camera 0 fit 0 config 0 settle 0 "
              "deformed 0 | kept c1 restore 0 capture 0 full 300");
}

TEST(CascadeShadowCache, NeutralTintRequiresACommittedClearOfThisPhysicalLayer)
{
    CascadeShadowCache cache;
    constexpr uint32_t kTint = CascadeShadowCache::kTintSlotBase;
    auto inputs = BaseInputs();
    // An abandoned graph publishes no clear.
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 1, inputs, true, false).HasNeutralTint);
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 2, inputs, true, false).HasNeutralTint);
    cache.OnRendered(kView, kTint, inputs, CascadeShadowCache::LayerUpdate::ClearTint);
    ++inputs.CasterEpoch;
    const auto moved = cache.Evaluate(kView, kTint, 3, inputs, true, false);
    EXPECT_TRUE(moved.HasNeutralTint);
    EXPECT_FALSE(moved.Skip);
    EXPECT_EQ(cache.ConsumeStatsWindow(kView).View.Skipped, 0u);
    cache.OnRendered(kView, kTint, inputs, CascadeShadowCache::LayerUpdate::RetainClearTint);
    EXPECT_EQ(cache.ConsumeStatsWindow(kView).Cascades[0].Skipped, 1u);
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 3, inputs, true, false).HasNeutralTint);
    EXPECT_FALSE(cache.Evaluate(kView + 1, kTint, 4, inputs, true, false).HasNeutralTint);
    EXPECT_FALSE(cache.Evaluate(kView, kTint + 1, 4, inputs, true, false).HasNeutralTint);
    auto replacement = inputs;
    ++replacement.PhysicalId;
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 4, replacement, true, false).HasNeutralTint);
    cache.MarkUnderDrew(kView, kTint, DepthUnderDrawKind::MissedDraws);
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 5, inputs, true, false).HasNeutralTint);
    cache.OnRendered(kView, kTint, inputs);
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 6, inputs, true, false).HasNeutralTint);
    cache.OnRendered(kView, kTint, inputs, CascadeShadowCache::LayerUpdate::ClearTint);
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 7, inputs, false, false).HasNeutralTint);
    cache.InvalidateView(kView);
    EXPECT_FALSE(cache.Evaluate(kView, kTint, 8, inputs, true, false).HasNeutralTint);
}

TEST(CascadeShadowCache, DepthAndTintSlotsAreIndependent)
{
    CacheDriver drv;
    auto depthIn = BaseInputs();
    auto tintIn = BaseInputs();
    tintIn.PhysicalId = 0x5555u; // tint array physical

    const uint32_t depthSlot = CascadeShadowCache::kDepthSlotBase + 2;
    const uint32_t tintSlot = CascadeShadowCache::kTintSlotBase + 2;

    drv.Frame(depthIn, true, depthSlot);
    drv.Frame(depthIn, true, depthSlot);
    ASSERT_TRUE(drv.Frame(depthIn, true, depthSlot).Skip);

    // The tint slot has its own record: first contact is FirstRender even
    // though the depth twin is warm.
    const auto d = drv.Frame(tintIn, true, tintSlot);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::FirstRender);
}

TEST(DepthUnderDrawTracker, MarkConsumeIsKeyedAndOneShot)
{
    GameEngine::Engine::Renderer::DepthUnderDrawTracker tracker;
    constexpr auto kNone = DepthUnderDrawKind::None;
    constexpr auto kEmpty = DepthUnderDrawKind::EmptySlice;
    constexpr auto kMissed = DepthUnderDrawKind::MissedDraws;
    EXPECT_EQ(tracker.Consume(1, 2, 3), kNone);

    tracker.Mark(1, 2, 3, kMissed);
    EXPECT_EQ(tracker.Consume(1, 2, 0), kNone) << "different slice must not consume";
    EXPECT_EQ(tracker.Consume(1, 0, 3), kNone) << "different pass family must not consume";
    EXPECT_EQ(tracker.Consume(9, 2, 3), kNone) << "different view must not consume";
    EXPECT_EQ(tracker.Consume(1, 2, 3), kMissed);
    EXPECT_EQ(tracker.Consume(1, 2, 3), kNone) << "consume is one-shot";

    tracker.Mark(1, 2, 3, kMissed);
    tracker.Mark(1, 2, 3, kMissed); // duplicate marks collapse
    EXPECT_EQ(tracker.Consume(1, 2, 3), kMissed);
    EXPECT_EQ(tracker.Consume(1, 2, 3), kNone);

    tracker.Mark(1, 2, 3, kEmpty);
    tracker.Mark(1, 2, 3, kMissed);
    EXPECT_EQ(tracker.Consume(1, 2, 3), kMissed) << "a missed draw outranks an empty slice";
    tracker.Mark(1, 2, 3, kMissed);
    tracker.Mark(1, 2, 3, kEmpty);
    EXPECT_EQ(tracker.Consume(1, 2, 3), kMissed) << "in either order";

    tracker.Mark(4, 5, 6, kMissed);
    tracker.Reset();
    EXPECT_EQ(tracker.Consume(4, 5, 6), kNone);
}

TEST(DepthUnderDrawTracker, PeekDoesNotConsume)
{
    GameEngine::Engine::Renderer::DepthUnderDrawTracker tracker;
    EXPECT_EQ(tracker.Peek(1, 2, 3), DepthUnderDrawKind::None);
    tracker.Mark(1, 2, 3, DepthUnderDrawKind::EmptySlice);
    EXPECT_EQ(tracker.Peek(1, 2, 3), DepthUnderDrawKind::EmptySlice);
    EXPECT_EQ(tracker.Peek(1, 2, 3), DepthUnderDrawKind::EmptySlice) << "peek must not erase";
    EXPECT_EQ(tracker.Peek(1, 2, 0), DepthUnderDrawKind::None);
    EXPECT_EQ(tracker.Consume(1, 2, 3), DepthUnderDrawKind::EmptySlice);
    EXPECT_EQ(tracker.Peek(1, 2, 3), DepthUnderDrawKind::None);
}

// PeekCause must resolve exactly the cause the same frame's Evaluate resolves
// (the motion plan phase peeks BEFORE the declare sites' single mutating
// Evaluate) — and must not advance the settle tracking or the stats.
TEST(CascadeShadowCache, PeekCauseMatchesEvaluateAndIsReadOnly)
{
    CacheDriver drv;
    auto in = BaseInputs();

    // Unknown view: FirstRender, and still no stats entry afterwards.
    EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::None),
              CascadeCacheDirtyCause::FirstRender);
    EXPECT_EQ(drv.Cache.GetStats(kView).Evaluated, 0u);

    // Warm the record to Cached, peeking before every Evaluate: causes agree.
    for (int i = 0; i < 4; ++i)
    {
        const auto peeked = drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::None);
        const auto d = drv.FrameAt(drv.Stamp + 1, in);
        EXPECT_EQ(peeked, d.Cause) << "frame " << i;
    }
    ASSERT_EQ(drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::None), CascadeCacheDirtyCause::Cached);

    // Each single-field mutation resolves identically through both paths.
    {
        auto camera = in;
        camera.CameraViewProj.Data()[5] += 1.0f;
        EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, camera, DepthUnderDrawKind::None),
                  CascadeCacheDirtyCause::CameraChanged);
    }
    {
        auto fit = in;
        fit.LightVP.Data()[12] += 0.25f;
        EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, fit, DepthUnderDrawKind::None),
                  CascadeCacheDirtyCause::CascadeFitChanged);
    }
    {
        auto epoch = in;
        epoch.CasterEpoch += 1;
        EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, epoch, DepthUnderDrawKind::None),
                  CascadeCacheDirtyCause::CasterContentChanged);
    }

    // pendingUnderDraw stands in for a not-yet-consumed tracker mark: the peek
    // resolves ExecUnderDraw exactly as Evaluate will after MarkUnderDrew.
    EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::MissedDraws),
              CascadeCacheDirtyCause::ExecUnderDraw);
    drv.Cache.MarkUnderDrew(kView, kSlot, DepthUnderDrawKind::MissedDraws);
    EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::None),
              CascadeCacheDirtyCause::ExecUnderDraw);
    const auto statsBefore = drv.Cache.GetStats(kView).Evaluated;
    const auto d = drv.FrameAt(drv.Stamp + 1, in);
    EXPECT_EQ(d.Cause, CascadeCacheDirtyCause::ExecUnderDraw);
    EXPECT_EQ(drv.Cache.GetStats(kView).Evaluated, statsBefore + 1)
        << "peeks must not have counted as evaluations";
}


// These matrices describe the raster footprint, including its infinite depth
// extrusion. The tests exercise production attribution and cache decisions.
CascadeRenderInputs FootprintInputs(float halfExtent = 10.0f)
{
    auto in = BaseInputs();
    in.LightVP = GameEngine::Mathematics::Matrix4x4{glm::mat4(0.0f)};
    in.LightVP.Data()[0] = in.LightVP.Data()[5] = 1.0f / halfExtent;
    in.LightVP.Data()[10] = 0.01f;
    in.LightVP.Data()[15] = 1.0f;
    in.WorldId = 99;
    return in;
}

// Tracks the changes; `deforming` unknown by default, so each cascade takes every sway.
uint64_t Track(CacheDriver& drv, CascadeRenderInputs& in, const ShadowCasterChangeSet& changes,
                uint32_t slot = kSlot, const CascadeDeformingCasters& deforming = {})
{
    const CascadeShadowCache::CasterEpochs epochs = drv.Cache.TrackCasterChanges(kView, slot, in, changes, deforming);
    in.CasterEpoch = epochs.Content;
    in.DeformationEpoch = epochs.Deformation;
    return in.CasterEpoch;
}

void SettleSpatialCache(CacheDriver& drv, CascadeRenderInputs& in)
{
    Track(drv, in, Change(10, {}, kUnbounded));
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowAttribution, DistantMoverRetainsNearCascadeButRefreshesFarCascade)
{
    CacheDriver near, far;
    auto nearIn = FootprintInputs(10.0f);
    auto farIn = FootprintInputs(100.0f);
    SettleSpatialCache(near, nearIn);
    SettleSpatialCache(far, farIn);
    const std::array spheres{ShadowCasterChangeSphere{{40.0f, 0.0f, 0.0f}, 2.0f}};
    EXPECT_EQ(Track(near, nearIn, Change(11, spheres, kBounded)), 10u);
    EXPECT_EQ(Track(far, farIn, Change(11, spheres, kBounded)), 11u);
    EXPECT_TRUE(near.Frame(nearIn).Skip);
    EXPECT_EQ(far.Frame(farIn).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

TEST(CascadeShadowAttribution, DepthClampedAndBoundaryCastersAlwaysInvalidate)
{
    for (const auto sphere : {ShadowCasterChangeSphere{{0, 0, -1000000}, 0.1f},
                              ShadowCasterChangeSphere{{0, 0, 1000000}, 0.1f},
                              ShadowCasterChangeSphere{{11, 0, 0}, 1},
                              ShadowCasterChangeSphere{{0, -11, 0}, 1},
                              // Centre departed, but old/new union still touches.
                              ShadowCasterChangeSphere{{20, 0, 0}, 11}})
    {
        CacheDriver drv;
        auto in = FootprintInputs();
        SettleSpatialCache(drv, in);
        const std::array spheres{sphere};
        EXPECT_EQ(Track(drv, in, Change(11, spheres, kBounded)), 11u);
        EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
    }
}

TEST(CascadeShadowAttribution, UsesTheLightAxesAndTranslation)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    // Looking along world X: screen X is world Z, centred on Z=100.
    in.LightVP.Data()[0] = in.LightVP.Data()[10] = 0.0f;
    in.LightVP.Data()[8] = 0.1f;
    in.LightVP.Data()[2] = 0.01f;
    in.LightVP.Data()[12] = -10.0f;
    SettleSpatialCache(drv, in);
    const std::array inside{ShadowCasterChangeSphere{{100000, 0, 100}, 1}};
    EXPECT_EQ(Track(drv, in, Change(11, inside, kBounded)), 11u);
    EXPECT_FALSE(drv.Frame(in).Skip);
    const std::array outside{ShadowCasterChangeSphere{{0, 0, 140}, 1}};
    EXPECT_EQ(Track(drv, in, Change(12, outside, kBounded)), 11u);
    EXPECT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowAttribution, MissedVersionsAndUnboundedChangesRefresh)
{
    for (const auto change : {Change(12, {}, kBounded),
                              Change(11, {}, kUnbounded),
                              Change(2, {}, kBounded)})
    {
        CacheDriver drv;
        auto in = FootprintInputs();
        SettleSpatialCache(drv, in);
        Track(drv, in, change);
        EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
    }
}

// Vegetation sway advances the caster version every frame. Alone, it leaves
// the layer stale by a bounded drift, not wrong: the cause is CasterDeformed,
// which the motion scheduler may defer, and the content epoch holds.
TEST(CascadeShadowAttribution, VertexDeformationAloneResolvesCasterDeformed)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    SettleSpatialCache(drv, in);
    EXPECT_EQ(Track(drv, in, Change(11, {}, kVertexDeformation)), 10u);
    EXPECT_EQ(in.DeformationEpoch, 11u);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterDeformed);
    EXPECT_TRUE(drv.Frame(in).Skip) << "the render at the new deformation is current";
}

TEST(CascadeShadowAttribution, VertexDeformationNeverHidesACorrectnessCause)
{
    {
        // A version gap cannot say what the missed advances were.
        CacheDriver drv;
        auto in = FootprintInputs();
        SettleSpatialCache(drv, in);
        EXPECT_EQ(Track(drv, in, Change(12, {}, kVertexDeformation)), 12u);
        EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
    }
    {
        // A config change in the same frame makes the layer wrong: render now.
        CacheDriver drv;
        auto in = FootprintInputs();
        SettleSpatialCache(drv, in);
        Track(drv, in, Change(11, {}, kVertexDeformation));
        in.ShadowLODBias = 1.0f;
        EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::ConfigChanged);
    }
}

TEST(CascadeShadowAttribution, PlanningAndDeclarationCannotConsumeEachOthersChanges)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    SettleSpatialCache(drv, in);
    const std::array spheres{ShadowCasterChangeSphere{{0, 0, 0}, 1}};
    Track(drv, in, Change(11, spheres, kBounded));
    EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::None),
              CascadeCacheDirtyCause::CasterContentChanged);
    Track(drv, in, Change(11, spheres, kBounded));
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
    EXPECT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowAttribution, IrrelevantLaterChangeCannotClearAnUnrenderedRelevantChange)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    SettleSpatialCache(drv, in);
    const std::array inside{ShadowCasterChangeSphere{{0, 0, 0}, 1}};
    const std::array outside{ShadowCasterChangeSphere{{40, 0, 0}, 1}};
    Track(drv, in, Change(11, inside, kBounded)); // declaration/exec may never run
    EXPECT_EQ(Track(drv, in, Change(12, outside, kBounded)), 11u);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

TEST(CascadeShadowAttribution, WorldRebindWithEqualEpochRefreshes)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    SettleSpatialCache(drv, in);
    ++in.WorldId;
    Track(drv, in, Change(10, {}, kBounded));
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

TEST(CascadeShadowAttribution, DepthAndTintSlotsObserveChangesIndependently)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    const uint32_t depth = CascadeShadowCache::kDepthSlotBase;
    const uint32_t tint = CascadeShadowCache::kTintSlotBase;
    Track(drv, in, Change(10, {}, kUnbounded), depth);
    Track(drv, in, Change(10, {}, kUnbounded), tint);
    const std::array spheres{ShadowCasterChangeSphere{{0, 0, 0}, 1}};
    EXPECT_EQ(Track(drv, in, Change(11, spheres, kBounded), depth), 11u);
    EXPECT_EQ(Track(drv, in, Change(11, spheres, kBounded), tint), 11u);
}

TEST(CascadeShadowAttribution, InvalidBoundsAndProjectionRefreshConservatively)
{
    for (const float invalid : {std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::infinity(), -1.0f})
    {
        CacheDriver drv;
        auto in = FootprintInputs();
        SettleSpatialCache(drv, in);
        const std::array spheres{ShadowCasterChangeSphere{{40, 0, 0}, invalid}};
        EXPECT_EQ(Track(drv, in, Change(11, spheres, kBounded)), 11u);
    }
    CacheDriver drv;
    auto in = FootprintInputs();
    SettleSpatialCache(drv, in);
    in.LightVP.Data()[0] = std::numeric_limits<float>::quiet_NaN();
    const std::array spheres{ShadowCasterChangeSphere{{40, 0, 0}, 1}};
    EXPECT_EQ(Track(drv, in, Change(11, spheres, kBounded)), 11u);
}

TEST(CascadeShadowAttribution, FitChangesStillRefreshAfterIrrelevantMovement)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    SettleSpatialCache(drv, in);
    const std::array spheres{ShadowCasterChangeSphere{{40, 0, 0}, 1}};
    EXPECT_EQ(Track(drv, in, Change(11, spheres, kBounded)), 10u);
    in.LightVP.Data()[12] = -4.0f; // move the cascade to include that caster
    Track(drv, in, Change(11, spheres, kBounded));
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CascadeFitChanged);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CullNotSettled);
    EXPECT_TRUE(drv.Frame(in).Skip);
}

TEST(CascadeShadowAttribution, MoverInRetainedFootprintCannotBecomeAMotionDeferral)
{
    CacheDriver drv;
    auto in = FootprintInputs();
    SettleSpatialCache(drv, in);
    in.LightVP.Data()[12] = -4.0f; // requested footprint moves to X=40
    const std::array spheres{ShadowCasterChangeSphere{{0, 0, 0}, 1}};
    // The mover misses the requested footprint but affects the retained map.
    // CasterContentChanged is mandatory; CascadeFitChanged could be deferred.
    EXPECT_EQ(Track(drv, in, Change(11, spheres, kBounded)), 11u);
    EXPECT_EQ(drv.Cache.PeekCause(kView, kSlot, in, DepthUnderDrawKind::None),
              CascadeCacheDirtyCause::CasterContentChanged);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

// The cull keeps only the casters inside the cascade's caster outline. A mover inside the rectangle but outside the
// outline draws in neither frame, so the layer stays exact. A mover whose cull sphere reaches the outline refreshes it.
TEST(CascadeShadowAttribution, AMoverOutsideTheCasterOutlineKeepsTheCascade)
{
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    // One outline edge keeps the light NDC x <= 0: the world x <= 0 half of the rectangle.
    in.CasterOutline.Edges[0] = {-1.0f, 0.0f, 0.0f};
    in.CasterOutline.EdgeCount = 1;
    GameEngine::Engine::Renderer::WriteCascadeCasterOutlinePlanes(in.CasterOutline, in.LightVP,
                                                                  in.CasterCullPlanes.data());
    SettleSpatialCache(drv, in);

    const std::array outside{ShadowCasterChangeSphere{{6.0f, 0.0f, 0.0f}, 1.0f}};
    EXPECT_EQ(Track(drv, in, Change(11, outside, kBounded)), 10u);
    EXPECT_TRUE(drv.Frame(in).Skip) << "the cull drops the mover at both of its poses";

    // The cull grows the 1 m sphere by its margin to 1.5 m, and the test adds 0.5 m: it reaches x = 0 from x = 1.75.
    const std::array straddling{ShadowCasterChangeSphere{{1.75f, 0.0f, 0.0f}, 1.0f}};
    EXPECT_EQ(Track(drv, in, Change(12, straddling, kBounded)), 12u);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

// A deferral keeps the layer that the kept fit's cull drew. A mover inside the kept outline and outside the
// requested one changes that layer, so the cascade cannot defer.
TEST(CascadeShadowAttribution, AMoverInsideOnlyTheKeptOutlineCannotBecomeAMotionDeferral)
{
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    // The kept outline keeps the light NDC x <= 0.
    in.CasterOutline.Edges[0] = {-1.0f, 0.0f, 0.0f};
    in.CasterOutline.EdgeCount = 1;
    GameEngine::Engine::Renderer::WriteCascadeCasterOutlinePlanes(in.CasterOutline, in.LightVP,
                                                                  in.CasterCullPlanes.data());
    SettleSpatialCache(drv, in);
    // The requested outline keeps the light NDC x >= 0, with the same rectangle.
    in.CasterOutline.Edges[0] = {1.0f, 0.0f, 0.0f};
    GameEngine::Engine::Renderer::WriteCascadeCasterOutlinePlanes(in.CasterOutline, in.LightVP,
                                                                  in.CasterCullPlanes.data());
    const std::array keptOnly{ShadowCasterChangeSphere{{-6.0f, 0.0f, 0.0f}, 1.0f}};
    EXPECT_EQ(Track(drv, in, Change(11, keptOnly, kBounded)), 11u) << "the kept layer holds the mover";
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

// A kept fit that differs only in its cull planes, or only in its resolution, still holds casters that the requested fit
// does not. A mover that only the kept fit holds refreshes the cascade.
TEST(CascadeShadowAttribution, AKeptFitThatDiffersOnlyInItsPlanesOrItsResolutionIsTested)
{
    {
        SCOPED_TRACE("cull planes");
        CacheDriver drv;
        auto in = FootprintInputs(10.0f);
        // The kept planes keep the light NDC x <= 0, the requested planes keep x >= 0.
        GameEngine::Engine::Renderer::CascadeCasterOutline outline{};
        outline.Edges[0] = {-1.0f, 0.0f, 0.0f};
        outline.EdgeCount = 1;
        GameEngine::Engine::Renderer::WriteCascadeCasterOutlinePlanes(outline, in.LightVP, in.CasterCullPlanes.data());
        SettleSpatialCache(drv, in);
        outline.Edges[0] = {1.0f, 0.0f, 0.0f};
        GameEngine::Engine::Renderer::WriteCascadeCasterOutlinePlanes(outline, in.LightVP, in.CasterCullPlanes.data());
        const std::array keptOnly{ShadowCasterChangeSphere{{-6.0f, 0.0f, 0.0f}, 1.0f}};
        EXPECT_EQ(Track(drv, in, Change(11, keptOnly, kBounded)), 11u);
    }
    {
        SCOPED_TRACE("resolution");
        CacheDriver drv;
        auto in = FootprintInputs(10.0f);
        in.Resolution = 64;
        SettleSpatialCache(drv, in);
        in.Resolution = 2048;
        // The mover ends 0.3 m outside the rectangle: inside two texels of 64, outside two texels of 2048.
        const std::array keptOnly{ShadowCasterChangeSphere{{11.3f, 0.0f, 0.0f}, 1.0f}};
        EXPECT_EQ(Track(drv, in, Change(11, keptOnly, kBounded)), 11u);
    }
}

uint64_t SumOf(const std::array<uint64_t, static_cast<size_t>(ShadowCasterChangeSource::Count)>& counts)
{
    uint64_t sum = 0;
    for (const uint64_t count : counts)
        sum += count;
    return sum;
}

// A depth slot of a counted view counts the changes that reach it by source. A change that misses the cascade counts
// nothing there.
TEST(CascadeShadowAttribution, APosedCasterCountsOnlyInTheCascadeItReaches)
{
    constexpr uint32_t kNearSlot = CascadeShadowCache::kDepthSlotBase + 0;
    constexpr uint32_t kFarSlot = CascadeShadowCache::kDepthSlotBase + 3;
    CacheDriver drv;
    auto nearIn = FootprintInputs(10.0f);
    auto farIn = FootprintInputs(100.0f);
    Track(drv, nearIn, Change(10, {}, kUnbounded), kNearSlot);
    Track(drv, farIn, Change(10, {}, kUnbounded), kFarSlot);
    // The view counts from its first counted frame, as when the scatter stats turn on.
    drv.Cache.CountOutcome(kView, 0, CascadeFrameOutcome::Drawn, CascadeCacheDirtyCause::FirstRender);

    ShadowCasterChangeSphere posed{{40.0f, 0.0f, 0.0f}, 2.0f};
    posed.Source = ShadowCasterChangeSource::Pose;
    const std::array spheres{posed};
    Track(drv, nearIn, Change(11, spheres, kBounded), kNearSlot);
    Track(drv, farIn, Change(11, spheres, kBounded), kFarSlot);

    const CascadeShadowCache::ViewOutcomeCounts* counts = drv.Cache.FindOutcomeCounts(kView);
    ASSERT_NE(counts, nullptr);
    const CascadeShadowCache::OutcomeCounts& near = (*counts)[0];
    const CascadeShadowCache::OutcomeCounts& far = (*counts)[3];
    EXPECT_EQ(far.ChangesBySource[static_cast<size_t>(ShadowCasterChangeSource::Pose)], 1u);
    EXPECT_EQ(SumOf(far.ChangesBySource), 1u);
    EXPECT_EQ(SumOf(near.ChangesBySource), 0u) << "the pose cannot reach the near cascade";
    EXPECT_EQ(near.UnboundedAdvances + far.UnboundedAdvances, 0u);
    EXPECT_EQ(near.DeformedAdvances + far.DeformedAdvances, 0u);
}

// The rule that a cascade fit applies to one changed caster, written for one pair: false only when the light XY disk of
// the sphere misses the rectangle plus two texels and the rounding tolerance, or when the cull drops the sphere.
bool ReferenceCasterReaches(const ShadowCasterChangeSphere& sphere, const CascadeRenderInputs& fit)
{
    namespace Mathematics = GameEngine::Mathematics;
    const float w = fit.LightVP[3][3];
    for (int axis = 0; axis < 2; ++axis)
    {
        const double x = static_cast<double>(fit.LightVP[0][axis]) * sphere.Center.X;
        const double y = static_cast<double>(fit.LightVP[1][axis]) * sphere.Center.Y;
        const double z = static_cast<double>(fit.LightVP[2][axis]) * sphere.Center.Z;
        const double translation = fit.LightVP[3][axis];
        const double radius = sphere.Radius * std::hypot(static_cast<double>(fit.LightVP[0][axis]),
                                                         static_cast<double>(fit.LightVP[1][axis]),
                                                         static_cast<double>(fit.LightVP[2][axis]));
        const double rounding = 16.0 * std::numeric_limits<float>::epsilon() *
                                (std::abs(x) + std::abs(y) + std::abs(z) + std::abs(translation) + radius + 1.0);
        if (std::abs(x + y + z + translation) > w + radius + 2.0 * w / fit.Resolution + rounding)
            return false;
    }
    const Mathematics::Vector3 center =
        sphere.Center - Mathematics::WorldPosition::FromSector(fit.RenderOriginSector, Mathematics::Vector3{});
    return !GameEngine::Engine::Renderer::OutsideCascadeCasterSides(
        center, sphere.Radius * GameEngine::Rendering::kCullMarginConservative, fit.CasterCullPlanes);
}

// A cascade of `halfExtent` meters around `center` in the sector (sector, 0, -sector). Its light axes stand oblique to
// the world, and one edge of its caster outline cuts the rectangle.
CascadeRenderInputs ObliqueFit(int sector, const GameEngine::Mathematics::Vector3& center, float halfExtent)
{
    using GameEngine::Mathematics::Matrix4x4;
    CascadeRenderInputs in = BaseInputs();
    in.WorldId = 99;
    in.RenderOriginSector = {sector, 0, -sector};
    const glm::vec3 axes[3] = {glm::vec3(0.8f, 0.0f, -0.6f), glm::vec3(0.36f, 0.8f, 0.48f),
                               glm::vec3(0.48f, -0.6f, 0.64f)};
    const float scales[3] = {1.0f / halfExtent, 1.0f / halfExtent, 0.001f};
    const double world[3] = {sector * GameEngine::Mathematics::kWorldSectorSize + center.x, center.y,
                             -sector * GameEngine::Mathematics::kWorldSectorSize + center.z};
    const float local[3] = {center.x, center.y, center.z};
    in.LightVP = in.LightVPRel = Matrix4x4{glm::mat4(1.0f)};
    for (int row = 0; row < 3; ++row)
    {
        double worldOffset = 0.0;
        double localOffset = 0.0;
        for (int column = 0; column < 3; ++column)
        {
            const float entry = axes[row][column] * scales[row];
            in.LightVP[column][row] = in.LightVPRel[column][row] = entry;
            worldOffset -= static_cast<double>(entry) * world[column];
            localOffset -= static_cast<double>(entry) * local[column];
        }
        in.LightVP[3][row] = static_cast<float>(worldOffset);
        in.LightVPRel[3][row] = static_cast<float>(localOffset);
    }
    in.CasterOutline.Edges[0] = {-0.8f, 0.6f, 0.4f};
    in.CasterOutline.EdgeCount = 1;
    GameEngine::Engine::Renderer::WriteCascadeCasterOutlinePlanes(in.CasterOutline, in.LightVPRel,
                                                                  in.CasterCullPlanes.data());
    return in;
}

// The cache reaches the same answer as the rule for one pair, for casters around a cascade near the origin and far from
// it, also within the rounding tolerance of its border. A change counts for the requested fit and for a kept fit that
// differs. The static epoch takes a static change from the requested fit only.
TEST(CascadeShadowAttribution, EveryChangeReachesACascadeByTheOneRuleNearAndFarFromTheOrigin)
{
    constexpr float kHalfExtent = 20.0f;
    constexpr uint32_t kCasters = 4000;
    std::mt19937 random(1222);
    std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
    for (const int sector : {0, 3, 900})
        for (const bool keptDiffers : {false, true})
        {
            SCOPED_TRACE("sector " + std::to_string(sector) + (keptDiffers ? ", another kept fit" : ", the kept fit"));
            CacheDriver drv;
            CascadeRenderInputs kept = ObliqueFit(sector, {12.0f, 3.0f, -7.0f}, kHalfExtent);
            SettleSpatialCache(drv, kept);
            const CascadeRenderInputs requested =
                keptDiffers ? ObliqueFit(sector, {30.0f, 3.0f, -7.0f}, kHalfExtent) : kept;
            const glm::vec3 right = glm::vec3(0.8f, 0.0f, -0.6f);
            const glm::vec3 up = glm::vec3(0.36f, 0.8f, 0.48f);
            const glm::vec3 forward = glm::vec3(0.48f, -0.6f, 0.64f);
            // The tolerance of the rule in meters, about: the border casters fall on both sides of it.
            const float tolerance = 16.0f * std::numeric_limits<float>::epsilon() * kHalfExtent *
                                    (4.0f + 4.0f * std::abs(requested.LightVP[3][0]));
            uint64_t version = 10;
            uint32_t reached = 0;
            uint32_t borderReached = 0;
            uint32_t mismatches = 0;
            for (uint32_t i = 0; i < kCasters; ++i)
            {
                const bool border = i % 4u == 0u;
                ShadowCasterChangeSphere sphere{};
                sphere.Radius = 5.0f + 4.9f * unit(random);
                float across = 2.0f * kHalfExtent * unit(random);
                if (border)
                    across = std::copysign(kHalfExtent + sphere.Radius + 2.0f * kHalfExtent / 2048.0f +
                                               2.0f * tolerance * unit(random),
                                           across);
                const glm::vec3 offset = right * across + up * (border ? 0.0f : 2.0f * kHalfExtent * unit(random)) +
                                         forward * (200.0f * unit(random));
                sphere.Center = GameEngine::Mathematics::WorldPosition::FromSector(
                    requested.RenderOriginSector,
                    {(keptDiffers ? 30.0f : 12.0f) + offset.x, 3.0f + offset.y, -7.0f + offset.z});
                sphere.Class = i % 2u == 0u ? ShadowCasterClass::Static : ShadowCasterClass::Dynamic;
                const bool reachesRequested = ReferenceCasterReaches(sphere, requested);
                const bool reaches = reachesRequested || (keptDiffers && ReferenceCasterReaches(sphere, kept));
                ++version;
                const CascadeShadowCache::CasterEpochs epochs =
                    drv.Cache.TrackCasterChanges(kView, kSlot, requested, Change(version, {&sphere, 1}, kBounded), {});
                const bool movesStatic = reachesRequested && sphere.Class == ShadowCasterClass::Static;
                if ((epochs.Content == version) != reaches || (epochs.Static == version) != movesStatic)
                    ++mismatches;
                reached += reaches ? 1u : 0u;
                borderReached += border && reaches ? 1u : 0u;
            }
            EXPECT_EQ(mismatches, 0u);
            EXPECT_GT(reached, kCasters / 10u);
            EXPECT_LT(reached, kCasters - kCasters / 10u);
            EXPECT_GT(borderReached, 0u);
            EXPECT_LT(borderReached, kCasters / 4u);
        }
}

// The cache tests a change against a cascade only until the epochs are known: one test per change and fit at most,
// and a static change that reaches the requested fit once more. A kept fit equal to the requested one is not tested.
TEST(CascadeShadowAttribution, EachChangeIsTestedAgainstACascadeOnlyUntilItsEpochsAreKnown)
{
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    SettleSpatialCache(drv, in);
    std::array<ShadowCasterChangeSphere, 8> missing{};
    for (size_t i = 0; i < missing.size(); ++i)
        missing[i] = {{-80.0f - 3.0f * static_cast<float>(i), 0.0f, 0.0f}, 1.0f};
    const uint64_t standingBefore = drv.Cache.GetStats(kView).CasterChangeTests;
    Track(drv, in, Change(11, missing, kBounded));
    EXPECT_EQ(drv.Cache.GetStats(kView).CasterChangeTests - standingBefore, missing.size())
        << "the kept fit is the requested one, and a change that misses it moves no epoch";

    // The requested fit moves: a change that misses it is tested against the kept fit too.
    in.LightVP.Data()[12] = -4.0f;
    const uint64_t before = drv.Cache.GetStats(kView).CasterChangeTests;
    Track(drv, in, Change(12, missing, kBounded));
    EXPECT_EQ(drv.Cache.GetStats(kView).CasterChangeTests - before, 2u * missing.size())
        << "the requested fit and the kept fit";

    std::array<ShadowCasterChangeSphere, 8> reaching = missing;
    reaching[0] = {{40.0f, 0.0f, 0.0f}, 1.0f};
    const uint64_t reachingBefore = drv.Cache.GetStats(kView).CasterChangeTests;
    Track(drv, in, Change(13, reaching, kBounded));
    EXPECT_EQ(drv.Cache.GetStats(kView).CasterChangeTests - reachingBefore, 2u)
        << "the first change decides the content epoch and the static epoch";
}

// A caster row in sector 0 at `center` with bounds of `radius`.
GameEngine::Rendering::GPUInstance CasterRowAt(const GameEngine::Mathematics::Vector3& center, float radius)
{
    GameEngine::Rendering::GPUInstance row{};
    row.boundingCenter = center;
    row.boundingRadius = radius;
    return row;
}

// The known deforming casters `instances` of `rows`, with no margins.
CascadeDeformingCasters KnownDeforming(std::span<const uint32_t> instances,
                                       std::span<const GameEngine::Rendering::GPUInstance> rows, uint64_t setHash = 1)
{
    CascadeDeformingCasters deforming{};
    deforming.Known = true;
    deforming.Instances = instances;
    deforming.Rows = rows;
    deforming.SetHash = setHash;
    return deforming;
}

// A far cascade that covers x in [400, 600].
CascadeRenderInputs DistantFootprintInputs()
{
    auto in = FootprintInputs(100.0f);
    in.LightVP.Data()[12] = -5.0f;
    return in;
}

// A sway moves only the cascades that a deforming caster reaches.
TEST(CascadeShadowAttribution, ADeformingCasterOnlyInTheNearCascadeKeepsTheFarCascade)
{
    CacheDriver near, far;
    auto nearIn = FootprintInputs(10.0f);
    auto farIn = DistantFootprintInputs();
    SettleSpatialCache(near, nearIn);
    SettleSpatialCache(far, farIn);
    const std::array rows{CasterRowAt({0.0f, 0.0f, 0.0f}, 1.0f)};
    const std::array<uint32_t, 1> instances{0};
    const CascadeDeformingCasters deforming = KnownDeforming(instances, rows);
    Track(near, nearIn, Change(11, {}, kVertexDeformation), kSlot, deforming);
    Track(far, farIn, Change(11, {}, kVertexDeformation), kSlot, deforming);
    EXPECT_EQ(near.Frame(nearIn).Cause, CascadeCacheDirtyCause::CasterDeformed);
    EXPECT_TRUE(far.Frame(farIn).Skip) << "no deforming caster reaches the far cascade";
}

// A skinned deforming caster sways at the pose slack of its bounds. The cascade covers x in [-10, 10]: the 2 m bind
// sphere at x = 12.5 misses it, and the 3 m posed sphere reaches it.
TEST(CascadeShadowAttribution, ASkinnedDeformingCasterReachesACascadeByItsPoseSlack)
{
    CacheDriver skinned, rigid;
    auto skinnedIn = FootprintInputs(10.0f);
    auto rigidIn = FootprintInputs(10.0f);
    SettleSpatialCache(skinned, skinnedIn);
    SettleSpatialCache(rigid, rigidIn);
    std::array rows{CasterRowAt({12.5f, 0.0f, 0.0f}, 2.0f), CasterRowAt({12.5f, 0.0f, 0.0f}, 2.0f)};
    rows[0].skinPaletteOffset = 1;
    const std::array<uint32_t, 1> skinnedRow{0};
    const std::array<uint32_t, 1> rigidRow{1};
    Track(skinned, skinnedIn, Change(11, {}, kVertexDeformation), kSlot, KnownDeforming(skinnedRow, rows));
    Track(rigid, rigidIn, Change(11, {}, kVertexDeformation), kSlot, KnownDeforming(rigidRow, rows));
    EXPECT_EQ(skinned.Frame(skinnedIn).Cause, CascadeCacheDirtyCause::CasterDeformed);
    EXPECT_TRUE(rigid.Frame(rigidIn).Skip) << "a rigid row takes no pose slack";
}

// The caster tests of one sway in the slot.
uint64_t CasterTestsOfSway(CacheDriver& drv, CascadeRenderInputs& in, uint64_t version,
                           const CascadeDeformingCasters& deforming)
{
    const uint64_t before = drv.Cache.GetStats(kView).CasterChangeTests;
    Track(drv, in, Change(version, {}, kVertexDeformation), kSlot, deforming);
    return drv.Cache.GetStats(kView).CasterChangeTests - before;
}

// A slot tests its deforming casters once after a change of the set, the margins or the fit. A steady sway tests
// nothing.
TEST(CascadeShadowAttribution, ASwayTestsTheDeformingCastersAgainOnlyAfterTheSetChanges)
{
    CacheDriver drv;
    auto in = DistantFootprintInputs();
    SettleSpatialCache(drv, in);
    const std::array rows{CasterRowAt({0.0f, 0.0f, 0.0f}, 1.0f), CasterRowAt({10.0f, 0.0f, 0.0f}, 1.0f),
                          CasterRowAt({20.0f, 0.0f, 0.0f}, 1.0f)};
    const std::array<uint32_t, 3> instances{0, 1, 2};
    EXPECT_EQ(CasterTestsOfSway(drv, in, 11, KnownDeforming(instances, rows)), 3u);
    EXPECT_EQ(CasterTestsOfSway(drv, in, 12, KnownDeforming(instances, rows)), 0u) << "a steady sway";
    EXPECT_EQ(CasterTestsOfSway(drv, in, 13, KnownDeforming(instances, rows, 2)), 3u) << "the set changed";
    EXPECT_TRUE(drv.Frame(in).Skip);
}

// A deforming caster that moves into a cascade takes the cascade's sways from then on, with the set and fit the same.
TEST(CascadeShadowAttribution, ADeformingCasterThatMovesIntoACascadeTakesItsSways)
{
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    SettleSpatialCache(drv, in);
    std::array rows{CasterRowAt({500.0f, 0.0f, 0.0f}, 1.0f)};
    const std::array<uint32_t, 1> instances{0};
    Track(drv, in, Change(11, {}, kVertexDeformation), kSlot, KnownDeforming(instances, rows));
    EXPECT_TRUE(drv.Frame(in).Skip);

    rows[0] = CasterRowAt({0.0f, 0.0f, 0.0f}, 1.0f);
    ShadowCasterChangeSphere moved{{250.0f, 0.0f, 0.0f}, 251.0f};
    moved.MayDeform = true;
    const std::array spheres{moved};
    Track(drv, in, Change(12, spheres, kBounded), kSlot, KnownDeforming(instances, rows));
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
    Track(drv, in, Change(13, {}, kVertexDeformation), kSlot, KnownDeforming(instances, rows));
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterDeformed);
}

} // namespace

// One frame's caster changes reach a cascade as one advance that keeps every
// cause (#5728). The change sets come from RenderServices, as at the declare.
namespace
{
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::ShadowCasterChanges;
constexpr uint64_t kCasterWorld = 99; // FootprintInputs().WorldId

// The first frame: an unbounded advance, then the cascade settles on it.
void SettleOnFirstFrame(RenderServices& rs, CacheDriver& drv, CascadeRenderInputs& in)
{
    if (rs.ReadShadowCasterContentVersion(kCasterWorld) == 0)
        rs.NotifyShadowCasterContentChanged(kCasterWorld, {}, kUnbounded);
    Track(drv, in, rs.ReadShadowCasterChanges(kCasterWorld));
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);
}
} // namespace

TEST(CascadeShadowAttribution, AnimatingCharacterRetainsTheCascadeItsBoundsMiss)
{
    RenderServices rs;
    CacheDriver near, far;
    auto nearIn = FootprintInputs(10.0f);
    auto farIn = FootprintInputs(100.0f);
    SettleOnFirstFrame(rs, near, nearIn);
    SettleOnFirstFrame(rs, far, farIn);

    // Only a character at x = 40 animates in place; the extraction names it.
    rs.NotifySkinPaletteContentChanged(kCasterWorld);
    const std::array posed{ShadowCasterChangeSphere{{40.0f, 0.0f, 0.0f}, 2.0f}};
    rs.AttributeSkinPoseChange(kCasterWorld, posed);

    const ShadowCasterChangeSet changes = rs.ReadShadowCasterChanges(kCasterWorld);
    EXPECT_EQ(Track(near, nearIn, changes), 1u);
    EXPECT_TRUE(near.Frame(nearIn).Skip) << "the pose cannot reach this cascade";
    EXPECT_EQ(Track(far, farIn, changes), 2u);
    EXPECT_EQ(far.Frame(farIn).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

TEST(CascadeShadowAttribution, PoseChangeNoExtractionNamedRefreshesEveryCascade)
{
    // The class RenderServices forwards to: only BeginWorldDrawFrame ends a frame
    // on RenderServices, and it needs a device.
    ShadowCasterChanges changes;
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    changes.Add(kCasterWorld, {}, kUnbounded);
    Track(drv, in, changes.ReadChanges(kCasterWorld));
    drv.Frame(in);
    drv.Frame(in);
    ASSERT_TRUE(drv.Frame(in).Skip);

    // The frame ends before an extraction names the posed casters: names that
    // arrive in a later frame cannot narrow the frame's advance.
    changes.AddSkinPoseChange(kCasterWorld);
    changes.CloseAll();
    const std::array posed{ShadowCasterChangeSphere{{40.0f, 0.0f, 0.0f}, 2.0f}};
    changes.AttributeSkinPoseChange(kCasterWorld, posed);

    EXPECT_EQ(Track(drv, in, changes.ReadChanges(kCasterWorld)), 2u);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

TEST(CascadeShadowAttribution, MoverAndSwayInOneFrameAdvanceOnceAndKeepTheMoverBounds)
{
    RenderServices rs;
    CacheDriver near, far;
    auto nearIn = FootprintInputs(10.0f);
    auto farIn = FootprintInputs(100.0f);
    SettleOnFirstFrame(rs, near, nearIn);
    SettleOnFirstFrame(rs, far, farIn);

    const std::array mover{ShadowCasterChangeSphere{{40.0f, 0.0f, 0.0f}, 2.0f}};
    rs.NotifyShadowCasterContentChanged(kCasterWorld, mover, kBounded);
    rs.NotifyShadowCasterContentChanged(kCasterWorld, {}, kVertexDeformation);

    const ShadowCasterChangeSet changes = rs.ReadShadowCasterChanges(kCasterWorld);
    EXPECT_EQ(changes.Version, 2u) << "one frame, one advance";
    EXPECT_EQ(Track(near, nearIn, changes), 1u);
    EXPECT_EQ(nearIn.DeformationEpoch, 2u);
    EXPECT_EQ(near.Frame(nearIn).Cause, CascadeCacheDirtyCause::CasterDeformed)
        << "the sway stays deferrable where the mover cannot reach";
    EXPECT_EQ(Track(far, farIn, changes), 2u);
    EXPECT_EQ(far.Frame(farIn).Cause, CascadeCacheDirtyCause::CasterContentChanged);
}

TEST(CascadeShadowAttribution, FullLaneAndSwayInOneFrameRefreshEveryCascade)
{
    RenderServices rs;
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    SettleOnFirstFrame(rs, drv, in);

    // A full-lane extraction names no caster; the sway and a far mover join its advance.
    rs.NotifyShadowCasterContentChanged(kCasterWorld, {}, kUnbounded);
    rs.NotifyShadowCasterContentChanged(kCasterWorld, {}, kVertexDeformation);
    const std::array mover{ShadowCasterChangeSphere{{40.0f, 0.0f, 0.0f}, 2.0f}};
    rs.NotifyShadowCasterContentChanged(kCasterWorld, mover, kBounded);

    EXPECT_EQ(Track(drv, in, rs.ReadShadowCasterChanges(kCasterWorld)), 2u);
    EXPECT_EQ(drv.Frame(in).Cause, CascadeCacheDirtyCause::CasterContentChanged)
        << "a later change of the frame cannot narrow its unbounded change";
}

TEST(CascadeShadowAttribution, MoverAndAnimatingCharacterAdvanceOnceWithBothBounds)
{
    RenderServices rs;
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    SettleOnFirstFrame(rs, drv, in);

    // The animation systems notify first; the extraction then names the pose
    // and publishes its mover.
    rs.NotifySkinPaletteContentChanged(kCasterWorld);
    const std::array posed{ShadowCasterChangeSphere{{0.0f, 40.0f, 0.0f}, 2.0f}};
    const std::array mover{ShadowCasterChangeSphere{{40.0f, 0.0f, 0.0f}, 2.0f}};
    rs.AttributeSkinPoseChange(kCasterWorld, posed);
    rs.NotifyShadowCasterContentChanged(kCasterWorld, mover, kBounded);

    const ShadowCasterChangeSet changes = rs.ReadShadowCasterChanges(kCasterWorld);
    EXPECT_EQ(changes.Version, 2u) << "one frame, one advance";
    EXPECT_FALSE(changes.Unbounded);
    EXPECT_EQ(changes.Spheres.size(), 2u);
    EXPECT_EQ(Track(drv, in, changes), 1u) << "neither change reaches this cascade";
    EXPECT_TRUE(drv.Frame(in).Skip);
}

// --- Kept static layers: sphere classes, the static key and the capture budget ---

namespace
{

ShadowCasterChangeSphere DynamicSphere(float x, float radius)
{
    ShadowCasterChangeSphere sphere{{x, 0.0f, 0.0f}, radius};
    sphere.Class = ShadowCasterClass::Dynamic;
    return sphere;
}

// Tracks the way the declare site does, filling all three epochs.
void TrackAll(CacheDriver& drv, CascadeRenderInputs& in, const ShadowCasterChangeSet& changes)
{
    const CascadeShadowCache::CasterEpochs epochs = drv.Cache.TrackCasterChanges(kView, kSlot, in, changes, {});
    in.CasterEpoch = epochs.Content;
    in.DeformationEpoch = epochs.Deformation;
    in.StaticCasterEpoch = epochs.Static;
}

// Drives a kept slot the way the declare site does: the live decision, the
// static mode of a render, and the commits at exec. nullopt = a cached skip.
struct KeptLayerDriver
{
    CascadeShadowCache Cache;
    uint64_t Stamp = 0;
    // The static records that the scatter readback reports for the slot's open count request.
    uint32_t StaticRecords = StaticCasterCount::kUnknown;

    StaticCasterCount Count() const { return {StaticRecords, Stamp}; }

    std::optional<StaticCasterLayerMode> Frame(const CascadeRenderInputs& in)
    {
        ++Stamp;
        if (Cache.Evaluate(kView, kSlot, Stamp, in, /*enabled=*/true, /*includeCameraInSettle=*/false).Skip)
            return std::nullopt;
        const StaticCasterLayerMode mode =
            Cache.EvaluateStaticLayer(kView, kSlot, Stamp, in, /*captureAllowed=*/true, Count());
        if (mode == StaticCasterLayerMode::Capture)
            Cache.OnStaticLayerCaptured(kView, kSlot, in);
        Cache.OnRendered(kView, kSlot, in);
        return mode;
    }
    // A dynamic caster moves every frame, so the live layer never skips.
    std::optional<StaticCasterLayerMode> MovingFrame(CascadeRenderInputs& in)
    {
        ++in.CasterEpoch;
        return Frame(in);
    }
    // Frames from now through the next capture, inclusive (0 = none in `limit`).
    uint32_t FramesUntilCapture(CascadeRenderInputs& in, uint32_t limit = 200)
    {
        for (uint32_t frames = 1; frames <= limit; ++frames)
            if (MovingFrame(in) == StaticCasterLayerMode::Capture)
                return frames;
        return 0;
    }
};

CascadeRenderInputs KeptInputs()
{
    CascadeRenderInputs in = BaseInputs();
    in.StaticLayerId = 0x5157u;
    return in;
}
} // namespace

// A window where a dynamic caster moves in every frame and each frame restores the kept static layer is not a storm.
TEST(CascadeCacheLogFormat, AWindowThatRestoresTheKeptLayerInEveryFrameIsNoStorm)
{
    constexpr uint32_t kWindowFrames = 300;
    KeptLayerDriver drv;
    CascadeRenderInputs in = KeptInputs();
    ASSERT_NE(drv.FramesUntilCapture(in), 0u);
    EXPECT_GT(drv.Cache.ConsumeStatsWindow(kView).View.Evaluated, 0u) << "the frames up to the capture leave the window";
    for (uint32_t frame = 0; frame < kWindowFrames; ++frame)
        ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore) << "frame " << frame;
    const CascadeShadowCache::Stats window = drv.Cache.ConsumeStatsWindow(kView).Cascades[kSlot];
    ASSERT_EQ(window.Skipped, 0u) << "the live layer re-renders in every frame";
    EXPECT_FALSE(GameEngine::Engine::Renderer::IsCascadeCacheStormWindow(window, /*enabled=*/true, kWindowFrames));
}

// Each cascade has its own window: a near cascade that draws in full in every frame is a storm, and the cascade that
// restores in the same frames is not. The near cascade's glass-tint twin counts in the near cascade's window.
TEST(CascadeCacheLogFormat, EachCascadeHasItsOwnWindowAndTheStormRuleReadsItAlone)
{
    constexpr uint32_t kWindowFrames = 300;
    constexpr uint32_t kNearCascade = 0;
    constexpr uint32_t kNearTintSlot = CascadeShadowCache::kTintSlotBase + kNearCascade;
    KeptLayerDriver drv;
    CascadeRenderInputs in = KeptInputs();
    ASSERT_NE(drv.FramesUntilCapture(in), 0u);
    const CascadeShadowCache::StatsWindow before = drv.Cache.ConsumeStatsWindow(kView);
    ASSERT_EQ(before.Cascades[kNearCascade].Evaluated, 0u);
    for (uint32_t frame = 0; frame < kWindowFrames; ++frame)
    {
        ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore) << "frame " << frame;
        ASSERT_FALSE(drv.Cache.Evaluate(kView, kNearCascade, drv.Stamp, in, true, false).Skip) << "frame " << frame;
        drv.Cache.OnRendered(kView, kNearCascade, in);
        ASSERT_FALSE(drv.Cache.Evaluate(kView, kNearTintSlot, drv.Stamp, in, true, false).Skip) << "frame " << frame;
        drv.Cache.OnRendered(kView, kNearTintSlot, in);
    }
    const CascadeShadowCache::StatsWindow window = drv.Cache.ConsumeStatsWindow(kView);
    EXPECT_EQ(window.Cascades[kNearCascade].Evaluated, 2u * kWindowFrames);
    EXPECT_EQ(window.Cascades[kSlot].Evaluated, kWindowFrames);
    EXPECT_EQ(window.View.Evaluated, 3u * kWindowFrames);
    EXPECT_EQ(window.View.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Restore)], kWindowFrames);
    EXPECT_TRUE(GameEngine::Engine::Renderer::IsCascadeCacheStormWindow(window.Cascades[kNearCascade],
                                                                        /*enabled=*/true, kWindowFrames));
    EXPECT_FALSE(GameEngine::Engine::Renderer::IsCascadeCacheStormWindow(window.Cascades[kSlot], /*enabled=*/true,
                                                                         kWindowFrames));
}

// A window of caster changes with no kept static layer re-renders in every frame: it is a storm.
TEST(CascadeCacheLogFormat, AWindowOfCasterChangesWithNoKeptLayerIsAStorm)
{
    constexpr uint32_t kWindowFrames = 300;
    CacheDriver drv;
    CascadeRenderInputs in = BaseInputs();
    for (uint32_t frame = 0; frame < kWindowFrames; ++frame)
    {
        ++in.CasterEpoch;
        ASSERT_FALSE(drv.Frame(in).Skip) << "frame " << frame;
    }
    const CascadeShadowCache::Stats window = drv.Cache.ConsumeStatsWindow(kView).Cascades[kSlot];
    EXPECT_TRUE(GameEngine::Engine::Renderer::IsCascadeCacheStormWindow(window, /*enabled=*/true, kWindowFrames));
}

// A window of camera motion with no hit is not a storm for that cascade. In the same frames, a cascade whose casters
// change in one frame of ten has motion as 90 percent of its misses, under the share that the rule exempts: its window
// is a storm.
TEST(CascadeCacheLogFormat, AWindowOfCameraMotionIsNoStorm)
{
    constexpr uint32_t kWindowFrames = 300;
    constexpr uint32_t kCasterSlot = CascadeShadowCache::kDepthSlotBase + 2;
    constexpr uint32_t kCasterFrameEvery = 10;
    CacheDriver drv;
    CascadeRenderInputs moving = BaseInputs();
    CascadeRenderInputs changing = BaseInputs();
    drv.Frame(moving);
    drv.FrameAt(drv.Stamp, changing, /*enabled=*/true, kCasterSlot);
    drv.Cache.ConsumeStatsWindow(kView);
    for (uint32_t frame = 0; frame < kWindowFrames; ++frame)
    {
        moving.CameraViewProj.Data()[12] += 0.001f;
        ASSERT_FALSE(drv.Frame(moving).Skip) << "frame " << frame;
        if (frame % kCasterFrameEvery == 0)
            ++changing.CasterEpoch;
        else
            changing.CameraViewProj.Data()[12] += 0.001f;
        ASSERT_FALSE(drv.FrameAt(drv.Stamp, changing, /*enabled=*/true, kCasterSlot).Skip) << "frame " << frame;
    }
    const CascadeShadowCache::StatsWindow window = drv.Cache.ConsumeStatsWindow(kView);
    EXPECT_FALSE(GameEngine::Engine::Renderer::IsCascadeCacheStormWindow(window.Cascades[kSlot], /*enabled=*/true,
                                                                         kWindowFrames));
    EXPECT_TRUE(GameEngine::Engine::Renderer::IsCascadeCacheStormWindow(window.Cascades[kCasterSlot],
                                                                        /*enabled=*/true, kWindowFrames));
}

// A row that only moves or turns carries the distance its rigid bounds moved: the move, plus the turn at the radius.
// A row that changes another input carries no bound, and a row written unchanged is a presence change.
TEST(ShadowCasterChanges, AChangeSphereCarriesItsSourceAndTheDistanceItsCasterMoved)
{
    using GameEngine::Engine::Renderer::AppendCasterRowChange;
    using GameEngine::Engine::Renderer::kUnknownCasterDisplacement;
    GameEngine::Rendering::GPUInstance rest{};
    rest.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    rest.boundingRadius = 2.0f;
    rest.flags = GameEngine::Rendering::kInstanceFlagCastsShadows;
    // The one change that writing `current` over `previous` appends.
    const auto change = [](const GameEngine::Rendering::GPUInstance* previous,
                           const GameEngine::Rendering::GPUInstance& current)
    {
        std::vector<ShadowCasterChangeSphere> changes;
        AppendCasterRowChange(previous, current, {}, changes);
        EXPECT_EQ(changes.size(), 1u);
        return changes.empty() ? ShadowCasterChangeSphere{} : changes[0];
    };

    GameEngine::Rendering::GPUInstance moved = rest;
    moved.transform[3] = glm::vec4(3.0f, 4.0f, 0.0f, 1.0f);
    moved.boundingCenter = GameEngine::Mathematics::Vector3(3.0f, 4.0f, 0.0f);
    const ShadowCasterChangeSphere move = change(&rest, moved);
    EXPECT_EQ(move.Source, ShadowCasterChangeSource::Transform);
    EXPECT_FLOAT_EQ(move.DisplacementBound, 5.0f);

    // A quarter turn about +Y: ||A' - A||_F is 2, at a radius of 2.
    GameEngine::Rendering::GPUInstance turned = rest;
    turned.transform[0] = glm::vec4(0.0f, 0.0f, -1.0f, 0.0f);
    turned.transform[2] = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(change(&rest, turned).DisplacementBound, 4.0f);

    GameEngine::Rendering::GPUInstance recolored = moved;
    recolored.materialIndex = 3;
    const ShadowCasterChangeSphere recolor = change(&rest, recolored);
    EXPECT_EQ(recolor.Source, ShadowCasterChangeSource::Transform);
    EXPECT_EQ(recolor.DisplacementBound, kUnknownCasterDisplacement);

    const ShadowCasterChangeSphere appeared = change(nullptr, rest);
    EXPECT_EQ(appeared.Source, ShadowCasterChangeSource::Presence);
    EXPECT_EQ(appeared.DisplacementBound, kUnknownCasterDisplacement);
}

// A skinned row can draw to its pose slack past its bounds, a rigid row only to its bounds. The material's
// deformation margin widens both, times the largest axis scale.
TEST(ShadowCasterChanges, ACasterReachHoldsThePoseSlackAndTheDeformationMargin)
{
    using GameEngine::Engine::Renderer::CasterReachRadius;
    GameEngine::Rendering::GPUInstance rigid{};
    rigid.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    rigid.transform[0][0] = rigid.transform[1][1] = rigid.transform[2][2] = 2.0f;
    rigid.boundingRadius = 2.0f;
    rigid.materialIndex = 1u;
    GameEngine::Rendering::GPUInstance skinned = rigid;
    skinned.skinPaletteOffset = 64u;
    const std::vector<float> margins{0.0f, 0.5f};
    EXPECT_FLOAT_EQ(CasterReachRadius(rigid, {}), 2.0f);
    EXPECT_FLOAT_EQ(CasterReachRadius(skinned, {}), 2.0f * GameEngine::Rendering::kCullMarginConservative);
    EXPECT_FLOAT_EQ(CasterReachRadius(rigid, margins), 2.0f + 0.5f * 2.0f);
    EXPECT_FLOAT_EQ(CasterReachRadius(skinned, margins),
                    (2.0f + 0.5f * 2.0f) * GameEngine::Rendering::kCullMarginConservative);
}

// A caster whose material can move its vertices is depth material-dependent. A change of its row says so.
TEST(ShadowCasterChanges, AChangeSphereSaysWhenItsCasterMayDeform)
{
    using GameEngine::Engine::Renderer::EnclosingCasterSphere;
    GameEngine::Rendering::GPUInstance opaque{};
    opaque.boundingRadius = 1.0f;
    opaque.flags = GameEngine::Rendering::kInstanceFlagCastsShadows;
    GameEngine::Rendering::GPUInstance swaying = opaque;
    swaying.flags |= GameEngine::Rendering::kInstanceFlagDepthMaterialDependent;
    EXPECT_FALSE(EnclosingCasterSphere(opaque, opaque, ShadowCasterChangeSource::Presence, {}).MayDeform);
    EXPECT_TRUE(EnclosingCasterSphere(opaque, swaying, ShadowCasterChangeSource::Transform, {}).MayDeform);
    EXPECT_TRUE(EnclosingCasterSphere(swaying, opaque, ShadowCasterChangeSource::Transform, {}).MayDeform);
}

// The changes that the packages join stay bounded up to the ceiling of their class. A dynamic overflow keeps the static
// spheres, which a static layer reads. A static overflow is unbounded for every consumer.
TEST(ShadowCasterChanges, AClassIsUnboundedOnlyPastItsCeiling)
{
    using GameEngine::Engine::Renderer::kCasterOverflowDynamic;
    using GameEngine::Engine::Renderer::kCasterOverflowStatic;
    using GameEngine::Engine::Renderer::kMaxCasterChangesPerClass;
    const ShadowCasterChangeSphere staticSphere{{5.0f, 0.0f, 0.0f}, 1.0f};
    for (const bool isStatic : {false, true})
        for (const uint32_t count : {129u, kMaxCasterChangesPerClass, kMaxCasterChangesPerClass + 1u})
        {
            SCOPED_TRACE(std::string(isStatic ? "static " : "dynamic ") + std::to_string(count));
            ShadowCasterChanges changes;
            const auto stage = changes.CreateStage();
            stage->Post(kCasterWorld, std::vector<ShadowCasterChangeSphere>(
                                          count, isStatic ? staticSphere : DynamicSphere(0.0f, 1.0f)));
            stage->Post(kCasterWorld, std::vector<ShadowCasterChangeSphere>(
                                          1u, isStatic ? DynamicSphere(0.0f, 1.0f) : staticSphere));
            changes.JoinStages();
            const bool overflows = count > kMaxCasterChangesPerClass;
            const ShadowCasterChangeSet set = changes.ReadChanges(kCasterWorld);
            EXPECT_EQ(set.Unbounded, overflows);
            EXPECT_EQ(set.StaticUnbounded(), overflows && isStatic);
            EXPECT_EQ(set.Spheres.size(), !overflows ? count + 1u : isStatic ? 0u : 1u);
            if (overflows && !isStatic && !set.Spheres.empty())
                EXPECT_EQ(set.Spheres[0].Class, ShadowCasterClass::Static);
            EXPECT_EQ(changes.TakeSphereOverflow(kCasterWorld),
                      !overflows ? 0u : isStatic ? kCasterOverflowStatic : kCasterOverflowDynamic);
        }
}

// The log gets one line for each class in an overflow episode. An episode ends only after a run of frames with no
// overflow, so a crowd that passes the ceiling in every second frame logs once.
TEST(ShadowCasterChanges, AnOverflowEpisodeLogsOnceAndEndsAfterARunOfQuietFrames)
{
    using GameEngine::Engine::Renderer::kMaxCasterChangesPerClass;
    const std::vector<ShadowCasterChangeSphere> dynamicCrowd(kMaxCasterChangesPerClass + 1u, DynamicSphere(0.0f, 1.0f));
    const std::vector<ShadowCasterChangeSphere> staticCrowd(kMaxCasterChangesPerClass + 1u,
                                                            ShadowCasterChangeSphere{{0.0f, 0.0f, 0.0f}, 1.0f});
    ShadowCasterChanges changes;
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
    const auto linesOf = [&lines](std::string_view text)
    {
        Logger::Log::Flush();
        return GameEngine::TestLog::CountLinesContaining(lines, text);
    };
    const auto overflowFrame = [&changes](std::span<const ShadowCasterChangeSphere> crowd)
    {
        changes.Add(kCasterWorld, crowd, kBounded);
        changes.CloseAll();
    };
    const auto quietFrames = [&changes](uint32_t count)
    {
        for (uint32_t i = 0; i < count; ++i)
            changes.CloseAll();
    };

    for (uint32_t i = 0; i < 10; ++i)
    {
        overflowFrame(dynamicCrowd);
        quietFrames(1);
    }
    EXPECT_EQ(linesOf("[ShadowCasters] dynamic caster overflow"), 1u);
    overflowFrame(staticCrowd);
    EXPECT_EQ(linesOf("[ShadowCasters] static caster overflow"), 1u) << "the other class has a line of its own";

    quietFrames(ShadowCasterChanges::kOverflowEpisodeFrames - 1u);
    overflowFrame(dynamicCrowd);
    EXPECT_EQ(linesOf("[ShadowCasters] dynamic caster overflow"), 1u) << "the episode still runs";
    quietFrames(ShadowCasterChanges::kOverflowEpisodeFrames);
    overflowFrame(dynamicCrowd);
    EXPECT_EQ(linesOf("[ShadowCasters] dynamic caster overflow"), 2u) << "a new episode";
}

TEST(ShadowCasterChanges, AnUnnamedSkinPoseLeavesStaticChangesBounded)
{
    ShadowCasterChanges changes;
    changes.AddSkinPoseChange(kCasterWorld);
    changes.CloseAll();
    const ShadowCasterChangeSet set = changes.ReadChanges(kCasterWorld);
    EXPECT_TRUE(set.Unbounded);
    EXPECT_FALSE(set.StaticUnbounded()) << "a skin pose moves only skinned casters, which are dynamic";
}

TEST(CascadeStaticLayer, OnlyStaticChangesOverTheFootprintMoveTheStaticEpoch)
{
    CacheDriver drv;
    auto in = FootprintInputs(10.0f);
    TrackAll(drv, in, Change(10, {}, kUnbounded));
    ASSERT_EQ(in.StaticCasterEpoch, 10u);

    const std::array dynamicInside{DynamicSphere(0.0f, 1.0f)};
    TrackAll(drv, in, Change(11, dynamicInside, kBounded));
    EXPECT_EQ(in.CasterEpoch, 11u) << "the live layer redraws for a moving character";
    EXPECT_EQ(in.StaticCasterEpoch, 10u) << "a dynamic caster never dirties the static layer";

    const std::array staticOutside{ShadowCasterChangeSphere{{40.0f, 0.0f, 0.0f}, 2.0f}};
    TrackAll(drv, in, Change(12, staticOutside, kBounded));
    EXPECT_EQ(in.StaticCasterEpoch, 10u);

    const std::array staticInside{ShadowCasterChangeSphere{{0.0f, 0.0f, 0.0f}, 1.0f}};
    TrackAll(drv, in, Change(13, staticInside, kBounded));
    EXPECT_EQ(in.StaticCasterEpoch, 13u);

    ShadowCasterChangeSet dynamicOverflow = Change(14, {}, kUnbounded);
    dynamicOverflow.StaticBounded = true;
    TrackAll(drv, in, dynamicOverflow);
    EXPECT_EQ(in.CasterEpoch, 14u);
    EXPECT_EQ(in.StaticCasterEpoch, 13u);

    TrackAll(drv, in, Change(15, {}, kVertexDeformation));
    EXPECT_EQ(in.DeformationEpoch, 15u);
    EXPECT_EQ(in.StaticCasterEpoch, 13u) << "swaying casters are dynamic";

    TrackAll(drv, in, Change(16, {}, kUnbounded));
    EXPECT_EQ(in.StaticCasterEpoch, 16u);
    TrackAll(drv, in, Change(18, staticOutside, kBounded));
    EXPECT_EQ(in.StaticCasterEpoch, 18u) << "a missed version refreshes";
}

TEST(CascadeStaticLayer, SplitCasterRangesOnlyOnceTheLayerCanCaptureOrRestore)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    const auto needsClasses = [&] { return drv.Cache.MayUseStaticLayer(kView, kSlot); };
    EXPECT_FALSE(needsClasses()) << "a cold slot cannot capture";
    ASSERT_EQ(drv.Frame(in), StaticCasterLayerMode::Full);
    EXPECT_FALSE(needsClasses()) << "no settled key to extend yet";
    ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full);
    EXPECT_TRUE(needsClasses());
    EXPECT_FALSE(drv.Cache.MayUseStaticLayer(kView, kSlot + 1u));
    ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Capture);
    EXPECT_TRUE(needsClasses());
    ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore);

    ++drv.Stamp;
    ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore);
    EXPECT_TRUE(needsClasses()) << "a valid capture alone keeps the class ranges";

    drv.Cache.DropStaticLayers(CascadeCacheDirtyCause::ConfigChanged);
    EXPECT_FALSE(needsClasses()) << "dropping all layers also clears the hold";
    ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full);
    EXPECT_TRUE(needsClasses());
    ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Capture);
}

TEST(CascadeStaticLayer, CapturesOnceTheKeyHoldsOnASettledFrameThenRestores)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    EXPECT_EQ(drv.Frame(in), StaticCasterLayerMode::Full) << "first render: no settled cull yet";
    EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full) << "the settle frame";
    EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Capture);
    for (int i = 0; i < 5; ++i)
        EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore);
    ++in.DeformationEpoch;
    EXPECT_EQ(drv.Frame(in), StaticCasterLayerMode::Restore) << "swaying casters draw over the static layer";
    EXPECT_EQ(drv.Frame(in), std::nullopt) << "an unchanged live layer is still skipped";
}

// The motion cap defers a cascade whose casters only sway on two frames of three. A frame on which the cascade
// draws nothing keeps the static key's hold, so the layer still captures.
TEST(CascadeStaticLayer, AFrameTheCascadeDoesNotDrawKeepsTheHold)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    EXPECT_EQ(drv.Frame(in), StaticCasterLayerMode::Full) << "first render: no settled cull yet";
    ++in.DeformationEpoch;
    EXPECT_EQ(drv.Frame(in), StaticCasterLayerMode::Full) << "the settle frame";
    ++in.DeformationEpoch;
    EXPECT_FALSE(drv.Cache.Evaluate(kView, kSlot, ++drv.Stamp, in, /*enabled=*/true, /*includeCameraInSettle=*/false)
                     .Skip)
        << "a deferred frame: evaluated, not drawn";
    ++in.DeformationEpoch;
    EXPECT_EQ(drv.Frame(in), StaticCasterLayerMode::Capture);
}

TEST(CascadeStaticLayer, EachStaticKeyInputDropsTheLayerAndLiveOnlyInputsDoNot)
{
    using Mutation = void (*)(CascadeRenderInputs&);
    // The cull result of the reader outline (CasterOutline) and the footprint enter with the fit; a view resize moves
    // the camera and the SSE coverage scale.
    const std::array<std::pair<const char*, Mutation>, 15> dropping{{
        {"static epoch", [](CascadeRenderInputs& in) { ++in.StaticCasterEpoch; }},
        {"fit", [](CascadeRenderInputs& in) { in.LightVP.Data()[12] += 1.0f; }},
        {"footprint", [](CascadeRenderInputs& in) { in.CasterFootprint.x -= 1.0f; }},
        {"lod camera", [](CascadeRenderInputs& in) { in.CameraViewProj.Data()[0] += 1.0f; }},
        {"lod bias", [](CascadeRenderInputs& in) { in.ShadowLODBias += 1.0f; }},
        {"world", [](CascadeRenderInputs& in) { ++in.WorldId; }},
        {"static layer", [](CascadeRenderInputs& in) { ++in.StaticLayerId; }},
        {"sector", [](CascadeRenderInputs& in) { ++in.RenderOriginSector.x; }},
        {"caster outline", [](CascadeRenderInputs& in) { ++in.CasterOutline.EdgeCount; }},
        {"resolution", [](CascadeRenderInputs& in) { in.Resolution = 1024; }},
        {"cascade count", [](CascadeRenderInputs& in) { in.NumCascades = 3; }},
        {"lod force level", [](CascadeRenderInputs& in) { in.LODForceLevel = 2; }},
        {"sse coverage", [](CascadeRenderInputs& in) { in.SseThresholdToCoverage += 0.001f; }},
        {"sse coverage tight", [](CascadeRenderInputs& in) { in.SseThresholdToCoverageTight += 0.001f; }},
        {"render layers", [](CascadeRenderInputs& in) { in.Layers = GameEngine::Rendering::RenderLayerMask::FromLayer(31); }},
    }};
    for (const auto& [name, mutate] : dropping)
    {
        KeptLayerDriver drv;
        auto in = KeptInputs();
        ASSERT_NE(drv.FramesUntilCapture(in), 0u);
        ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore);
        mutate(in);
        EXPECT_NE(drv.MovingFrame(in), StaticCasterLayerMode::Restore) << name;
    }
    const std::array<std::pair<const char*, Mutation>, 3> keeping{{
        {"caster epoch", [](CascadeRenderInputs& in) { ++in.CasterEpoch; }},
        {"deformation epoch", [](CascadeRenderInputs& in) { ++in.DeformationEpoch; }},
        {"live array", [](CascadeRenderInputs& in) { ++in.PhysicalId; }},
    }};
    for (const auto& [name, mutate] : keeping)
    {
        KeptLayerDriver drv;
        auto in = KeptInputs();
        ASSERT_NE(drv.FramesUntilCapture(in), 0u);
        mutate(in);
        EXPECT_EQ(drv.Frame(in), StaticCasterLayerMode::Restore) << name;
    }
}

TEST(CascadeStaticLayer, OneCapturePerViewPerFrame)
{
    CascadeShadowCache cache;
    std::array<CascadeRenderInputs, 2> in{KeptInputs(), KeptInputs()};
    in[1].LightVP.Data()[0] = 7.0f;
    const std::array<uint32_t, 2> slots{kSlot, kSlot + 1};
    std::array<uint32_t, 2> captureStamp{0, 0};
    for (uint64_t stamp = 1; stamp <= 6; ++stamp)
    {
        uint32_t capturesThisFrame = 0;
        for (size_t i = 0; i < slots.size(); ++i)
        {
            ++in[i].CasterEpoch;
            ASSERT_FALSE(cache.Evaluate(kView, slots[i], stamp, in[i], true, false).Skip);
            if (cache.EvaluateStaticLayer(kView, slots[i], stamp, in[i], true, {}) == StaticCasterLayerMode::Capture)
            {
                cache.OnStaticLayerCaptured(kView, slots[i], in[i]);
                captureStamp[i] = static_cast<uint32_t>(stamp);
                ++capturesThisFrame;
            }
            cache.OnRendered(kView, slots[i], in[i]);
        }
        EXPECT_LE(capturesThisFrame, 1u) << "frame " << stamp;
    }
    EXPECT_EQ(captureStamp[0], 3u);
    EXPECT_EQ(captureStamp[1], 4u) << "the second slot captures on the next frame";
}

namespace
{
constexpr uint32_t kSteppedCascades = 4;

// The captures and restores of each cascade in a window of frames.
struct CascadeModeCounts
{
    std::array<uint32_t, kSteppedCascades> Captures{};
    std::array<uint32_t, kSteppedCascades> Restores{};
};

// What one frame of the driver changes besides its dynamic caster, and the cascades that it draws.
struct SunFrame
{
    bool SunSteps = false;
    bool StaticChange = false; // a static caster changes over every cascade
    uint32_t DrawnMask = ~0u;  // the motion plan defers the other cascades
};

// Four cascades of one view, driven as the declare site does. A dynamic caster changes in every frame, and a sun
// step moves the fit of every cascade at once.
struct SteppedSunDriver
{
    using Modes = std::array<StaticCasterLayerMode, kSteppedCascades>;

    CascadeShadowCache Cache;
    std::array<CascadeRenderInputs, kSteppedCascades> In{};
    // The static records of each cascade. The scatter readback reports them for a frame whose cull split by class.
    std::array<uint32_t, kSteppedCascades> StaticRecords{};
    uint64_t Stamp = 0;
    uint32_t SunSteps = 0;

    SteppedSunDriver()
    {
        for (uint32_t c = 0; c < kSteppedCascades; ++c)
        {
            In[c] = KeptInputs();
            In[c].LightVP.Data()[0] = static_cast<float>(c + 1u);
        }
        StaticRecords.fill(StaticCasterCount::kUnknown);
    }

    // One frame. Returns the mode of each cascade, ModeCount for one that does not draw.
    Modes Frame(const SunFrame& frame)
    {
        ++Stamp;
        SunSteps += frame.SunSteps ? 1u : 0u;
        for (CascadeRenderInputs& in : In)
        {
            ++in.CasterEpoch;
            in.StaticCasterEpoch += frame.StaticChange ? 1u : 0u;
            in.LightVP.Data()[12] = static_cast<float>(SunSteps);
        }
        Cache.ReserveStaticCapture(kView, Stamp, In, frame.DrawnMask);
        Modes modes{};
        modes.fill(StaticCasterLayerMode::ModeCount);
        for (uint32_t c = 0; c < kSteppedCascades; ++c)
        {
            const uint32_t slot = CascadeShadowCache::kDepthSlotBase + c;
            const bool splitsClasses = Cache.MayUseStaticLayer(kView, slot);
            const uint32_t counted = splitsClasses ? StaticRecords[c] : StaticCasterCount::kUnknown;
            EXPECT_FALSE(Cache.Evaluate(kView, slot, Stamp, In[c], true, false).Skip);
            if ((frame.DrawnMask >> c & 1u) == 0u)
                continue;
            modes[c] = Cache.EvaluateStaticLayer(kView, slot, Stamp, In[c], true, {counted, Stamp});
            EXPECT_TRUE(splitsClasses || modes[c] == StaticCasterLayerMode::Full)
                << "frame " << Stamp << " cascade " << c << ": the cull of a capture and a restore splits by class";
            if (modes[c] == StaticCasterLayerMode::Capture)
                Cache.OnStaticLayerCaptured(kView, slot, In[c]);
            Cache.OnRendered(kView, slot, In[c]);
        }
        return modes;
    }

    // `holds` steps of the sun, each held for `length` frames with the step's own, counted per cascade.
    CascadeModeCounts Hold(uint32_t length, uint32_t holds = 1)
    {
        CascadeModeCounts counts;
        for (uint32_t f = 0; f < length * holds; ++f)
        {
            const Modes modes = Frame({.SunSteps = f % length == 0});
            for (uint32_t c = 0; c < kSteppedCascades; ++c)
            {
                counts.Captures[c] += modes[c] == StaticCasterLayerMode::Capture ? 1u : 0u;
                counts.Restores[c] += modes[c] == StaticCasterLayerMode::Restore ? 1u : 0u;
            }
        }
        return counts;
    }
};

// The best counts of `holds` steady holds with one capture per frame: the cascades capture in turn from the step's
// frame on, and each restores until the next step. A capture on the last frame of a hold would serve no restore.
CascadeModeCounts BestCounts(uint32_t length, uint32_t holds)
{
    CascadeModeCounts best;
    for (uint32_t c = 0; c + 1u < length && c < kSteppedCascades; ++c)
    {
        best.Captures[c] = holds;
        best.Restores[c] = (length - 1u - c) * holds;
    }
    return best;
}
} // namespace

// A sun that steps at a steady cadence: one cascade captures on the frame of the step and one on each frame after it,
// and each restores until the next step. A sun that turns in each frame captures nothing.
TEST(CascadeStaticLayer, ASteppedSunCapturesFromTheFrameOfTheStepOn)
{
    constexpr uint32_t kHolds = 24;
    for (const uint32_t length : {1u, 2u, 3u, 6u, 7u, 28u})
    {
        SteppedSunDriver drv;
        drv.Hold(length, kHolds);
        const CascadeModeCounts counts = drv.Hold(length, kHolds);
        const CascadeModeCounts best = BestCounts(length, kHolds);
        EXPECT_EQ(counts.Captures, best.Captures) << "a sun step every " << length << " frames";
        EXPECT_EQ(counts.Restores, best.Restores) << "a sun step every " << length << " frames";
        EXPECT_EQ(counts.Captures[0], length == 1u ? 0u : kHolds) << "a sun step every " << length << " frames";
    }
}

// A day cycle holds the sun for 5 to 7 frames. A static caster that changes over every cascade, once or on each third
// frame, drops every layer. Two rounds later each cascade restores in every frame after its capture again, on
// whichever frame the change came.
TEST(CascadeStaticLayer, UnderADayCycleNoStaticChangeStopsTheCapturesOfACascade)
{
    constexpr std::array<uint32_t, 6> kHolds{5, 6, 7, 6, 5, 7};
    constexpr uint32_t kRoundFrames = 36;
    // The far cascade has the most static casters, so it captures first.
    constexpr std::array<uint32_t, kSteppedCascades> kBest{12, 18, 24, 30};
    constexpr uint32_t kChangeEvery = 3;
    for (const uint32_t changes : {0u, 1u, 24u})
        for (uint32_t firstChange = 0; firstChange < (changes == 0 ? 1u : kRoundFrames); ++firstChange)
        {
            SteppedSunDriver drv;
            drv.StaticRecords = {100, 800, 900, 3000};
            uint32_t frame = 0;
            const auto round = [&](bool changing)
            {
                std::array<uint32_t, kSteppedCascades> restores{};
                for (const uint32_t length : kHolds)
                    for (uint32_t f = 0; f < length; ++f, ++frame)
                    {
                        const uint32_t since = frame - (2u * kRoundFrames + firstChange);
                        const bool change = changing && since < changes * kChangeEvery && since % kChangeEvery == 0;
                        const SteppedSunDriver::Modes modes =
                            drv.Frame({.SunSteps = f == 0, .StaticChange = change});
                        for (uint32_t c = 0; c < kSteppedCascades; ++c)
                            restores[c] += modes[c] == StaticCasterLayerMode::Restore ? 1u : 0u;
                    }
                return restores;
            };
            for (uint32_t i = 0; i < 2; ++i)
                round(/*changing=*/false);
            for (uint32_t i = 0; i < 4; ++i)
                round(/*changing=*/true);
            for (uint32_t i = 0; i < 2; ++i)
                round(/*changing=*/false);
            EXPECT_EQ(round(/*changing=*/false), kBest)
                << changes << " static changes from frame " << firstChange << " of the third round on";
        }
}

// Two holds replace the rhythm that a slot remembers, for longer and for shorter holds.
TEST(CascadeStaticLayer, AChangeOfTheSunsRhythmIsLearnedInTwoHolds)
{
    constexpr uint32_t kHolds = 4;
    for (const auto& [before, after] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
             {28, 1}, {1, 28}, {28, 2}, {2, 28}, {28, 7}, {7, 28}, {7, 1}, {1, 7}})
    {
        SteppedSunDriver drv;
        drv.Hold(before, 8);
        drv.Hold(after, 2);
        const CascadeModeCounts counts = drv.Hold(after, kHolds);
        const CascadeModeCounts best = BestCounts(after, kHolds);
        EXPECT_EQ(counts.Captures, best.Captures) << "from a step every " << before << " frames to " << after;
        EXPECT_EQ(counts.Restores, best.Restores) << "from a step every " << before << " frames to " << after;
    }
}

// When the sun stops, a hold that outlives the holds before it captures: every cascade within two draws of that point
// and its turn.
TEST(CascadeStaticLayer, AfterASteppedSunStopsEveryCascadeCapturesAgain)
{
    for (const uint32_t length : {1u, 2u, 3u, 6u})
    {
        SteppedSunDriver drv;
        drv.Hold(length, 32);
        std::array<uint32_t, kSteppedCascades> captureFrame{};
        captureFrame.fill(~0u);
        for (uint32_t f = 0; f < 2u * length + 2u * kSteppedCascades; ++f)
        {
            const SteppedSunDriver::Modes modes = drv.Frame({.SunSteps = f == 0});
            for (uint32_t c = 0; c < kSteppedCascades; ++c)
                if (modes[c] == StaticCasterLayerMode::Capture)
                    captureFrame[c] = f;
        }
        for (uint32_t c = 0; c < kSteppedCascades; ++c)
            EXPECT_LE(captureFrame[c], std::max(length, 2u) + c) << "length " << length << " cascade " << c;
    }
}

// The cascade with the most static casters takes the view's capture of a frame. A cascade that the frame defers, and
// one whose layer restores, leave the frame to the others.
TEST(CascadeStaticLayer, TheCascadeWithTheMostStaticCastersCapturesFirst)
{
    using Mode = StaticCasterLayerMode;
    using Modes = SteppedSunDriver::Modes;
    SteppedSunDriver drv;
    drv.StaticRecords = {500, 40, 3000, 90};
    drv.Hold(7, 4);
    EXPECT_EQ(drv.Frame({.SunSteps = true}), (Modes{Mode::Full, Mode::Full, Mode::Capture, Mode::Full}));
    EXPECT_EQ(drv.Frame({}), (Modes{Mode::Capture, Mode::Full, Mode::Restore, Mode::Full}));
    EXPECT_EQ(drv.Frame({}), (Modes{Mode::Restore, Mode::Full, Mode::Restore, Mode::Capture}));
    EXPECT_EQ(drv.Frame({}), (Modes{Mode::Restore, Mode::Capture, Mode::Restore, Mode::Restore}));

    drv.Hold(7, 4);
    constexpr uint32_t kRichest = 1u << 2;
    EXPECT_EQ(drv.Frame({.SunSteps = true, .DrawnMask = ~kRichest}),
              (Modes{Mode::Capture, Mode::Full, Mode::ModeCount, Mode::Full}))
        << "the deferred cascade reserves nothing";
    EXPECT_EQ(drv.Frame({}), (Modes{Mode::Restore, Mode::Full, Mode::Capture, Mode::Full}))
        << "it captures on its first draw";

    drv.Hold(7, 4);
    drv.In[1].LightVP.Data()[13] += 1.0f;
    EXPECT_EQ(drv.Frame({}), (Modes{Mode::Restore, Mode::Capture, Mode::Restore, Mode::Restore}))
        << "only the cascade with the fewest static casters refits";
}

// The static casters of a cascade at the break-even save a tenth of a copy with each restore, so a capture needs eleven
// restores to pay: no hold of 8 frames captures, and each hold of 16 frames does.
TEST(CascadeStaticLayer, ACaptureNeedsAHoldThatPaysForItsCopy)
{
    constexpr uint32_t kLayerResolution = 4096;
    SteppedSunDriver drv;
    for (CascadeRenderInputs& in : drv.In)
        in.Resolution = kLayerResolution;
    // 7 records against a break-even of 6.4.
    drv.StaticRecords.fill(7);
    drv.Hold(8, 4);
    EXPECT_EQ(drv.Hold(8, 8).Captures, (std::array<uint32_t, kSteppedCascades>{}));
    drv.Hold(16, 2);
    const CascadeModeCounts counts = drv.Hold(16, 4);
    EXPECT_EQ(counts.Captures, BestCounts(16, 4).Captures);
    EXPECT_EQ(counts.Restores, BestCounts(16, 4).Restores);
}

// A slot whose holds last captures on the first draw of a new fit or camera: its scatter kept both class ranges. A
// static change waits for the next draw. A refit with a caster outline captures nothing, because the next frame refits.
TEST(CascadeStaticLayer, ARefitCapturesOnItsFirstDrawAndAStaticChangeOnTheNext)
{
    using Mode = StaticCasterLayerMode;
    const auto kept = [](KeptLayerDriver& drv, CascadeRenderInputs& in)
    {
        in = KeptInputs();
        ASSERT_NE(drv.FramesUntilCapture(in), 0u);
        ASSERT_EQ(drv.MovingFrame(in), Mode::Restore);
    };
    CascadeRenderInputs in;

    KeptLayerDriver refit;
    ASSERT_NO_FATAL_FAILURE(kept(refit, in));
    in.LightVP.Data()[12] += 1.0f;
    in.CameraViewProj.Data()[12] += 1.0f;
    EXPECT_EQ(refit.MovingFrame(in), Mode::Capture);
    EXPECT_EQ(refit.MovingFrame(in), Mode::Restore);
    in.LightVP.Data()[0] += 1.0f;
    in.DensityToRadius += 0.01f;
    EXPECT_EQ(refit.MovingFrame(in), Mode::Capture) << "a refit that changes the size of the cascade";
    in.DensityToRadius += 0.01f;
    EXPECT_NE(refit.MovingFrame(in), Mode::Restore) << "the density factor is a part of the static key";

    KeptLayerDriver staticChange;
    ASSERT_NO_FATAL_FAILURE(kept(staticChange, in));
    in.LightVP.Data()[12] += 1.0f;
    ++in.StaticCasterEpoch;
    EXPECT_EQ(staticChange.MovingFrame(in), Mode::Full);
    EXPECT_TRUE(staticChange.Cache.MayUseStaticLayer(kView, kSlot)) << "the scatter of the capture splits by class";
    EXPECT_EQ(staticChange.MovingFrame(in), Mode::Capture);

    KeptLayerDriver outlined;
    ASSERT_NO_FATAL_FAILURE(kept(outlined, in));
    in.LightVP.Data()[12] += 1.0f;
    in.CasterOutline.EdgeCount = 4;
    EXPECT_EQ(outlined.MovingFrame(in), Mode::Full);
    in.CasterOutline = {};
    EXPECT_EQ(outlined.MovingFrame(in), Mode::Capture) << "the refit without the outline";

    // With the fit freeze off, a camera and a sun at rest give the same fit and the same outline in every frame.
    KeptLayerDriver heldOutline;
    in = KeptInputs();
    in.CasterOutline.EdgeCount = 4;
    EXPECT_NE(heldOutline.FramesUntilCapture(in), 0u) << "a fit that holds captures with its outline";
    EXPECT_EQ(heldOutline.MovingFrame(in), Mode::Restore);

    // A refit between the cull and the declaration refuses the capture: that frame's draw list came from another fit.
    KeptLayerDriver late;
    ASSERT_NO_FATAL_FAILURE(kept(late, in));
    in.LightVP.Data()[12] += 1.0f;
    ++in.CasterEpoch;
    ++late.Stamp;
    ASSERT_FALSE(late.Cache.Evaluate(kView, kSlot, late.Stamp, in, true, false).Skip);
    EXPECT_EQ(late.Cache.EvaluateStaticLayer(kView, kSlot, late.Stamp, in, /*captureAllowed=*/false, {}), Mode::Full);
    late.Cache.OnRendered(kView, kSlot, in);
    EXPECT_EQ(late.MovingFrame(in), Mode::Capture) << "the next frame that reused the cull's fit";
}

// A sun that turns in each frame serves no capture, so no scatter splits by class.
TEST(CascadeStaticLayer, ASunThatTurnsInEachFrameSplitsNoClass)
{
    SteppedSunDriver drv;
    for (uint32_t frame = 0; frame < 32; ++frame)
    {
        drv.Frame({.SunSteps = true});
        for (uint32_t c = 0; c < kSteppedCascades; ++c)
            EXPECT_FALSE(drv.Cache.MayUseStaticLayer(kView, CascadeShadowCache::kDepthSlotBase + c))
                << "frame " << frame << " cascade " << c;
    }
}

namespace
{
// The layer of the keep rule cases: its break-even is 6.4 static records, so a whole count lies on each side of the
// break-even and of the turn-on count.
constexpr uint32_t kKeepRuleResolution = 4096;

// `share` of the break-even count of a layer of `resolution` texels on a side, in static records.
double BreakEvenShare(uint32_t resolution, double share)
{
    const double texels = static_cast<double>(resolution) * resolution;
    return CascadeShadowCache::kBreakEvenStaticRecordsPerMegatexel * share * texels / (1024.0 * 1024.0);
}
// The largest count below `share` of the break-even, and the smallest count at it or above.
uint32_t RecordsBelow(uint32_t resolution, double share)
{
    return static_cast<uint32_t>(std::ceil(BreakEvenShare(resolution, share))) - 1u;
}
uint32_t RecordsAtLeast(uint32_t resolution, double share)
{
    return static_cast<uint32_t>(std::ceil(BreakEvenShare(resolution, share)));
}

CascadeRenderInputs KeepRuleInputs()
{
    CascadeRenderInputs in = KeptInputs();
    in.Resolution = kKeepRuleResolution;
    return in;
}

// A dynamic caster moves in every frame. Returns the mode of the frame.
StaticCasterLayerMode MovingFrameWithRecords(KeptLayerDriver& drv, CascadeRenderInputs& in, uint32_t records)
{
    drv.StaticRecords = records;
    const std::optional<StaticCasterLayerMode> mode = drv.MovingFrame(in);
    EXPECT_TRUE(mode.has_value());
    return mode.value_or(StaticCasterLayerMode::ModeCount);
}
} // namespace

// (a) A cascade whose capture counts fewer static records than the break-even keeps no layer: it draws in full and
// asks for no class split. (b) A count at the break-even or above keeps the layer, and the cascade restores.
TEST(CascadeStaticLayer, AKeptLayerStaysOnlyWhileItsStaticRecordsCanPayForTheCopy)
{
    using Mode = StaticCasterLayerMode;
    auto in = KeepRuleInputs();
    const uint32_t few = RecordsBelow(in.Resolution, 1.0);
    const uint32_t atBreakEven = RecordsAtLeast(in.Resolution, 1.0);
    const uint32_t many = RecordsAtLeast(in.Resolution, CascadeShadowCache::kKeepOnShare);

    KeptLayerDriver cheap;
    ASSERT_NE(cheap.FramesUntilCapture(in), 0u) << "a cascade keeps its layer until a count decides";
    EXPECT_EQ(MovingFrameWithRecords(cheap, in, few), Mode::Full) << "the capture's count turns the layer off";
    EXPECT_FALSE(cheap.Cache.KeepsStaticLayer(kView, kSlot));
    EXPECT_FALSE(cheap.Cache.MayUseStaticLayer(kView, kSlot)) << "a cascade that keeps no layer splits no class";
    for (uint32_t frame = 0; frame < 8; ++frame)
        EXPECT_EQ(MovingFrameWithRecords(cheap, in, many), Mode::Full) << "frame " << frame << ": no count is asked";
    cheap.Cache.DropStaticLayers(CascadeCacheDirtyCause::ConfigChanged);
    EXPECT_NE(cheap.FramesUntilCapture(in), 0u) << "dropping all layers forgets the count too";

    KeptLayerDriver paying;
    in = KeepRuleInputs();
    ASSERT_NE(paying.FramesUntilCapture(in), 0u);
    for (uint32_t frame = 0; frame < 8; ++frame)
        EXPECT_EQ(MovingFrameWithRecords(paying, in, atBreakEven), Mode::Restore) << "frame " << frame;
    EXPECT_TRUE(paying.Cache.KeepsStaticLayer(kView, kSlot));
}

// (c) A count that sits at the break-even switches the layer off once and never on again: on again needs kKeepOnShare
// of the break-even. Counts between the break-even and that share never switch a kept layer off. (d) A count with no
// request does not switch the rule: only a capture, a refit or a static change asks.
TEST(CascadeStaticLayer, ACountAtTheBreakEvenSwitchesTheLayerOffOnceAndNeverOnAgain)
{
    using Mode = StaticCasterLayerMode;
    auto in = KeepRuleInputs();
    const uint32_t below = RecordsBelow(in.Resolution, 1.0);
    const uint32_t atBreakEven = RecordsAtLeast(in.Resolution, 1.0);
    const uint32_t belowTurnOn = RecordsBelow(in.Resolution, CascadeShadowCache::kKeepOnShare);
    ASSERT_LT(atBreakEven, belowTurnOn);

    KeptLayerDriver on;
    ASSERT_NE(on.FramesUntilCapture(in), 0u);
    for (uint32_t step = 0; step < 6; ++step)
    {
        in.LightVP.Data()[12] += 1.0f; // a refit drops the layer; the recapture asks for a count
        const uint32_t inBand = step % 2 ? atBreakEven : belowTurnOn;
        on.StaticRecords = inBand;
        ASSERT_NE(on.FramesUntilCapture(in), 0u) << "step " << step;
        EXPECT_EQ(MovingFrameWithRecords(on, in, inBand), Mode::Restore) << "step " << step;
    }
    EXPECT_TRUE(on.Cache.KeepsStaticLayer(kView, kSlot));
    for (uint32_t frame = 0; frame < 4; ++frame)
        EXPECT_EQ(MovingFrameWithRecords(on, in, below), Mode::Restore) << "frame " << frame << ": no request is open";

    // The count alternates across the break-even at each request.
    KeptLayerDriver flapping;
    in = KeepRuleInputs();
    ASSERT_NE(flapping.FramesUntilCapture(in), 0u);
    ASSERT_EQ(MovingFrameWithRecords(flapping, in, below), Mode::Full);
    ASSERT_FALSE(flapping.Cache.KeepsStaticLayer(kView, kSlot));
    for (uint32_t step = 0; step < 6; ++step)
    {
        in.LightVP.Data()[12] += 1.0f;
        const uint32_t count = step % 2 ? below : atBreakEven;
        EXPECT_EQ(MovingFrameWithRecords(flapping, in, count), Mode::Full) << "step " << step;
        EXPECT_EQ(MovingFrameWithRecords(flapping, in, count), Mode::Full) << "step " << step;
        EXPECT_FALSE(flapping.Cache.KeepsStaticLayer(kView, kSlot)) << "step " << step;
    }
}

// (e) A cascade that keeps no layer asks for a count at a refit and at a static change. A count that pays turns the
// layer on: the cascade captures when its static content holds and never restores the layer it held before it turned off.
TEST(CascadeStaticLayer, AnOffCascadeTurnsOnAtARefitOrAStaticChangeAndCapturesAfresh)
{
    using Mode = StaticCasterLayerMode;
    for (const bool staticChange : {false, true})
    {
        auto in = KeepRuleInputs();
        const uint32_t few = RecordsBelow(in.Resolution, 1.0);
        const uint32_t many = RecordsAtLeast(in.Resolution, CascadeShadowCache::kKeepOnShare);
        KeptLayerDriver drv;
        ASSERT_NE(drv.FramesUntilCapture(in), 0u);
        const CascadeRenderInputs captured = in;
        ASSERT_EQ(MovingFrameWithRecords(drv, in, few), Mode::Full);
        ASSERT_FALSE(drv.Cache.KeepsStaticLayer(kView, kSlot));

        if (staticChange)
            ++in.StaticCasterEpoch;
        else
            in.LightVP.Data()[12] += 1.0f;
        EXPECT_EQ(MovingFrameWithRecords(drv, in, StaticCasterCount::kUnknown), Mode::Full);
        EXPECT_TRUE(drv.Cache.MayUseStaticLayer(kView, kSlot)) << "the open request splits the next scatter by class";

        // The count arrives after the fit is back at the old capture's: a layer kept from before the switch would
        // restore here. A static change has no way back, so only the fit returns.
        in.LightVP = captured.LightVP;
        EXPECT_EQ(MovingFrameWithRecords(drv, in, many), Mode::Full) << "the count turns the layer on, the hold starts";
        EXPECT_TRUE(drv.Cache.KeepsStaticLayer(kView, kSlot));
        Mode first = Mode::Full;
        for (uint32_t frame = 0; frame < 4 && first == Mode::Full; ++frame)
            first = MovingFrameWithRecords(drv, in, many);
        EXPECT_EQ(first, Mode::Capture) << "static change " << staticChange << ": the layer from before is gone";
        EXPECT_EQ(MovingFrameWithRecords(drv, in, many), Mode::Restore) << "static change " << staticChange;
    }
}

// A count from the break-even to twice the break-even refuses the captures of short holds. A step of the sun counts
// such a cascade again: when static casters arrived since, every cascade captures in each hold.
TEST(CascadeStaticLayer, StaticCastersThatArriveAfterALowCountAreCountedAtTheNextStepOfTheSun)
{
    constexpr uint32_t kHolds = 4;
    constexpr uint32_t kTown = 900;
    const uint32_t atBreakEven = RecordsAtLeast(kKeepRuleResolution, 1.0);
    for (uint32_t few = atBreakEven; few <= 2u * atBreakEven; ++few)
        for (uint32_t length = 2; length <= 7; ++length)
        {
            SteppedSunDriver drv;
            for (CascadeRenderInputs& in : drv.In)
                in.Resolution = kKeepRuleResolution;
            drv.StaticRecords.fill(few);
            drv.Hold(length, 2u * kHolds);
            drv.StaticRecords.fill(kTown);
            drv.Hold(length, kHolds);
            const CascadeModeCounts counts = drv.Hold(length, kHolds);
            const CascadeModeCounts best = BestCounts(length, kHolds);
            EXPECT_EQ(counts.Captures, best.Captures) << "from " << few << " records, a step every " << length;
            EXPECT_EQ(counts.Restores, best.Restores) << "from " << few << " records, a step every " << length;
        }
}

// Holds of three frames give two of the four cascades a layer. A step of the sun counts a cascade without its turn
// again: when it holds the most static casters, it captures first.
TEST(CascadeStaticLayer, ACascadeThatNeverHasItsTurnTakesItWhenItsStaticCastersGrow)
{
    constexpr uint32_t kLength = 3;
    constexpr uint32_t kHolds = 4;
    SteppedSunDriver drv;
    drv.StaticRecords = {500, 400, 300, 20};
    drv.Hold(2u * kLength, kHolds); // every cascade captures and has its count
    drv.Hold(kLength, kHolds);
    EXPECT_EQ(drv.Hold(kLength, kHolds).Captures, (std::array<uint32_t, kSteppedCascades>{kHolds, kHolds, 0, 0}));
    drv.StaticRecords[3] = 3000;
    drv.Hold(kLength, kHolds);
    const CascadeModeCounts counts = drv.Hold(kLength, kHolds);
    EXPECT_EQ(counts.Captures, (std::array<uint32_t, kSteppedCascades>{kHolds, 0, 0, kHolds}));
    EXPECT_EQ(counts.Restores, (std::array<uint32_t, kSteppedCascades>{kHolds, 0, 0, 2u * kHolds}));
}

// A sun that turns in each frame refits in each frame, so a cascade with a low count asks for the next one in each
// frame. Its scatter splits by class only when its holds promise a restore: here never. When the sun stops over many
// static casters, the count comes and every cascade captures.
TEST(CascadeStaticLayer, AnOpenCountRequestSplitsNoClassWhileTheSunTurnsInEachFrame)
{
    SteppedSunDriver drv;
    for (CascadeRenderInputs& in : drv.In)
        in.Resolution = kKeepRuleResolution;
    drv.StaticRecords.fill(RecordsAtLeast(kKeepRuleResolution, 1.0));
    drv.Hold(7, 8);
    drv.Hold(1, 2);
    for (uint32_t frame = 0; frame < 32; ++frame)
    {
        drv.Frame({.SunSteps = true});
        for (uint32_t c = 0; c < kSteppedCascades; ++c)
            EXPECT_FALSE(drv.Cache.MayUseStaticLayer(kView, CascadeShadowCache::kDepthSlotBase + c))
                << "frame " << frame << " cascade " << c;
    }
    drv.StaticRecords.fill(900);
    const CascadeModeCounts rest = drv.Hold(4u + kSteppedCascades);
    EXPECT_EQ(rest.Captures, (std::array<uint32_t, kSteppedCascades>{1, 1, 1, 1}));
}

// (g) A scene of mostly dynamic casters: dynamic casters move in every frame, and each cascade of a 4096 layer holds
// fewer static records than the break-even. All four cascades draw in full.
TEST(CascadeStaticLayer, ADynamicHeavySceneKeepsNoLayerInAnyCascade)
{
    const uint32_t below = RecordsBelow(kKeepRuleResolution, 1.0);
    std::array<uint32_t, kSteppedCascades> staticRecords{};
    for (uint32_t c = 0; c < kSteppedCascades; ++c)
        staticRecords[c] = below * c / (kSteppedCascades - 1u);
    SteppedSunDriver drv;
    for (CascadeRenderInputs& in : drv.In)
        in.Resolution = kKeepRuleResolution;
    std::array<uint32_t, kSteppedCascades> fullFrames{};
    for (uint32_t frame = 0; frame < 64; ++frame)
    {
        ++drv.Stamp;
        for (uint32_t c = 0; c < kSteppedCascades; ++c)
        {
            CascadeRenderInputs& in = drv.In[c];
            const uint32_t slot = CascadeShadowCache::kDepthSlotBase + c;
            ++in.CasterEpoch;
            ASSERT_FALSE(drv.Cache.Evaluate(kView, slot, drv.Stamp, in, true, false).Skip);
            const StaticCasterLayerMode mode =
                drv.Cache.EvaluateStaticLayer(kView, slot, drv.Stamp, in, true, {staticRecords[c], drv.Stamp});
            if (mode == StaticCasterLayerMode::Capture)
                drv.Cache.OnStaticLayerCaptured(kView, slot, in);
            drv.Cache.OnRendered(kView, slot, in);
            fullFrames[c] += frame >= 32 && mode == StaticCasterLayerMode::Full ? 1u : 0u;
        }
    }
    for (uint32_t c = 0; c < kSteppedCascades; ++c)
    {
        EXPECT_EQ(fullFrames[c], 32u) << "cascade " << c;
        EXPECT_FALSE(drv.Cache.KeepsStaticLayer(kView, CascadeShadowCache::kDepthSlotBase + c)) << "cascade " << c;
    }
}

// Each cascade keeps its own layer: a refit of one cascade, or a static change over its footprint only, drops that
// cascade's layer, and the other cascade restores.
TEST(CascadeStaticLayer, ARefitOrAStaticChangeOfOneCascadeDropsOnlyItsLayer)
{
    using Mode = StaticCasterLayerMode;
    CascadeShadowCache cache;
    std::array<CascadeRenderInputs, 2> in{KeptInputs(), KeptInputs()};
    in[1].LightVP.Data()[0] = 7.0f;
    const std::array<uint32_t, 2> slots{kSlot, kSlot + 1};
    const std::array<std::array<Mode, 2>, 8> expected{{{Mode::Full, Mode::Full},
                                                       {Mode::Full, Mode::Full},
                                                       {Mode::Capture, Mode::Full},
                                                       {Mode::Restore, Mode::Capture},
                                                       {Mode::Restore, Mode::Restore},
                                                       {Mode::Capture, Mode::Restore},
                                                       {Mode::Restore, Mode::Full},
                                                       {Mode::Restore, Mode::Capture}}};
    for (uint64_t stamp = 1; stamp <= expected.size(); ++stamp)
    {
        if (stamp == 6)
            in[0].LightVP.Data()[5] += 1.0f; // cascade 0 refits and captures again
        if (stamp == 7)
            ++in[1].StaticCasterEpoch; // a static caster changes over cascade 1's footprint only
        for (size_t i = 0; i < slots.size(); ++i)
        {
            ++in[i].CasterEpoch;
            ASSERT_FALSE(cache.Evaluate(kView, slots[i], stamp, in[i], true, false).Skip);
            const Mode mode = cache.EvaluateStaticLayer(kView, slots[i], stamp, in[i], true, {});
            EXPECT_EQ(mode, expected[stamp - 1][i]) << "frame " << stamp << " cascade " << i;
            if (mode == Mode::Capture)
                cache.OnStaticLayerCaptured(kView, slots[i], in[i]);
            cache.OnRendered(kView, slots[i], in[i]);
        }
    }
    EXPECT_EQ(cache.LastStaticLayerDropCause(kView, slots[0]), CascadeCacheDirtyCause::CascadeFitChanged);
    EXPECT_EQ(cache.LastStaticLayerDropCause(kView, slots[1]), CascadeCacheDirtyCause::CasterContentChanged);
}

// The holds see a caster change only by the static epoch. A static change over the requested fit ends the hold, or asks
// for the count of a cascade without a layer. One that reaches only the kept fit, or no fit, does neither, so the refit
// of a sun step captures on its first draw. So it is for one static caster and for 900 in a frame.
TEST(CascadeStaticLayer, AStaticChangeEndsOnlyTheHoldsOfTheFitThatItReaches)
{
    using Mode = StaticCasterLayerMode;
    // The step moves the fit from x in [-10, 10] to x in [-25, -5].
    constexpr float kInBothFits = -7.5f;
    constexpr float kInTheKeptFit = 5.0f;
    constexpr float kInTheRequestedFit = -20.0f;
    constexpr float kInNoFit = 60.0f;
    for (const size_t casters : {size_t{1}, size_t{900}})
        for (const auto& [changeAt, stepMode] :
             {std::pair{kInTheKeptFit, Mode::Capture}, std::pair{kInTheRequestedFit, Mode::Full},
              std::pair{kInNoFit, Mode::Capture}})
        {
            SCOPED_TRACE(std::to_string(casters) + " static casters at x " + std::to_string(changeAt));
            KeptLayerDriver drv;
            ShadowCasterChanges changes;
            CascadeRenderInputs in = FootprintInputs(10.0f);
            in.StaticLayerId = KeptInputs().StaticLayerId;
            // A dynamic caster moves in every frame. `staticAt`: where static casters change in this frame.
            const auto frame = [&](std::optional<float> staticAt)
            {
                changes.CloseAll();
                changes.Add(in.WorldId, std::array{DynamicSphere(kInBothFits, 1.0f)}, kBounded);
                if (staticAt)
                {
                    const ShadowCasterChangeSphere sphere{{*staticAt, 0.0f, 0.0f}, 1.0f};
                    changes.Add(in.WorldId, std::vector(casters, sphere), kBounded);
                }
                const CascadeShadowCache::CasterEpochs epochs =
                    drv.Cache.TrackCasterChanges(kView, kSlot, in, changes.ReadChanges(in.WorldId), {});
                in.CasterEpoch = epochs.Content;
                in.StaticCasterEpoch = epochs.Static;
                return drv.Frame(in);
            };
            for (const Mode mode : {Mode::Full, Mode::Full, Mode::Capture, Mode::Restore})
                ASSERT_EQ(frame({}), mode);

            in.LightVP.Data()[12] += 1.5f;
            EXPECT_EQ(frame(changeAt), stepMode);
            EXPECT_EQ(frame({}), stepMode == Mode::Full ? Mode::Capture : Mode::Restore);

            EXPECT_EQ(frame(kInNoFit), Mode::Restore);
            EXPECT_EQ(frame(kInTheRequestedFit), Mode::Full) << "the kept fit is the requested one again";
            EXPECT_EQ(drv.Cache.LastStaticLayerDropCause(kView, kSlot), CascadeCacheDirtyCause::CasterContentChanged);
            EXPECT_EQ(frame({}), Mode::Capture);

            drv.StaticRecords = 1;
            EXPECT_EQ(frame(kInNoFit), Mode::Full);
            ASSERT_FALSE(drv.Cache.KeepsStaticLayer(kView, kSlot)) << "one static record does not pay for a copy";
            EXPECT_FALSE(drv.Cache.StaticCountRequest(kView, kSlot).has_value());
            EXPECT_EQ(frame(kInTheRequestedFit), Mode::Full);
            EXPECT_TRUE(drv.Cache.StaticCountRequest(kView, kSlot).has_value());
        }
}

// A static caster that changes on every second draw leaves no hold that serves a restore after its first draw. When
// the changes stop, the next hold captures as soon as it outlives them.
TEST(CascadeStaticLayer, StaticChangesOnEverySecondDrawCaptureNothingUntilTheyStop)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    for (uint32_t change = 0; change < 32; ++change)
    {
        ++in.StaticCasterEpoch;
        EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full) << "change " << change;
        EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full) << "change " << change;
    }
    ++in.StaticCasterEpoch;
    EXPECT_EQ(drv.FramesUntilCapture(in), 3u);
}

TEST(CascadeStaticLayer, AnUnderDrawDropsTheLayer)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    ASSERT_NE(drv.FramesUntilCapture(in), 0u);
    drv.Cache.MarkUnderDrew(kView, kSlot, DepthUnderDrawKind::MissedDraws);
    EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full) << "the capture may be the pass that dropped draws";
    EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Capture) << "the draw before it had no mark";
}

// A device rebuild resets the cache (ShadowMapRenderFeature::OnDeviceRebuild). The kept layer died with the device,
// so the next frame draws in full, also when the new pooled layer gets the same identity.
TEST(CascadeStaticLayer, ADeviceResetDropsTheLayer)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    ASSERT_NE(drv.FramesUntilCapture(in), 0u);
    ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore);
    drv.Cache.Reset();
    EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full) << "no layer survives a device rebuild";
}

TEST(CascadeStaticLayer, NoCaptureWithoutAStaticLayer)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    in.StaticLayerId = 0;
    EXPECT_EQ(drv.FramesUntilCapture(in, 20), 0u);
}

// Contributor depth commands draw in every frame with the dynamic casters (ContributorDepthCommands). A cascade that
// has them still captures its static casters once and restores them in each later frame.
TEST(CascadeStaticLayer, ACascadeWithContributorCommandsCapturesItsStaticCastersAndRestoresThem)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    in.HasContributorDrawCommands = true;
    ASSERT_NE(drv.FramesUntilCapture(in, 20), 0u);
    for (uint32_t frame = 0; frame < 5; ++frame)
        EXPECT_EQ(drv.Frame(in), StaticCasterLayerMode::Restore)
            << "frame " << frame << ": the contributors draw again, the static casters do not";
}

namespace
{
GameEngine::Engine::Renderer::FeatureCullingContext MakeCascadeTestCullingContext(
    GameEngine::Rendering::RenderGraph::RGFrame& rgFrame,
    GameEngine::Rendering::GPUCullingPipeline& cullPipeline,
    GameEngine::Engine::Renderer::RenderServices& services, uint64_t frameIndex)
{
    GameEngine::Engine::Renderer::FeatureCullingContext cullingContext{};
    cullingContext.Frame = &rgFrame;
    cullingContext.CullingPipeline = &cullPipeline;
    cullingContext.Services = &services;
    cullingContext.Views = &services.Views().GetViews();
    cullingContext.Cameras = &services.Views().GetCameras();
    cullingContext.InstanceCount = 16u;
    cullingContext.FrameIndex = static_cast<uint32_t>(frameIndex);
    return cullingContext;
}

size_t DeclareAndRunSingleCascade(GameEngine::Rendering::RenderGraph::RGFrame& rgFrame,
                                  GameEngine::Engine::Renderer::RenderServices& services,
                                  GameEngine::Engine::Renderer::ShadowMapRenderFeature& feature,
                                  GameEngine::Rendering::IDevice& device,
                                  GameEngine::Rendering::ViewId viewId,
                                  const GameEngine::Mathematics::Vector3& lightDirection,
                                  uint64_t frameIndex, bool execute)
{
    rgFrame.BeginFrame(frameIndex);
    GameEngine::Engine::Renderer::FeatureDeclareContext declareContext =
        services.MakeFeatureDeclareContext(rgFrame, viewId, 1u, feature.GetConfig().Resolution,
                                           lightDirection.v, {});
    declareContext.ViewNeedsCascades = true;
    feature.Declare(rgFrame, services, declareContext);
    const size_t passCount = rgFrame.Graph().PassCount();
    if (execute)
    {
        rgFrame.Execute();
        device.WaitForIdle();
    }
    else
    {
        rgFrame.DiscardRecordedPasses();
    }
    return passCount;
}
} // namespace

// #2526: ShouldSkipCachedCascadeCull returns true only when every conservative
// guard passes and the depth slot's PeekCause is Cached.
TEST(CascadeShadowCache, ShouldSkipCachedCascadeCullHonorsConservativeGuards)
{
    using GameEngine::Engine::Renderer::ShadowMapRenderFeatureTestAccess;
    CacheDriver drv;
    const auto in = BaseInputs();
    constexpr uint32_t kCascade = 1u;
    const uint32_t slot = CascadeShadowCache::kDepthSlotBase + kCascade;

    // Unrendered / settling -> must not skip.
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::None, true, false, true, false));
    drv.Frame(in, true, slot);
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::None, true, false, true, false));
    drv.Frame(in, true, slot);

    // Settled and Cached -> skip allowed.
    EXPECT_TRUE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::None, true, false, true, false));

    // Any disabled/unsafe guard forces culling back on.
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::None, false, false, true, false));
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::None, true, true, true, false));
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::None, true, false, false, false));
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::None, true, false, true, true));
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, in, DepthUnderDrawKind::MissedDraws, true, false, true, false));

    auto dirty = in;
    ++dirty.CasterEpoch;
    EXPECT_FALSE(ShadowMapRenderFeatureTestAccess::ShouldSkipCachedCascadeCull(
        drv.Cache, kView, kCascade, dirty, DepthUnderDrawKind::None, true, false, true, false));
}

// #2526: OnScheduleCulling marks settled cached cascades skipped (for both the
// cascade cull group and draw-stream bucketer) and re-enables them on dirty/under-draw.
TEST(CascadeShadowCache, OnScheduleCullingSkipsCachedCascadesAndReenablesOnDirty)
{
    using namespace GameEngine;
    using namespace GameEngine::Engine::Renderer;
    using namespace GameEngine::Mathematics;

    RenderServices rs;
    const Rendering::CameraId testCam = rs.Views().AllocateCamera("CullSkipCam");

    Rendering::CameraData camData{};
    camData.view = MakeLookAtLH(Vector3{0.0f, 5.0f, -10.0f}, Vector3{0.0f, 0.0f, 0.0f}, Vector3{0.0f, 1.0f, 0.0f});
    camData.viewRel = camData.view;
    camData.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, 0.1f, 500.0f);
    camData.viewProj = camData.proj * camData.view;
    camData.viewProjRel = camData.viewProj;
    SetCameraEye(camData, WorldPosition{0.0, 5.0, -10.0});
    rs.Views().SetCameraData(testCam, camData, Rendering::CameraRanges{0.1f, 500.0f});

    const Rendering::ViewId testView = rs.Views().AllocateView("CullSkipView", testCam);
    const Rendering::ViewDesc* viewDesc = rs.Views().FindViewDesc(testView);
    ASSERT_NE(viewDesc, nullptr);
    const uint64_t worldId = viewDesc->worldId;

    ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.castsShadows = 1;
    sun.directionWS[0] = 0.0f;
    sun.directionWS[1] = -0.8f;
    sun.directionWS[2] = 0.6f;
    rs.SubmitLight(worldId, sun);
    rs.FinalizeWorldLights(worldId);

    ShadowMapRenderFeature feature;
    ShadowMapRenderFeature::DirectionalShadowSettings authored{};
    authored.MaxShadowDistance = 200.0f;
    authored.SplitLambda = 0.75f;
    const CascadeFrameData& fit =
        feature.FitViewCascades(rs, testView, worldId, camData, sun, authored);
    ASSERT_EQ(fit.NumCascades, 4u);

    Rendering::RenderGraph::RGFrame rgFrame(nullptr, nullptr, nullptr, nullptr);
    Rendering::RenderGraph::RGFrame otherFrame(nullptr, nullptr, nullptr, nullptr);
    const Rendering::TextureHandle fakePhysical{42u};
    // Settle cascades 0, 1, 2, 3 against rgFrame (FrameIndex 0 matches default-constructed RGFrame).
    for (uint32_t cascadeIndex = 0; cascadeIndex < fit.NumCascades; ++cascadeIndex)
        ShadowMapRenderFeatureTestAccess::SeedSettledCascade(feature, rs, testView, cascadeIndex, fit,
                                                             fakePhysical, &rgFrame, 0u);

    Rendering::GPUCullingPipeline cullPipe(nullptr, Rendering::GPUCullingConfig{});

    // Consecutive frame on the same RGFrame: all 4 cascades are Cached -> skipped.
    FeatureCullingContext cullingContext{};
    cullingContext.Frame = &rgFrame;
    cullingContext.CullingPipeline = &cullPipe;
    cullingContext.Services = &rs;
    cullingContext.Views = &rs.Views().GetViews();
    cullingContext.Cameras = &rs.Views().GetCameras();
    cullingContext.InstanceCount = 128u;
    cullingContext.FrameIndex = 0u;
    feature.OnScheduleCulling(cullingContext);
    for (uint32_t cascadeIndex = 0; cascadeIndex < 4u; ++cascadeIndex)
        EXPECT_TRUE(feature.IsCascadeCullSkipped(testView, cascadeIndex)) << "cascade " << cascadeIndex;

    // Pending under-draw on cascade 1 wakes only cascade 1 while 0/2/3 stay skipped.
    rs.DepthUnderDraw().Mark(static_cast<uint32_t>(testView),
                             static_cast<uint8_t>(DepthPassType::ShadowCascade), 1u,
                             DepthUnderDrawKind::MissedDraws);
    feature.OnScheduleCulling(cullingContext);
    EXPECT_TRUE(feature.IsCascadeCullSkipped(testView, 0u));
    EXPECT_FALSE(feature.IsCascadeCullSkipped(testView, 1u));
    EXPECT_TRUE(feature.IsCascadeCullSkipped(testView, 2u));
    EXPECT_TRUE(feature.IsCascadeCullSkipped(testView, 3u));
    rs.DepthUnderDraw().Reset();

    // Physical adopted on a different RGFrame (another window) disables skip conservatively.
    ShadowMapRenderFeatureTestAccess::SetAdoptedStamp(feature, testView, &otherFrame, 0u);
    feature.OnScheduleCulling(cullingContext);
    for (uint32_t cascadeIndex = 0; cascadeIndex < 4u; ++cascadeIndex)
        EXPECT_FALSE(feature.IsCascadeCullSkipped(testView, cascadeIndex)) << "cascade " << cascadeIndex;

    // Full view invalidation disables skip immediately.
    ShadowMapRenderFeatureTestAccess::SetAdoptedStamp(feature, testView, &rgFrame, 0u);
    ShadowMapRenderFeatureTestAccess::DropCachedCascades(feature, testView);
    feature.OnScheduleCulling(cullingContext);
    for (uint32_t cascadeIndex = 0; cascadeIndex < 4u; ++cascadeIndex)
        EXPECT_FALSE(feature.IsCascadeCullSkipped(testView, cascadeIndex)) << "cascade " << cascadeIndex;
}

// The sun stands 15 degrees high, and a tower 120 m away toward it is the only object with a row: the ground is a
// terrain. The tower stands outside the box of the nearest cascade's map, which ends about 60 m from the camera. Its
// shadow falls 149 m far, into that cascade.
TEST(CascadeShadowCache, AFarTowerTowardALowSunReachesTheNearestCascade)
{
    using namespace GameEngine;
    using namespace GameEngine::Engine::Renderer;
    using namespace GameEngine::Mathematics;

    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        const Rendering::CameraId camera = rs.Views().AllocateCamera("TowerShadowCam");
        Rendering::CameraData camData{};
        camData.view = MakeLookAtLH(Vector3{0.0f, 2.0f, 0.0f}, Vector3{0.0f, 2.0f, 1.0f}, Vector3{0.0f, 1.0f, 0.0f});
        camData.viewRel = camData.view;
        camData.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, 0.1f, 500.0f);
        camData.viewProj = camData.proj * camData.view;
        camData.viewProjRel = camData.viewProj;
        SetCameraEye(camData, WorldPosition{0.0, 2.0, 0.0});
        rs.Views().SetCameraData(camera, camData, Rendering::CameraRanges{0.1f, 500.0f});
        const Rendering::ViewId view = rs.Views().AllocateView("TowerShadowView", camera);
        const uint64_t worldId = rs.Views().FindViewDesc(view)->worldId;

        ExtractedLight sun{};
        sun.type = Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.directionWS[1] = -0.2588f;
        sun.directionWS[2] = 0.9659f;
        rs.SubmitLight(worldId, sun);
        rs.FinalizeWorldLights(worldId);

        Rendering::GPUScene scene(device);
        ASSERT_TRUE(scene.Initialize(16u, 4u));
        Rendering::GPUInstance tower{};
        tower.boundingCenter = Vector3{0.0f, 20.0f, -120.0f};
        tower.boundingRadius = 20.0f;
        scene.AddInstance(tower);

        ShadowMapRenderFeature feature;
        FeatureCullingContext context{};
        context.Services = &rs;
        context.Views = &rs.Views().GetViews();
        context.Cameras = &rs.Views().GetCameras();
        context.InstanceCount = scene.GetInstanceCount();
        Rendering::GPUCullingPipeline cullPipe(nullptr, Rendering::GPUCullingConfig{});
        context.CullingPipeline = &cullPipe;
        // The pipeline takes a cascade group only between BeginFrame and EndFrame.
        Rendering::RenderGraph::RGFrame frame(nullptr, nullptr, nullptr, nullptr);
        cullPipe.BeginFrame(&frame, &scene);
        // The cull fits the cascades of a view only when the ShadowMap node has fitted them before.
        const CascadeFrameData fit = feature.FitViewCascades(rs, view, worldId, camData, sun, {});
        ASSERT_GT(fit.NumCascades, 1u);
        // The world box of the nearest map reaches less than one half extent past the map's side toward the sun.
        const Vector3 lowestPoint = tower.boundingCenter + fit.LightDirection * tower.boundingRadius;
        const float depth = fit.LightVPRel[0].Transform(Vector4{lowestPoint.x, lowestPoint.y, lowestPoint.z, 1.0f}).z;
        ASSERT_GT((depth - 1.0f) * fit.DepthSpan[0], fit.OrthoHalfExtent[0]) << "the tower is too near for this test";
        feature.OnScheduleCulling(context);

        ASSERT_EQ(cullPipe.GetSubmittedCascadeGroups().size(), 1u) << "each cascade of the view draws no caster";
        const Rendering::CascadeCullingGroup& group = cullPipe.GetSubmittedCascadeGroups()[0];
        ASSERT_GT(group.cascadeCount, 1u);
        const Vector3 center = Rendering::SectorLocalPointRelativeTo(tower.boundingCenter, tower.sectorPacked[0],
                                                                     tower.sectorPacked[1], group.originSector);
        EXPECT_FALSE(Rendering::SphereOutsidePlanes(center, tower.boundingRadius, group.frustumPlanes[0]))
            << "the ground near the camera is lit in the shadow of the tower";
    }
}

// A mid-frame cache miss after OnScheduleCulling skipped a cascade's cull must
// mark MissedDraws and never commit OnRendered on a blank layer.
TEST(CascadeShadowCache, DeclareCascadePassMidFrameMissAfterCullSkipMarksMissedDrawsAndNeverCachesBlank)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    using namespace GameEngine::Engine::Renderer;
    using namespace GameEngine::Mathematics;

    R::DeviceDesc deviceDesc{};
#if defined(__APPLE__)
    deviceDesc.preferredAPI = R::GraphicsAPI::Metal;
#else
    deviceDesc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    deviceDesc.enableDebugLayer = false;
    deviceDesc.enableDynamicRendering = true;
    auto device = CreateTestDevice(deviceDesc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";

    {
        RenderServices services;
        ASSERT_TRUE(services.Initialize(device.get()));
        const R::CameraId testCamera = services.Views().AllocateCamera("MidFrameMissCam");

        R::CameraData cameraData{};
        cameraData.view = MakeLookAtLH(Vector3{0.0f, 5.0f, -10.0f}, Vector3{0.0f, 0.0f, 0.0f},
                                       Vector3{0.0f, 1.0f, 0.0f});
        cameraData.viewRel = cameraData.view;
        cameraData.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, 0.1f, 500.0f);
        cameraData.viewProj = cameraData.proj * cameraData.view;
        cameraData.viewProjRel = cameraData.viewProj;
        SetCameraEye(cameraData, WorldPosition{0.0, 5.0, -10.0});
        services.Views().SetCameraData(testCamera, cameraData, R::CameraRanges{0.1f, 500.0f});

        const R::ViewId testView = services.Views().AllocateView("MidFrameMissView", testCamera);
        const R::ViewDesc* viewDesc = services.Views().FindViewDesc(testView);
        ASSERT_NE(viewDesc, nullptr);
        const uint64_t worldId = viewDesc->worldId;

        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.directionWS[0] = 0.0f;
        sun.directionWS[1] = -0.8f;
        sun.directionWS[2] = 0.6f;
        services.SubmitLight(worldId, sun);
        services.FinalizeWorldLights(worldId);

        auto& feature = services.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig shadowConfig{};
        shadowConfig.NumCascades = 1u;
        shadowConfig.Resolution = 128u;
        ASSERT_TRUE(feature.Initialize(device.get(), shadowConfig));
        ShadowMapRenderFeature::DirectionalShadowSettings authored{};
        authored.MaxShadowDistance = 100.0f;
        authored.SplitLambda = 0.75f;
        feature.FitViewCascades(services, testView, worldId, cameraData, sun, authored);

        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame rgFrame(device.get(), &persistent, &transient, &ring);
        R::GPUCullingPipeline cullPipeline(nullptr, R::GPUCullingConfig{});

        const Vector3 lightDirection{0.0f, -0.8f, 0.6f};

        // Frames 1-2: settle cascade 0 on its persistent pooled physical.
        ASSERT_GE(DeclareAndRunSingleCascade(rgFrame, services, feature, *device, testView,
                                             lightDirection, 1u, true),
                  1u);
        ASSERT_GE(DeclareAndRunSingleCascade(rgFrame, services, feature, *device, testView,
                                             lightDirection, 2u, true),
                  1u);

        // Frame 3 (retained physical valid): cull skips, then an unbounded caster change arrives mid-frame.
        rgFrame.BeginFrame(3u);
        feature.OnScheduleCulling(MakeCascadeTestCullingContext(rgFrame, cullPipeline, services, 3u));
        ASSERT_TRUE(feature.IsCascadeCullSkipped(testView, 0u));

        services.NotifyShadowCasterContentChanged(worldId, {}, ShadowCasterChangeScope::Unbounded);
        FeatureDeclareContext retainedMissContext = services.MakeFeatureDeclareContext(
            rgFrame, testView, 1u, feature.GetConfig().Resolution, lightDirection.v, {});
        retainedMissContext.ViewNeedsCascades = true;
        feature.Declare(rgFrame, services, retainedMissContext);
        EXPECT_EQ(rgFrame.Graph().PassCount(), 0u)
            << "retained layer must stay intact instead of clearing on a skipped cull";
        EXPECT_EQ(services.DepthUnderDraw().Peek(static_cast<uint32_t>(testView),
                                                 static_cast<uint8_t>(DepthPassType::ShadowCascade), 0u),
                  DepthUnderDrawKind::MissedDraws);
        rgFrame.DiscardRecordedPasses();

        // Frame 4: MissedDraws forces OnScheduleCulling to re-cull; re-settle across frames 4-5.
        rgFrame.BeginFrame(4u);
        feature.OnScheduleCulling(MakeCascadeTestCullingContext(rgFrame, cullPipeline, services, 4u));
        EXPECT_FALSE(feature.IsCascadeCullSkipped(testView, 0u));
        rgFrame.DiscardRecordedPasses();
        ASSERT_GE(DeclareAndRunSingleCascade(rgFrame, services, feature, *device, testView,
                                             lightDirection, 4u, true),
                  1u);
        DeclareAndRunSingleCascade(rgFrame, services, feature, *device, testView,
                                   lightDirection, 5u, true);

        // Frame 6 (fresh physical): cull skips, then resolution changes mid-frame forcing a fresh texture.
        rgFrame.BeginFrame(6u);
        feature.OnScheduleCulling(MakeCascadeTestCullingContext(rgFrame, cullPipeline, services, 6u));
        ASSERT_TRUE(feature.IsCascadeCullSkipped(testView, 0u));

        feature.SetResolution(256u);
        FeatureDeclareContext freshMissContext = services.MakeFeatureDeclareContext(
            rgFrame, testView, 1u, feature.GetConfig().Resolution, lightDirection.v, {});
        freshMissContext.ViewNeedsCascades = true;
        feature.Declare(rgFrame, services, freshMissContext);
        EXPECT_EQ(services.DepthUnderDraw().Peek(static_cast<uint32_t>(testView),
                                                 static_cast<uint8_t>(DepthPassType::ShadowCascade), 0u),
                  DepthUnderDrawKind::MissedDraws);
        rgFrame.Execute();
        device->WaitForIdle();

        // Frame 7: MissedDraws forces re-cull and the blank fresh layer was never cached.
        rgFrame.BeginFrame(7u);
        feature.OnScheduleCulling(MakeCascadeTestCullingContext(rgFrame, cullPipeline, services, 7u));
        EXPECT_FALSE(feature.IsCascadeCullSkipped(testView, 0u));
        FeatureDeclareContext healContext = services.MakeFeatureDeclareContext(
            rgFrame, testView, 1u, feature.GetConfig().Resolution, lightDirection.v, {});
        healContext.ViewNeedsCascades = true;
        feature.Declare(rgFrame, services, healContext);
        EXPECT_GE(rgFrame.Graph().PassCount(), 1u);
        rgFrame.DiscardRecordedPasses();

        services.Shutdown();
    }
    device->Shutdown();
}

namespace
{
// One view of a device-backed cascade test: what each frame fits and declares.
struct MeasuredCascadeView
{
    GameEngine::Rendering::RenderGraph::RGFrame& Frame;
    GameEngine::Engine::Renderer::RenderServices& Services;
    GameEngine::Engine::Renderer::ShadowMapRenderFeature& Feature;
    GameEngine::Rendering::IDevice& Device;
    GameEngine::Rendering::ViewId View;
    uint64_t WorldId = 0;
    GameEngine::Rendering::CameraData Camera{};
    GameEngine::Engine::Renderer::ExtractedLight Sun{};
    GameEngine::Engine::Renderer::ShadowMapRenderFeature::DirectionalShadowSettings Authored{};
    uint32_t Cascades = 0;
};

// What one frame fitted and drew, and the static layer it imported.
struct MeasuredCascadeFrame
{
    uint32_t FitCascades = 0;
    uint32_t DrawnCascades = 0;
    uint32_t StaticLayerLayers = 0;
    GameEngine::Rendering::TextureHandle StaticLayerPhysical{};
    // The soft shadow filter's min/max pyramid that the declare imported; invalid when it built none.
    GameEngine::Rendering::TextureHandle PyramidPhysical{};
    // Heap allocations on this thread in the fit and the feature's declare.
    uint64_t FitAndDeclareAllocations = 0;
};

// The physical texture of the min/max pyramid that `frame` imported, or an invalid handle.
GameEngine::Rendering::TextureHandle ImportedPyramid(const GameEngine::Rendering::RenderGraph::RGFrame& frame)
{
    namespace RG = GameEngine::Rendering::RenderGraph;
    for (size_t resource = 0; resource < frame.Graph().ResourceCount(); ++resource)
    {
        const auto id = static_cast<RG::RGResourceId>(resource);
        const char* name = frame.Graph().ResourceName(id);
        if (name != nullptr && std::string_view(name).starts_with("ShadowMinMaxPyramid.View"))
            return frame.PhysicalTexture(RG::RGTexture{id});
    }
    return {};
}

// Runs one frame whose depth measurement puts the nearest surface at `nearDepth`: the fit, the cascade declares and
// their execution.
MeasuredCascadeFrame RunMeasuredCascadeFrame(MeasuredCascadeView& view, uint64_t frameIndex, float nearDepth,
                                             float farDepth)
{
    namespace RGQuery = GameEngine::Testing::RGQuery;
    using GameEngine::Engine::Renderer::FeatureDeclareContext;
    using GameEngine::Engine::Renderer::ShadowMapRenderFeature;
    using GameEngine::Engine::Renderer::ShadowMapRenderFeatureTestAccess;
    MeasuredCascadeFrame result;
    view.Feature.UpdateSDSMBounds(view.View, nearDepth, farDepth);
    view.Frame.BeginFrame(frameIndex);
    {
        const GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
        result.FitCascades =
            view.Feature.FitViewCascades(view.Services, view.View, view.WorldId, view.Camera, view.Sun, view.Authored)
                .NumCascades;
        FeatureDeclareContext declareContext = view.Services.MakeFeatureDeclareContext(
            view.Frame, view.View, view.Cascades, view.Feature.GetConfig().Resolution, view.Sun.directionWS, {});
        declareContext.ViewNeedsCascades = true;
        view.Feature.Declare(view.Frame, view.Services, declareContext);
        result.FitAndDeclareAllocations = allocations.Count();
    }
    for (uint32_t c = 0; c < view.Cascades; ++c)
    {
        const std::string name = "Cascade" + std::to_string(c);
        result.DrawnCascades += RGQuery::CountDeclared(view.Frame.Graph(), RGQuery::Subtree{name}) != 0u ? 1u : 0u;
    }
    const ShadowMapRenderFeature::StaticCasterLayerRG layer =
        ShadowMapRenderFeatureTestAccess::StaticCasterLayer(view.Feature, view.Frame, view.View);
    if (layer.Texture.IsValid())
    {
        result.StaticLayerLayers = view.Frame.Graph().ResourceDesc(layer.Texture.Id).ArrayLayers;
        result.StaticLayerPhysical = view.Frame.PhysicalTexture(layer.Texture);
    }
    result.PyramidPhysical = ImportedPyramid(view.Frame);
    view.Frame.Execute();
    view.Device.WaitForIdle();
    return result;
}
} // namespace

// A view whose nearest surface leaves the shadow distance draws one cascade. In the first frame that a surface is
// measured inside the distance again, every cascade draws: none is deferred and none is skipped as cached. The kept
// static layer and the soft shadow pyramid keep their textures through both changes. In a warm view under the default
// filter, neither change makes a heap allocation that a frame with no change does not make.
TEST(CascadeShadowCache, AViewThatComesBackInsideTheShadowDistanceDrawsEveryCascadeInItsFirstFrame)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    using namespace GameEngine::Engine::Renderer;
    using namespace GameEngine::Mathematics;

    R::DeviceDesc deviceDesc{};
#if defined(__APPLE__)
    deviceDesc.preferredAPI = R::GraphicsAPI::Metal;
#else
    deviceDesc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    deviceDesc.enableDebugLayer = false;
    deviceDesc.enableDynamicRendering = true;
    auto device = CreateTestDevice(deviceDesc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";
    if (!ShadowMapRenderFeature::SupportsSdsm(device.get()))
        GTEST_SKIP() << "The device prefers stable shadow filtering, so no view measures its depth bounds";

    {
        RenderServices services;
        ASSERT_TRUE(services.Initialize(device.get()));
        const R::CameraId testCamera = services.Views().AllocateCamera("ComeBackCam");
        R::CameraData cameraData{};
        cameraData.view = MakeLookAtLH(Vector3{0.0f, 5.0f, -10.0f}, Vector3{0.0f, 0.0f, 0.0f},
                                       Vector3{0.0f, 1.0f, 0.0f});
        cameraData.viewRel = cameraData.view;
        cameraData.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, 0.1f, 500.0f);
        cameraData.viewProj = cameraData.proj * cameraData.view;
        cameraData.viewProjRel = cameraData.viewProj;
        SetCameraEye(cameraData, WorldPosition{0.0, 5.0, -10.0});
        services.Views().SetCameraData(testCamera, cameraData, R::CameraRanges{0.1f, 500.0f});
        const R::ViewId testView = services.Views().AllocateView("ComeBackView", testCamera);
        const R::ViewDesc* viewDesc = services.Views().FindViewDesc(testView);
        ASSERT_NE(viewDesc, nullptr);
        const uint64_t worldId = viewDesc->worldId;

        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.directionWS[0] = 0.0f;
        sun.directionWS[1] = -0.8f;
        sun.directionWS[2] = 0.6f;
        services.SubmitLight(worldId, sun);
        services.FinalizeWorldLights(worldId);

        auto& feature = services.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig shadowConfig{};
        shadowConfig.NumCascades = 4u;
        shadowConfig.Resolution = 128u;
        ASSERT_TRUE(feature.Initialize(device.get(), shadowConfig));
        ShadowMapRenderFeature::DirectionalShadowSettings authored{};
        authored.MaxShadowDistance = 100.0f;
        authored.SplitLambda = 0.75f;

        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame rgFrame(device.get(), &persistent, &transient, &ring);
        MeasuredCascadeView view{rgFrame, services, feature, *device, testView, worldId, cameraData, sun, authored,
                                 shadowConfig.NumCascades};

        // Frames 1-3: the nearest surface 2 m away. The cascades draw and settle.
        MeasuredCascadeFrame inside;
        for (uint64_t frameIndex = 1; frameIndex <= 3; ++frameIndex)
        {
            inside = RunMeasuredCascadeFrame(view, frameIndex, 2.0f, 60.0f);
            ASSERT_EQ(inside.FitCascades, 4u);
        }

        // Frame 4: the nearest surface 300 m away, past the 100 m shadow distance.
        const MeasuredCascadeFrame past = RunMeasuredCascadeFrame(view, 4u, 300.0f, 400.0f);
        EXPECT_EQ(past.FitCascades, 1u);
        EXPECT_EQ(past.DrawnCascades, 1u);

        // Frame 5: a surface inside the distance again.
        const MeasuredCascadeFrame back = RunMeasuredCascadeFrame(view, 5u, 2.0f, 60.0f);
        EXPECT_EQ(back.FitCascades, 4u);
        EXPECT_EQ(back.DrawnCascades, 4u) << "a cascade did not draw in the first frame back inside the distance";

        if (feature.KeepsStaticCasterLayers())
        {
            ASSERT_TRUE(inside.StaticLayerPhysical.IsValid());
            for (const MeasuredCascadeFrame* frame : {&past, &back})
            {
                EXPECT_EQ(frame->StaticLayerLayers, shadowConfig.NumCascades);
                EXPECT_EQ(frame->StaticLayerPhysical, inside.StaticLayerPhysical) << "the static layer was allocated again";
            }
        }

        // Frames 6-9, in the warm view under the default filter: two frames with no count change, then the view leaves
        // and comes back again. The changes reset the retained content in place and keep the soft shadow pyramid's
        // texture, so they allocate no more than a frame with no change.
        ASSERT_EQ(feature.GetFilterQuality(), ShadowFilterQuality::PCSS);
        RunMeasuredCascadeFrame(view, 6u, 2.0f, 60.0f);
        const MeasuredCascadeFrame warm = RunMeasuredCascadeFrame(view, 7u, 2.0f, 60.0f);
        const MeasuredCascadeFrame pastAgain = RunMeasuredCascadeFrame(view, 8u, 300.0f, 400.0f);
        const MeasuredCascadeFrame backAgain = RunMeasuredCascadeFrame(view, 9u, 2.0f, 60.0f);
        ASSERT_EQ(pastAgain.FitCascades, 1u);
        ASSERT_EQ(backAgain.FitCascades, 4u);
        EXPECT_EQ(pastAgain.FitAndDeclareAllocations, warm.FitAndDeclareAllocations)
            << "the change from four cascades to one allocates";
        EXPECT_EQ(backAgain.FitAndDeclareAllocations, warm.FitAndDeclareAllocations)
            << "the change from one cascade to four allocates";
        if (services.Textures().IsBindlessEnabled())
        {
            ASSERT_TRUE(inside.PyramidPhysical.IsValid()) << "the default filter built no pyramid";
            for (const MeasuredCascadeFrame* frame : {&past, &back, &pastAgain, &backAgain})
                EXPECT_EQ(frame->PyramidPhysical, inside.PyramidPhysical) << "the pyramid was allocated again";
        }

        services.Shutdown();
    }
    device->Shutdown();
}

namespace
{
GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint MakeOneCascadeShadowBlueprint()
{
    using GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint;
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "ShadowResTest";
    RenderPipelineBlueprint::Pass pass;
    pass.id = "CSM";
    pass.type = "ShadowMap";
    pass.enabled = true;
    pass.perView = true;
    pass.passJson = R"({"id":"CSM","type":"ShadowMap","cascades":1,"buffer":"ShadowData"})";
    blueprint.passes.push_back(std::move(pass));
    return blueprint;
}
} // namespace

// A change of the project's sun shadow map size disables cascade cull skip on that exact frame, so casters draw
// without an empty frame.
TEST(CascadeShadowCache, ProjectResolutionChangeDisablesCullSkipAndCommitsCascade)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    namespace Pipeline = GameEngine::Engine::Renderer::Pipeline;
    using namespace GameEngine::Engine::Renderer;
    using namespace GameEngine::Mathematics;

    R::DeviceDesc deviceDesc{};
#if defined(__APPLE__)
    deviceDesc.preferredAPI = R::GraphicsAPI::Metal;
#else
    deviceDesc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    deviceDesc.enableDebugLayer = false;
    deviceDesc.enableDynamicRendering = true;
    auto device = CreateTestDevice(deviceDesc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";

    {
        RenderServices services;
        ASSERT_TRUE(services.Initialize(device.get()));
        const R::CameraId testCamera = services.Views().AllocateCamera("ResChangeCam");

        R::CameraData cameraData{};
        cameraData.view = MakeLookAtLH(Vector3{0.0f, 5.0f, -10.0f}, Vector3{0.0f, 0.0f, 0.0f},
                                       Vector3{0.0f, 1.0f, 0.0f});
        cameraData.viewRel = cameraData.view;
        cameraData.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, 0.1f, 500.0f);
        cameraData.viewProj = cameraData.proj * cameraData.view;
        cameraData.viewProjRel = cameraData.viewProj;
        SetCameraEye(cameraData, WorldPosition{0.0, 5.0, -10.0});
        services.Views().SetCameraData(testCamera, cameraData, R::CameraRanges{0.1f, 500.0f});

        const R::ViewId testView = services.Views().AllocateView("ResChangeView", testCamera);
        services.Views().SetViewRenderLayerMask(testView, R::RenderLayerMask::Default());
        const R::ViewDesc* viewDesc = services.Views().FindViewDesc(testView);
        ASSERT_NE(viewDesc, nullptr);
        const uint64_t worldId = viewDesc->worldId;

        GameEngine::Mesh mesh{};
        mesh.Name = "ResChangeTri";
        GameEngine::Vertex v0{}, v1{}, v2{};
        v0.Position[1] = 1.0f;
        v1.Position[0] = -1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = 1.0f;
        v2.Position[1] = -1.0f;
        v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
        mesh.Vertices = {v0, v1, v2};
        mesh.Indices = {0, 1, 2};
        const auto meshHandle =
            services.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0}, mesh, false);

        Material material = Material::TestFactory::Create(GameEngine::GUID::Generate(), "ResChangeMat", 32u);
        Material::TestFactory::SetGraphicsPipelineId(material, R::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(material, 1u);

        services.BeginWorldDrawFrame();
        WorldSubmissionRecord submission{};
        submission.viewId = testView;
        submission.meshHandle = meshHandle;
        submission.material = &material;
        submission.renderLayerMask = R::RenderLayerMask::Default();
        submission.flags = kSubmissionFlagCastShadows;
        services.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&submission, 1u));
        services.BuildWorldBatchKeys();

        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.castsLight = 1;
        sun.directionWS[0] = 0.0f;
        sun.directionWS[1] = -0.8f;
        sun.directionWS[2] = 0.6f;
        sun.cascadeCount = 1;
        services.SubmitLight(worldId, sun);
        services.FinalizeWorldLights(worldId);

        Pipeline::RenderPipelineNodeRegistry registry;
        ASSERT_TRUE(registry.Register(
            "ShadowMap", [] { return std::make_unique<Pipeline::Nodes::ShadowMapNode>(); }, true));
        Pipeline::RenderPipelineInstance instance(services, registry);
        instance.SetBlueprint(MakeOneCascadeShadowBlueprint());
        // A size below the project's steps keeps the cascade small. Set after SetBlueprint: a blueprint set on an
        // existing feature forces a cull on the next OnScheduleCulling, which this test first calls on frame 3.
        services.EnsureFeature<ShadowMapRenderFeature>().SetResolution(128u);

        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame rgFrame(device.get(), &persistent, &transient, &ring);
        R::GPUCullingPipeline cullPipeline(nullptr, R::GPUCullingConfig{});

        Pipeline::ViewTargetsRG viewTargets{};
        viewTargets.View = testView;
        const std::span<const Pipeline::ViewTargetsRG> targetsSpan(&viewTargets, 1u);
        const auto& views = services.Views().GetViews();
        const std::span<const R::ViewDesc> viewsSpan(views.data(), views.size());

        // Settle cascade 0 at 128x128 across frames 1-2.
        for (uint64_t frameIndex = 1u; frameIndex <= 2u; ++frameIndex)
        {
            rgFrame.BeginFrame(frameIndex);
            instance.Declare(rgFrame, targetsSpan, viewsSpan);
            rgFrame.Execute();
            device->WaitForIdle();
        }
        auto* feature = services.GetFeature<ShadowMapRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_EQ(feature->GetConfig().Resolution, 128u);

        // Frame 3 (steady): cascade 0 skips culling.
        rgFrame.BeginFrame(3u);
        feature->OnScheduleCulling(MakeCascadeTestCullingContext(rgFrame, cullPipeline, services, 3u));
        ASSERT_TRUE(feature->IsCascadeCullSkipped(testView, 0u));
        instance.Declare(rgFrame, targetsSpan, viewsSpan);
        rgFrame.DiscardRecordedPasses();

        GameEngine::Rendering::DirectionalShadowProjectSettings projectSettings;
        projectSettings.Resolution = 1024u;
        projectSettings.ApplyTo(services);
        rgFrame.BeginFrame(4u);
        feature->OnScheduleCulling(MakeCascadeTestCullingContext(rgFrame, cullPipeline, services, 4u));
        EXPECT_FALSE(feature->IsCascadeCullSkipped(testView, 0u))
            << "a project shadow map size change must disable cull skip on that exact frame";
        instance.Declare(rgFrame, targetsSpan, viewsSpan);
        EXPECT_EQ(feature->GetConfig().Resolution, 1024u);
        EXPECT_GE(rgFrame.Graph().PassCount(), 1u);
        EXPECT_EQ(services.DepthUnderDraw().Peek(static_cast<uint32_t>(testView),
                                                 static_cast<uint8_t>(DepthPassType::ShadowCascade), 0u),
                  DepthUnderDrawKind::None);
        rgFrame.DiscardRecordedPasses();

        services.Shutdown();
    }
    device->Shutdown();
}
