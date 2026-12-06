// CascadeShadowCacheTests — the static-scene cascade shadow cache's
// invalidation state machine (GE_SHADOW_STATIC_CACHE lane). Pure CPU: no
// device, no RenderServices. Covers the settle rule (one-frame cull lag with
// frame-stamp gap detection), every dirty cause in priority order, the
// exec→declare under-draw feedback, contributor pin + disappearance, the
// disabled-measurement mode, and the physical-lifetime invalidation hooks.
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/CascadeCacheLogFormat.h"
#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Mathematics/Matrix4x4.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using GameEngine::Engine::Renderer::CascadeCacheDirtyCause;
using GameEngine::Engine::Renderer::CascadeRenderInputs;
using GameEngine::Engine::Renderer::CascadeShadowCache;
using GameEngine::Engine::Renderer::DepthUnderDrawKind;
using GameEngine::Engine::Renderer::ShadowCasterChangeSet;
using GameEngine::Engine::Renderer::ShadowCasterChangeScope;
using GameEngine::Engine::Renderer::ShadowCasterChangeSphere;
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
// declare site's fit-freeze wiring (includeCameraInSettle).
struct CacheDriver
{
    CascadeShadowCache Cache;
    uint64_t Stamp = 0;
    bool CameraInSettle = false;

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
            Cache.OnRendered(kView, slot, in);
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
    // Reviewer scenario (cascade count 4→2→4): slots 2/3 stop being evaluated,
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

uint64_t Track(CacheDriver& drv, CascadeRenderInputs& in, const ShadowCasterChangeSet& changes,
                uint32_t slot = kSlot)
{
    const CascadeShadowCache::CasterEpochs epochs = drv.Cache.TrackCasterChanges(
        kView, slot, in.WorldId, changes, in.LightVP,
        in.Resolution);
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
using GameEngine::Engine::Renderer::ShadowCasterClass;

ShadowCasterChangeSphere DynamicSphere(float x, float radius)
{
    ShadowCasterChangeSphere sphere{{x, 0.0f, 0.0f}, radius};
    sphere.Class = ShadowCasterClass::Dynamic;
    return sphere;
}

// Tracks the way the declare site does, filling all three epochs.
void TrackAll(CacheDriver& drv, CascadeRenderInputs& in, const ShadowCasterChangeSet& changes)
{
    const CascadeShadowCache::CasterEpochs epochs =
        drv.Cache.TrackCasterChanges(kView, kSlot, in.WorldId, changes,
                                     in.LightVP, in.Resolution);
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

    std::optional<StaticCasterLayerMode> Frame(const CascadeRenderInputs& in)
    {
        ++Stamp;
        if (Cache.Evaluate(kView, kSlot, Stamp, in, /*enabled=*/true, /*includeCameraInSettle=*/false).Skip)
            return std::nullopt;
        const StaticCasterLayerMode mode =
            Cache.EvaluateStaticLayer(kView, kSlot, Stamp, in, /*captureAllowed=*/true);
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

TEST(ShadowCasterChanges, DynamicOverflowKeepsTheStaticSpheres)
{
    ShadowCasterChanges changes;
    std::vector<ShadowCasterChangeSphere> spheres(129, DynamicSphere(0.0f, 1.0f));
    spheres.push_back(ShadowCasterChangeSphere{{5.0f, 0.0f, 0.0f}, 1.0f});
    changes.Add(kCasterWorld, spheres, kBounded);
    const ShadowCasterChangeSet set = changes.ReadChanges(kCasterWorld);
    EXPECT_TRUE(set.Unbounded) << "point lights and the tint array refresh on either overflow";
    EXPECT_FALSE(set.StaticUnbounded());
    ASSERT_EQ(set.Spheres.size(), 1u);
    EXPECT_EQ(set.Spheres[0].Class, ShadowCasterClass::Static);
}

TEST(ShadowCasterChanges, StaticOverflowIsUnboundedForEveryConsumer)
{
    ShadowCasterChanges changes;
    const std::vector<ShadowCasterChangeSphere> spheres(129, ShadowCasterChangeSphere{{0.0f, 0.0f, 0.0f}, 1.0f});
    changes.Add(kCasterWorld, spheres, kBounded);
    const ShadowCasterChangeSet set = changes.ReadChanges(kCasterWorld);
    EXPECT_TRUE(set.Unbounded);
    EXPECT_TRUE(set.StaticUnbounded());
    EXPECT_TRUE(set.Spheres.empty());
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
    const std::array<std::pair<const char*, Mutation>, 8> dropping{{
        {"static epoch", [](CascadeRenderInputs& in) { ++in.StaticCasterEpoch; }},
        {"fit", [](CascadeRenderInputs& in) { in.LightVP.Data()[12] += 1.0f; }},
        {"footprint", [](CascadeRenderInputs& in) { in.CasterFootprint.x -= 1.0f; }},
        {"lod camera", [](CascadeRenderInputs& in) { in.CameraViewProj.Data()[0] += 1.0f; }},
        {"lod bias", [](CascadeRenderInputs& in) { in.ShadowLODBias += 1.0f; }},
        {"world", [](CascadeRenderInputs& in) { ++in.WorldId; }},
        {"static layer", [](CascadeRenderInputs& in) { ++in.StaticLayerId; }},
        {"sector", [](CascadeRenderInputs& in) { ++in.RenderOriginSector.x; }},
    }};
    for (const auto& [name, mutate] : dropping)
    {
        KeptLayerDriver drv;
        auto in = KeptInputs();
        ASSERT_NE(drv.FramesUntilCapture(in), 0u);
        ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore);
        mutate(in);
        EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full) << name;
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
            if (cache.EvaluateStaticLayer(kView, slots[i], stamp, in[i], true) == StaticCasterLayerMode::Capture)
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

// Each cascade keeps its own layer: a refit of one cascade, or a static change over its footprint only, drops that
// cascade's layer, and the other cascade restores.
TEST(CascadeStaticLayer, ARefitOrAStaticChangeOfOneCascadeDropsOnlyItsLayer)
{
    using Mode = StaticCasterLayerMode;
    CascadeShadowCache cache;
    std::array<CascadeRenderInputs, 2> in{KeptInputs(), KeptInputs()};
    in[1].LightVP.Data()[0] = 7.0f;
    const std::array<uint32_t, 2> slots{kSlot, kSlot + 1};
    const std::array<std::array<Mode, 2>, 7> expected{{{Mode::Full, Mode::Full},
                                                       {Mode::Full, Mode::Full},
                                                       {Mode::Capture, Mode::Full},
                                                       {Mode::Restore, Mode::Capture},
                                                       {Mode::Restore, Mode::Restore},
                                                       {Mode::Full, Mode::Restore},
                                                       {Mode::Full, Mode::Full}}};
    for (uint64_t stamp = 1; stamp <= expected.size(); ++stamp)
    {
        if (stamp == 6)
            in[0].LightVP.Data()[5] += 1.0f; // cascade 0 refits
        if (stamp == 7)
            ++in[1].StaticCasterEpoch; // a static caster changes over cascade 1's footprint only
        for (size_t i = 0; i < slots.size(); ++i)
        {
            ++in[i].CasterEpoch;
            ASSERT_FALSE(cache.Evaluate(kView, slots[i], stamp, in[i], true, false).Skip);
            const Mode mode = cache.EvaluateStaticLayer(kView, slots[i], stamp, in[i], true);
            EXPECT_EQ(mode, expected[stamp - 1][i]) << "frame " << stamp << " cascade " << i;
            if (mode == Mode::Capture)
                cache.OnStaticLayerCaptured(kView, slots[i], in[i]);
            cache.OnRendered(kView, slots[i], in[i]);
        }
    }
    EXPECT_EQ(cache.LastStaticLayerDropCause(kView, slots[0]), CascadeCacheDirtyCause::CascadeFitChanged);
    EXPECT_EQ(cache.LastStaticLayerDropCause(kView, slots[1]), CascadeCacheDirtyCause::CasterContentChanged);
}

TEST(CascadeStaticLayer, AShortLivedCaptureDoublesTheDelayUpToTheCapAndALastingOneResetsIt)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    ASSERT_EQ(drv.FramesUntilCapture(in), 3u) << "first render, settle frame, capture";
    for (const uint32_t delay : {2u, 4u, 8u, 16u, 32u, 64u, 64u})
    {
        ++in.StaticCasterEpoch;
        EXPECT_EQ(drv.FramesUntilCapture(in), delay + 1u) << "delay " << delay;
    }
    for (uint32_t i = 0; i < CascadeShadowCache::kMaxCaptureDelay; ++i)
        ASSERT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Restore);
    ++in.StaticCasterEpoch;
    EXPECT_EQ(drv.FramesUntilCapture(in), 2u) << "a capture used for its whole delay resets the delay";
}

TEST(CascadeStaticLayer, AnUnderDrawDropsTheLayer)
{
    KeptLayerDriver drv;
    auto in = KeptInputs();
    ASSERT_NE(drv.FramesUntilCapture(in), 0u);
    drv.Cache.MarkUnderDrew(kView, kSlot, DepthUnderDrawKind::MissedDraws);
    EXPECT_EQ(drv.MovingFrame(in), StaticCasterLayerMode::Full) << "the capture may be the pass that dropped draws";
}

TEST(CascadeStaticLayer, NoCaptureWithoutAStaticLayerOrWithContributorCommands)
{
    {
        KeptLayerDriver drv;
        auto in = KeptInputs();
        in.StaticLayerId = 0;
        EXPECT_EQ(drv.FramesUntilCapture(in, 20), 0u);
    }
    {
        KeptLayerDriver drv;
        auto in = KeptInputs();
        in.HasContributorDrawCommands = true;
        EXPECT_EQ(drv.FramesUntilCapture(in, 20), 0u) << "contributor commands are not in either range";
    }
}
