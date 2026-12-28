// Headless tests for the point-shadow atlas planner (arc slice M1). Three
// concerns, all exercised without a device or RenderServices:
//   1. Tier hysteresis — a boundary-hovering light does NOT re-tier; a decisive
//      coverage crossing does; a cooldown freezes the tier after a change.
//   2. Slot allocation / eviction — the budget caps admission; a light that
//      leaves the candidate set frees its slot and re-admits fresh; an incumbent
//      is only evicted by a challenger that out-covers it by the hysteresis
//      factor; slot indices are sticky across frames.
//   3. Tile-local sampling math — the pure tile→atlas UV helpers that mirror the
//      receiver GLSL (resolution/scale/clamp), so the §4.5 math is pinned here.

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/PointShadowAtlasPlanner.h"
#include "Engine/Rendering/ShadowCasterChangeStage.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <span>
#include <vector>

namespace
{
using GameEngine::Engine::Renderer::kMaxPointShadowSlots;
using GameEngine::Engine::Renderer::kPointAtlasTileResolution;
using GameEngine::Engine::Renderer::PointShadowAtlasLayerCount;
using GameEngine::Engine::Renderer::PointShadowAtlasPlanner;
using GameEngine::Engine::Renderer::PointShadowDirtyCause;
using GameEngine::Engine::Renderer::PointShadowLodKey;
using GameEngine::Engine::Renderer::PointShadowSlotFaceLayer;
using GameEngine::Engine::Renderer::PointShadowTileScale;
using GameEngine::Engine::Renderer::PointShadowTileToAtlasUV;
using GameEngine::Engine::Renderer::ResolvePointShadowTileResolution;

using Candidate = PointShadowAtlasPlanner::Candidate;
using CacheInputs = PointShadowAtlasPlanner::CacheInputs;
using PlanResult = PointShadowAtlasPlanner::PlanResult;
using SlotAssignment = PointShadowAtlasPlanner::SlotAssignment;

constexpr uint32_t kTierLow = 1u;
constexpr uint32_t kTierMedium = 2u;
constexpr uint32_t kTierHigh = 3u;

Candidate MakeCandidate(uint64_t sortId, float coveragePx, uint32_t explicitTier = 0u,
                        uint32_t inheritRes = 1024u, uint32_t clusterIndex = 0u,
                        uint64_t contentHash = 0u)
{
    Candidate c{};
    c.SortId = sortId;
    c.ClusterIndex = clusterIndex == 0u ? static_cast<uint32_t>(sortId) : clusterIndex;
    c.CoverageRadiusPx = coveragePx;
    c.ExplicitTier = explicitTier;
    c.InheritResolution = inheritRes;
    c.ContentHash = contentHash;
    return c;
}

// L1a caching input with sensible defaults for the dirty-trigger tests.
CacheInputs Cache(uint64_t epoch, bool enabled = true,
                  uint32_t refreshBudget = kMaxPointShadowSlots)
{
    CacheInputs c{};
    c.CasterEpoch = epoch;
    c.RefreshBudget = refreshBudget;
    c.Enabled = enabled;
    return c;
}

// ViewLODParams::forceLod "auto-select by screen coverage".
constexpr uint32_t kLodAuto = 0xFFFFFFFFu;
// A representative in-use key: every field away from its default, so a test that
// moves ONE field is not also crossing a default boundary.
constexpr float kLodBudgetPx = 10.0f;
constexpr float kLodSkinnedScale = 0.75f;

PointShadowLodKey LodKey(float bias = 0.0f, uint32_t forceLevel = kLodAuto,
                         uint32_t selectionMode = 1u, float errorBudgetPx = kLodBudgetPx,
                         float skinnedBudgetScale = kLodSkinnedScale)
{
    PointShadowLodKey k{};
    k.Bias = bias;
    k.ForceLevel = forceLevel;
    k.SelectionMode = selectionMode;
    k.ErrorBudgetPx = errorBudgetPx;
    k.SkinnedBudgetScale = skinnedBudgetScale;
    return k;
}

// L1a caching input carrying an explicit LOD selection key — the knobs the
// point-face depth slices are registered with.
CacheInputs CacheLod(uint64_t epoch, PointShadowLodKey lod)
{
    CacheInputs c = Cache(epoch);
    c.Lod = lod;
    return c;
}

// The committed slot for a light, or nullptr if unadmitted.
const SlotAssignment* AssignOf(const PlanResult& r, uint64_t sortId)
{
    for (uint32_t s = 0; s < r.SlotCount; ++s)
        if (r.Slots[s].TileResolution != 0u && r.Slots[s].SortId == sortId)
            return &r.Slots[s];
    return nullptr;
}

// Find the slot holding `sortId`, or -1.
int SlotOf(const PointShadowAtlasPlanner::PlanResult& r, uint64_t sortId)
{
    for (uint32_t s = 0; s < r.SlotCount; ++s)
        if (r.Slots[s].TileResolution != 0u && r.Slots[s].SortId == sortId)
            return static_cast<int>(s);
    return -1;
}

uint32_t OccupiedCount(const PointShadowAtlasPlanner::PlanResult& r)
{
    uint32_t n = 0;
    for (uint32_t s = 0; s < r.SlotCount; ++s)
        if (r.Slots[s].TileResolution != 0u)
            ++n;
    return n;
}
} // namespace

// ───────────────────────── Tier hysteresis ─────────────────────────

TEST(PointShadowAtlasPlanner, BoundaryHoveringLightDoesNotFlipTier)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    // Initialize at Medium (128 < cov <= 384).
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 250.0f)}, /*budget*/ 4u,
                 /*cooldown*/ 0u, frame++);
    ASSERT_EQ(planner.CommittedTier(1), kTierMedium);

    // Oscillate within the Medium dead-band [96, 448] (promote needs >448, demote
    // <96). Cooldown 0, so ONLY the asymmetric thresholds hold the tier.
    const std::array<float, 8> hover = {130.0f, 420.0f, 100.0f, 447.0f,
                                        97.0f,  440.0f, 200.0f, 300.0f};
    for (int i = 0; i < 40; ++i)
    {
        planner.Plan(std::vector<Candidate>{MakeCandidate(1, hover[i % hover.size()])}, 4u, 0u,
                     frame++);
        EXPECT_EQ(planner.CommittedTier(1), kTierMedium) << "flipped at frame " << frame;
    }
}

TEST(PointShadowAtlasPlanner, DecisiveCoverageCrossingRetiers)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 250.0f)}, 4u, 0u, frame++);
    ASSERT_EQ(planner.CommittedTier(1), kTierMedium);

    // Clearly above the Medium→High promote threshold (>448).
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 600.0f)}, 4u, 0u, frame++);
    EXPECT_EQ(planner.CommittedTier(1), kTierHigh);

    // Clearly below the High→Medium demote threshold (<320).
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 200.0f)}, 4u, 0u, frame++);
    EXPECT_EQ(planner.CommittedTier(1), kTierMedium);

    // Clearly below the Medium→Low demote threshold (<96).
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 40.0f)}, 4u, 0u, frame++);
    EXPECT_EQ(planner.CommittedTier(1), kTierLow);
}

TEST(PointShadowAtlasPlanner, CooldownFreezesTierAfterChange)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const uint32_t kCooldown = 5u;
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 250.0f)}, 4u, kCooldown, frame++);
    ASSERT_EQ(planner.CommittedTier(1), kTierMedium);

    // Promote to High — arms the cooldown.
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 600.0f)}, 4u, kCooldown, frame++);
    ASSERT_EQ(planner.CommittedTier(1), kTierHigh);

    // Demote-worthy coverage during the freeze window must NOT change the tier.
    for (uint32_t i = 0; i < kCooldown - 1u; ++i)
    {
        planner.Plan(std::vector<Candidate>{MakeCandidate(1, 40.0f)}, 4u, kCooldown, frame++);
        EXPECT_EQ(planner.CommittedTier(1), kTierHigh) << "unfroze early at " << i;
    }
    // Once the cooldown elapses the demote applies.
    bool demoted = false;
    for (uint32_t i = 0; i < 4u; ++i)
    {
        planner.Plan(std::vector<Candidate>{MakeCandidate(1, 40.0f)}, 4u, kCooldown, frame++);
        if (planner.CommittedTier(1) != kTierHigh)
        {
            demoted = true;
            break;
        }
    }
    EXPECT_TRUE(demoted);
}

TEST(PointShadowAtlasPlanner, ExplicitTierPinsAndIgnoresCoverage)
{
    PointShadowAtlasPlanner planner;
    // Tiny coverage, but an explicit High tier pins to 1024.
    auto r = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 5.0f, kTierHigh)}, 4u, 8u, 0);
    ASSERT_EQ(planner.CommittedTier(1), kTierHigh);
    ASSERT_EQ(SlotOf(r, 1), 0);
    EXPECT_EQ(r.Slots[0].TileResolution, 1024u);

    // Huge coverage, but an explicit Low tier pins to 256.
    PointShadowAtlasPlanner planner2;
    auto r2 = planner2.Plan(std::vector<Candidate>{MakeCandidate(2, 5000.0f, kTierLow)}, 4u, 8u, 0);
    EXPECT_EQ(planner2.CommittedTier(2), kTierLow);
    EXPECT_EQ(r2.Slots[SlotOf(r2, 2)].TileResolution, 256u);
}

// ───────────────────────── Slot allocation / eviction ─────────────────────────

TEST(PointShadowAtlasPlanner, BudgetCapsAdmissionToHighestCoverage)
{
    PointShadowAtlasPlanner planner;
    const std::vector<Candidate> cands = {
        MakeCandidate(1, 400.0f), MakeCandidate(2, 300.0f), MakeCandidate(3, 200.0f),
        MakeCandidate(4, 100.0f)};
    auto r = planner.Plan(cands, /*budget*/ 2u, /*cooldown*/ 0u, 0);
    EXPECT_EQ(OccupiedCount(r), 2u);
    // The two strongest are admitted; the weaker two are unshadowed.
    EXPECT_GE(SlotOf(r, 1), 0);
    EXPECT_GE(SlotOf(r, 2), 0);
    EXPECT_EQ(SlotOf(r, 3), -1);
    EXPECT_EQ(SlotOf(r, 4), -1);
}

TEST(PointShadowAtlasPlanner, DropoutFreesSlotAndReadmitsFresh)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    auto r1 = planner.Plan(
        std::vector<Candidate>{MakeCandidate(1, 400.0f), MakeCandidate(2, 300.0f)}, 2u, 0u, frame++);
    const int slotA = SlotOf(r1, 1);
    const int slotB = SlotOf(r1, 2);
    ASSERT_GE(slotA, 0);
    ASSERT_GE(slotB, 0);

    // B drops out; C appears. A keeps its slot, C takes B's freed slot.
    auto r2 = planner.Plan(
        std::vector<Candidate>{MakeCandidate(1, 400.0f), MakeCandidate(3, 350.0f)}, 2u, 0u, frame++);
    EXPECT_EQ(SlotOf(r2, 1), slotA); // sticky
    EXPECT_EQ(SlotOf(r2, 3), slotB); // reused freed slot
    EXPECT_EQ(planner.CommittedTier(2), 0u); // B's state was reaped
}

TEST(PointShadowAtlasPlanner, IncumbentSurvivesMarginalChallenger)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    auto r1 = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 400.0f)}, /*budget*/ 1u, 0u,
                           frame++);
    ASSERT_EQ(SlotOf(r1, 1), 0);

    // Challenger only marginally stronger (420 < 400*1.25=500): incumbent stays.
    auto r2 = planner.Plan(
        std::vector<Candidate>{MakeCandidate(1, 400.0f), MakeCandidate(2, 420.0f)}, 1u, 0u, frame++);
    EXPECT_EQ(SlotOf(r2, 1), 0);
    EXPECT_EQ(SlotOf(r2, 2), -1);

    // Challenger clearly stronger (600 > 500): it evicts the incumbent.
    auto r3 = planner.Plan(
        std::vector<Candidate>{MakeCandidate(1, 400.0f), MakeCandidate(2, 600.0f)}, 1u, 0u, frame++);
    EXPECT_EQ(SlotOf(r3, 2), 0);
    EXPECT_EQ(SlotOf(r3, 1), -1);
}

TEST(PointShadowAtlasPlanner, SlotIndicesAreStickyAcrossFrames)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    auto r1 = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 100.0f), MakeCandidate(2, 200.0f),
                                                  MakeCandidate(3, 300.0f)},
                           3u, 0u, frame++);
    const int s1 = SlotOf(r1, 1);
    const int s2 = SlotOf(r1, 2);
    const int s3 = SlotOf(r1, 3);
    ASSERT_GE(s1, 0);
    ASSERT_GE(s2, 0);
    ASSERT_GE(s3, 0);

    // Same lights next frame keep their exact slot indices regardless of rank.
    auto r2 = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 100.0f), MakeCandidate(2, 200.0f),
                                                  MakeCandidate(3, 300.0f)},
                           3u, 0u, frame++);
    EXPECT_EQ(SlotOf(r2, 1), s1);
    EXPECT_EQ(SlotOf(r2, 2), s2);
    EXPECT_EQ(SlotOf(r2, 3), s3);
}

TEST(PointShadowAtlasPlanner, EmptyCandidateSetYieldsNoSlots)
{
    PointShadowAtlasPlanner planner;
    auto r = planner.Plan(std::vector<Candidate>{}, 4u, 0u, 0);
    EXPECT_EQ(r.SlotCount, 0u);
    EXPECT_EQ(OccupiedCount(r), 0u);
}

// ───────────────────────── Tile-local sampling math ─────────────────────────

TEST(PointShadowAtlasPlanner, TileResolutionResolvesAndClampsToAtlasMax)
{
    EXPECT_EQ(ResolvePointShadowTileResolution(kTierLow, 1024u), 256u);
    EXPECT_EQ(ResolvePointShadowTileResolution(kTierMedium, 1024u), 512u);
    EXPECT_EQ(ResolvePointShadowTileResolution(kTierHigh, 1024u), 1024u);
    // Inherit (tier 0) resolves to the node resolution, then clamps to the atlas.
    EXPECT_EQ(ResolvePointShadowTileResolution(0u, 512u), 512u);
    EXPECT_EQ(ResolvePointShadowTileResolution(0u, 2048u), kPointAtlasTileResolution); // clamped
}

TEST(PointShadowAtlasPlanner, TileScaleMatchesResolutionRatio)
{
    EXPECT_FLOAT_EQ(PointShadowTileScale(1024u), 1.0f);
    EXPECT_FLOAT_EQ(PointShadowTileScale(512u), 0.5f);
    EXPECT_FLOAT_EQ(PointShadowTileScale(256u), 0.25f);
}

TEST(PointShadowAtlasPlanner, FullTileMapsUvIdentity)
{
    // tileScale == 1: an interior UV maps to itself (within the half-texel gutter),
    // so a High/Inherit slot samples exactly like the pre-M1 full-layer path.
    auto uv = PointShadowTileToAtlasUV(0.5f, 0.5f, 1024u);
    EXPECT_NEAR(uv.U, 0.5f, 1e-4f);
    EXPECT_NEAR(uv.V, 0.5f, 1e-4f);
}

TEST(PointShadowAtlasPlanner, LowTileMapsIntoSubRect)
{
    // tileRes 512 in a 1024 atlas: scale 0.5, so the tile occupies [0, 0.5]^2.
    const float scale = 0.5f;
    const float half = 0.5f / static_cast<float>(kPointAtlasTileResolution);

    auto center = PointShadowTileToAtlasUV(0.5f, 0.5f, 512u);
    EXPECT_NEAR(center.U, 0.25f, 1e-4f);
    EXPECT_NEAR(center.V, 0.25f, 1e-4f);

    // Corner UVs clamp to the sub-rect minus the gutter (never into the border).
    auto hi = PointShadowTileToAtlasUV(1.0f, 1.0f, 512u);
    EXPECT_NEAR(hi.U, scale - half, 1e-5f);
    EXPECT_NEAR(hi.V, scale - half, 1e-5f);

    auto lo = PointShadowTileToAtlasUV(0.0f, 0.0f, 512u);
    EXPECT_NEAR(lo.U, half, 1e-5f);
    EXPECT_NEAR(lo.V, half, 1e-5f);
}

TEST(PointShadowAtlasPlanner, ClampKeepsOvershootingTapInsideTile)
{
    const float scale = 0.5f;
    const float half = 0.5f / static_cast<float>(kPointAtlasTileResolution);
    // A PCF tap that overshoots past the tile edge is pulled back inside.
    auto over = PointShadowTileToAtlasUV(1.2f, -0.1f, 512u);
    EXPECT_LE(over.U, scale - half + 1e-6f);
    EXPECT_GE(over.U, half - 1e-6f);
    EXPECT_LE(over.V, scale - half + 1e-6f);
    EXPECT_GE(over.V, half - 1e-6f);
}

TEST(PointShadowAtlasPlanner, LayerAndAtlasSizeMath)
{
    EXPECT_EQ(PointShadowSlotFaceLayer(0u, 0u), 0u);
    EXPECT_EQ(PointShadowSlotFaceLayer(0u, 5u), 5u);
    EXPECT_EQ(PointShadowSlotFaceLayer(1u, 0u), 6u);
    EXPECT_EQ(PointShadowSlotFaceLayer(2u, 3u), 15u);
    EXPECT_EQ(PointShadowAtlasLayerCount(4u), 24u);
}

// ───────────────────── L1a on-dirty render caching ─────────────────────
// The dirty-trigger matrix: a slot re-renders only for the enumerated causes
// and otherwise stays cached (declares no passes). ContentHash stands in for
// the caller's world-position + range + face-mask signature; CasterEpoch stands
// in for the extraction's global shadow-caster content version.

TEST(PointShadowAtlasPlannerL1a, FirstRenderThenCaches)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAAAA)};

    auto r1 = planner.Plan(c, 4u, 0u, frame++, Cache(5));
    const auto* a1 = AssignOf(r1, 1);
    ASSERT_NE(a1, nullptr);
    EXPECT_TRUE(a1->NeedsRender);
    EXPECT_EQ(a1->DirtyCause, PointShadowDirtyCause::FirstRender);

    // Identical content, tier and caster epoch => no passes.
    auto r2 = planner.Plan(c, 4u, 0u, frame++, Cache(5));
    const auto* a2 = AssignOf(r2, 1);
    ASSERT_NE(a2, nullptr);
    EXPECT_FALSE(a2->NeedsRender);
    EXPECT_EQ(a2->DirtyCause, PointShadowDirtyCause::Cached);
}

TEST(PointShadowAtlasPlannerL1a, CasterEpochBumpReRendersThenReCaches)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAAAA)};
    planner.Plan(c, 4u, 0u, frame++, Cache(5)); // FirstRender
    ASSERT_FALSE(AssignOf(planner.Plan(c, 4u, 0u, frame++, Cache(5)), 1)->NeedsRender);

    // A caster moved: the global epoch advanced -> re-render every cached light.
    auto r = planner.Plan(c, 4u, 0u, frame++, Cache(6));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::CasterMoved);

    // Re-cached at the new epoch.
    EXPECT_FALSE(AssignOf(planner.Plan(c, 4u, 0u, frame++, Cache(6)), 1)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1a, ContentChangeReRenders)
{
    // Light moved / range changed / a face became camera-visible — all fold into
    // ContentHash, so any of them re-renders the light.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)}, 4u, 0u, frame++, Cache(5));
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)}, 4u, 0u, frame++, Cache(5));

    auto r = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xBB)}, 4u, 0u, frame++, Cache(5));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::ContentChanged);
}

TEST(PointShadowAtlasPlannerL1a, TierChangeReRenders)
{
    // Same content and epoch, only the committed resolution tier moves.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 300.0f, kTierHigh, 1024u, 0u, 0xAA)}, 4u, 0u, frame++, Cache(5));
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 300.0f, kTierHigh, 1024u, 0u, 0xAA)}, 4u, 0u, frame++, Cache(5));

    auto r = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 300.0f, kTierLow, 1024u, 0u, 0xAA)}, 4u, 0u, frame++,
                          Cache(5));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::TierChanged);
}

TEST(PointShadowAtlasPlannerL1a, SlotReTenantReRenders)
{
    // Budget 1: a fresh tenant of a slot always renders, even if the departed
    // tenant's content hash and the caster epoch match.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    auto r1 = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)}, 1u, 0u, frame++, Cache(5));
    ASSERT_EQ(SlotOf(r1, 1), 0);

    auto r2 = planner.Plan(std::vector<Candidate>{MakeCandidate(2, 300.0f, 0u, 1024u, 0u, 0xAA)}, 1u, 0u, frame++, Cache(5));
    ASSERT_EQ(SlotOf(r2, 2), 0); // B took A's freed slot
    EXPECT_TRUE(AssignOf(r2, 2)->NeedsRender);
    EXPECT_EQ(AssignOf(r2, 2)->DirtyCause, PointShadowDirtyCause::SlotReTenant);
}

// A SortId is the light entity's 64-bit Bits(): two lights of one slot index differ only in the
// version, the high 32 bits. Each keeps a state and a slot of its own.
TEST(PointShadowAtlasPlanner, TwoLightsWhoseSortIdsDifferOnlyInTheHighWordHoldTwoSlots)
{
    PointShadowAtlasPlanner planner;
    constexpr uint64_t kOlder = (uint64_t{1} << 32) | 7u;
    constexpr uint64_t kNewer = (uint64_t{2} << 32) | 7u;
    const std::vector<Candidate> c = {MakeCandidate(kOlder, 300.0f, 0u, 1024u, 1u, 0xAA),
                                      MakeCandidate(kNewer, 290.0f, 0u, 1024u, 2u, 0xBB)};

    const auto r = planner.Plan(c, 4u, 0u, 0u, Cache(5));

    EXPECT_EQ(OccupiedCount(r), 2u);
    ASSERT_NE(SlotOf(r, kOlder), -1);
    ASSERT_NE(SlotOf(r, kNewer), -1);
    EXPECT_NE(SlotOf(r, kOlder), SlotOf(r, kNewer));
}

TEST(PointShadowAtlasPlannerL1a, LodBiasChangeReRendersThenReCaches)
{
    // A retained slot holds depth rasterized at the LOD levels the knobs in
    // force at its last render selected. Move the bias and the levels a fresh
    // render would pick differ, so the slot must not report Cached.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)};
    planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(0.0f))); // FirstRender
    ASSERT_FALSE(
        AssignOf(planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(0.0f))), 1)->NeedsRender);

    auto r = planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(-1.0f)));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::LodSelectionChanged);

    // Re-cached under the new knobs.
    EXPECT_FALSE(
        AssignOf(planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(-1.0f))), 1)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1a, LodForceLevelChangeReRenders)
{
    // The force level pins every instance to one level, so flipping it changes
    // the rasterized silhouettes even though the bias did not move.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)};
    planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(0.0f, kLodAuto)));
    ASSERT_FALSE(AssignOf(planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(0.0f, kLodAuto))), 1)
                     ->NeedsRender);

    auto r = planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(0.0f, 3u)));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::LodSelectionChanged);
}

TEST(PointShadowAtlasPlannerL1a, EveryLodKnobInvalidatesIndependently)
{
    // One leg per keyed field. A field present in the struct but dropped from the
    // comparison is exactly the failure mode the INVARIANT guards against, and it
    // is invisible to a test that only ever moves the bias.
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)};
    const PointShadowLodKey base = LodKey();
    const PointShadowLodKey moved[] = {
        LodKey(-2.0f),                                          // Bias
        LodKey(0.0f, 1u),                                       // ForceLevel
        LodKey(0.0f, kLodAuto, 2u),                             // SelectionMode
        LodKey(0.0f, kLodAuto, 1u, kLodBudgetPx * 2.0f),        // ErrorBudgetPx
        LodKey(0.0f, kLodAuto, 1u, kLodBudgetPx, 0.5f),         // SkinnedBudgetScale
    };
    for (const PointShadowLodKey& next : moved)
    {
        PointShadowAtlasPlanner planner;
        uint64_t frame = 0;
        planner.Plan(c, 4u, 0u, frame++, CacheLod(5, base)); // FirstRender
        ASSERT_FALSE(AssignOf(planner.Plan(c, 4u, 0u, frame++, CacheLod(5, base)), 1)->NeedsRender);

        auto r = planner.Plan(c, 4u, 0u, frame++, CacheLod(5, next));
        ASSERT_NE(AssignOf(r, 1), nullptr);
        EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
        EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::LodSelectionChanged);
    }
}

TEST(PointShadowAtlasPlannerL1a, StableNonDefaultLodKeyStaysCached)
{
    // Control for the two above: a key that is merely non-default must not
    // dirty anything. Only a CHANGE re-renders — otherwise the tests above
    // would pass against a planner that never caches at all.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)};
    planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(-1.5f, 2u))); // FirstRender
    for (int i = 0; i < 3; ++i)
    {
        auto r = planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(-1.5f, 2u)));
        ASSERT_NE(AssignOf(r, 1), nullptr);
        EXPECT_FALSE(AssignOf(r, 1)->NeedsRender);
        EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::Cached);
    }
}

TEST(PointShadowAtlasPlannerL1a, ReturnToDefaultLodKeyReRenders)
{
    // Coming BACK to the default key is a change like any other. Nothing may
    // treat the default as a wildcard that matches whatever was recorded — the
    // slot's depth was rasterized under the non-default knobs.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)};
    planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(-1.5f, 2u))); // FirstRender
    ASSERT_FALSE(
        AssignOf(planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(-1.5f, 2u))), 1)->NeedsRender);

    auto r = planner.Plan(c, 4u, 0u, frame++, CacheLod(5, PointShadowLodKey{}));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::LodSelectionChanged);
    EXPECT_FALSE(AssignOf(planner.Plan(c, 4u, 0u, frame++, CacheLod(5, PointShadowLodKey{})), 1)
                     ->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1a, LodChangeDirtiesEveryAdmittedSlot)
{
    // The knobs are per-view, not per-light: one change makes every retained
    // slot in the view stale at once (unlike a caster change, which L1b scopes
    // to the lights whose influence sphere it intersects).
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 400.0f, 0u, 1024u, 1u, 0xA1),
                                      MakeCandidate(2, 300.0f, 0u, 1024u, 2u, 0xA2),
                                      MakeCandidate(3, 200.0f, 0u, 1024u, 3u, 0xA3)};
    planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(0.0f)));
    auto cached = planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(0.0f)));
    for (uint32_t sortId = 1; sortId <= 3; ++sortId)
        ASSERT_FALSE(AssignOf(cached, sortId)->NeedsRender) << "sortId " << sortId;

    auto r = planner.Plan(c, 4u, 0u, frame++, CacheLod(5, LodKey(1.0f)));
    for (uint32_t sortId = 1; sortId <= 3; ++sortId)
    {
        ASSERT_NE(AssignOf(r, sortId), nullptr) << "sortId " << sortId;
        EXPECT_TRUE(AssignOf(r, sortId)->NeedsRender) << "sortId " << sortId;
        EXPECT_EQ(AssignOf(r, sortId)->DirtyCause, PointShadowDirtyCause::LodSelectionChanged)
            << "sortId " << sortId;
    }
}

TEST(PointShadowAtlasPlannerL1a, RefreshBudgetDefersLowerImportance)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 400.0f, 0u, 1024u, 0u, 0xA1),
                                      MakeCandidate(2, 200.0f, 0u, 1024u, 0u, 0xB2)};

    // Two dirty slots, refresh budget 1: only the higher-coverage light renders.
    auto r1 = planner.Plan(c, 4u, 0u, frame++, Cache(5, true, 1u));
    ASSERT_NE(AssignOf(r1, 1), nullptr);
    ASSERT_NE(AssignOf(r1, 2), nullptr);
    EXPECT_TRUE(AssignOf(r1, 1)->NeedsRender);
    EXPECT_FALSE(AssignOf(r1, 2)->NeedsRender);
    EXPECT_EQ(AssignOf(r1, 2)->DirtyCause, PointShadowDirtyCause::BudgetDeferred);

    // Next frame light 1 is cached (frees the budget), so the deferred light 2 renders.
    auto r2 = planner.Plan(c, 4u, 0u, frame++, Cache(5, true, 1u));
    EXPECT_FALSE(AssignOf(r2, 1)->NeedsRender);
    EXPECT_TRUE(AssignOf(r2, 2)->NeedsRender);
    EXPECT_EQ(AssignOf(r2, 2)->DirtyCause, PointShadowDirtyCause::FirstRender);
}

TEST(PointShadowAtlasPlannerL1a, CacheDisabledAlwaysRenders)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)};
    EXPECT_TRUE(AssignOf(planner.Plan(c, 4u, 0u, frame++, Cache(5, false)), 1)->NeedsRender);
    // Nothing changed, but with caching off the light still renders every frame.
    EXPECT_TRUE(AssignOf(planner.Plan(c, 4u, 0u, frame++, Cache(5, false)), 1)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1a, ResetClearsRenderCache)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA)};
    planner.Plan(c, 4u, 0u, frame++, Cache(5));
    ASSERT_FALSE(AssignOf(planner.Plan(c, 4u, 0u, frame++, Cache(5)), 1)->NeedsRender);

    // A device rebuild recreates the atlas -> nothing may be reported cached.
    planner.Reset();
    auto r = planner.Plan(c, 4u, 0u, frame++, Cache(5));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::FirstRender);
}

TEST(PointShadowAtlasPlannerL1a, InvalidateRenderCacheForcesReRenderDespiteMatchingKey)
{
    // The render key tracks CONTENT identity, not the atlas texture's GPU lifetime.
    // When the persistent atlas is recreated fresh underneath a cached slot (pool
    // idle-eviction after the view went un-imported, or a budget realloc), the
    // caller (RenderServices::EnsurePointShadowAssignment on an import gap /
    // OnDeviceRebuilt) drops the render cache via InvalidateRenderCache() so a slot
    // whose key still matches re-renders instead of sampling the Undefined physical.
    // This pins that guard: a matching key is NOT sufficient once the cache is dropped.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const Candidate a = MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xAA);
    planner.Plan(std::vector<Candidate>{a}, 4u, 0u, frame++, Cache(5)); // FirstRender
    ASSERT_FALSE(AssignOf(planner.Plan(std::vector<Candidate>{a}, 4u, 0u, frame++, Cache(5)), 1)
                     ->NeedsRender); // Cached (key matches)

    // The atlas physical was recreated underneath the slot: force the cache invalid.
    planner.InvalidateRenderCache();

    // Identical key, but the fresh physical holds no depth => must re-render.
    auto r = planner.Plan(std::vector<Candidate>{a}, 4u, 0u, frame++, Cache(5));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::FirstRender);
}

TEST(PointShadowAtlasPlannerL1a, ReadmitAfterReTenantReRenders)
{
    // If another tenant used the slot in the interim, its layers were overwritten,
    // so the returning light must re-render — the per-slot SortId guard catches it.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    planner.Plan(std::vector<Candidate>{MakeCandidate(1, 400.0f, 0u, 1024u, 0u, 0xAA)}, 1u, 0u, frame++, Cache(5));
    planner.Plan(std::vector<Candidate>{MakeCandidate(2, 400.0f, 0u, 1024u, 0u, 0xBB)}, 1u, 0u, frame++, Cache(5)); // B owns slot 0

    auto r = planner.Plan(std::vector<Candidate>{MakeCandidate(1, 400.0f, 0u, 1024u, 0u, 0xAA)}, 1u, 0u, frame++, Cache(5));
    ASSERT_EQ(SlotOf(r, 1), 0);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::SlotReTenant);
}

TEST(PointShadowAtlasPlannerL1a, StaticMultiLightSceneCachesAfterFirstFrame)
{
    // The core L1a promise at the planner level: a static multi-light scene renders
    // once, then declares zero passes every subsequent frame.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const std::vector<Candidate> c = {MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0x11),
                                      MakeCandidate(2, 250.0f, 0u, 1024u, 0u, 0x22),
                                      MakeCandidate(3, 200.0f, 0u, 1024u, 0u, 0x33)};
    auto r1 = planner.Plan(c, 4u, 0u, frame++, Cache(7));
    for (uint32_t id : {1u, 2u, 3u})
        EXPECT_TRUE(AssignOf(r1, id)->NeedsRender) << "light " << id << " should first-render";

    for (int i = 0; i < 10; ++i)
    {
        auto r = planner.Plan(c, 4u, 0u, frame++, Cache(7));
        for (uint32_t id : {1u, 2u, 3u})
        {
            const auto* a = AssignOf(r, id);
            ASSERT_NE(a, nullptr);
            EXPECT_FALSE(a->NeedsRender) << "light " << id << " re-rendered at frame " << frame;
        }
    }
}

// ───────────────────── L1b caster-proximity keying ─────────────────────

namespace
{
using GameEngine::Engine::Renderer::ShadowCasterChangeSphere;

Candidate CandidateAt(uint32_t sortId, float x, float y, float z, float range,
                      uint64_t contentHash)
{
    Candidate c = MakeCandidate(sortId, 300.0f, 0u, 1024u, 0u, contentHash);
    c.Influence = {{x, y, z}, range};
    return c;
}

// Attributed epoch advance: the given spheres explain the step to `epoch`.
CacheInputs CacheAttributed(uint64_t epoch, std::span<const ShadowCasterChangeSphere> spheres)
{
    CacheInputs c = Cache(epoch);
    c.ChangedCasters = spheres;
    c.Unattributed = false;
    return c;
}

// Two lights far apart: A at the origin, B at x=100, both range 5.
std::vector<Candidate> TwoFarLights()
{
    return {CandidateAt(1, 0.0f, 0.0f, 0.0f, 5.0f, 0xA1),
            CandidateAt(2, 100.0f, 0.0f, 0.0f, 5.0f, 0xB2)};
}
} // namespace

TEST(PointShadowAtlasPlannerL1b, FarCasterChangeKeepsUnaffectedLightCached)
{
    // The headline L1b promise: a mover near light A re-renders A only; light B,
    // which cannot see the mover, keeps its cached map.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    planner.Plan(c, 4u, 0u, frame++, Cache(5)); // FirstRender both
    planner.Plan(c, 4u, 0u, frame++, Cache(5)); // cached both

    const ShadowCasterChangeSphere nearA{{2.0f, 0.0f, 0.0f}, 1.0f}; // intersects A only
    auto r = planner.Plan(c, 4u, 0u, frame++, CacheAttributed(6, {&nearA, 1}));
    ASSERT_NE(AssignOf(r, 1), nullptr);
    ASSERT_NE(AssignOf(r, 2), nullptr);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::CasterMoved);
    EXPECT_FALSE(AssignOf(r, 2)->NeedsRender) << "far light re-rendered by an unrelated caster";

    // Both settle cached at the new epoch.
    auto r2 = planner.Plan(c, 4u, 0u, frame++, Cache(6));
    EXPECT_FALSE(AssignOf(r2, 1)->NeedsRender);
    EXPECT_FALSE(AssignOf(r2, 2)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1b, CasterEnteringRangeDirtiesLight)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    planner.Plan(c, 4u, 0u, frame++, Cache(5));

    // Approaching but still outside B's range (dist 10 > 5 + 1): B stays cached.
    const ShadowCasterChangeSphere outside{{90.0f, 0.0f, 0.0f}, 1.0f};
    auto r1 = planner.Plan(c, 4u, 0u, frame++, CacheAttributed(6, {&outside, 1}));
    EXPECT_FALSE(AssignOf(r1, 2)->NeedsRender);

    // Crosses into range (dist 3 < 5 + 1): B re-renders to pick up the new shadow.
    const ShadowCasterChangeSphere inside{{103.0f, 0.0f, 0.0f}, 1.0f};
    auto r2 = planner.Plan(c, 4u, 0u, frame++, CacheAttributed(7, {&inside, 1}));
    EXPECT_TRUE(AssignOf(r2, 2)->NeedsRender);
    EXPECT_EQ(AssignOf(r2, 2)->DirtyCause, PointShadowDirtyCause::CasterMoved);
    EXPECT_FALSE(AssignOf(r2, 1)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1b, CasterLeavingRangeTriggersOneFinalRenderThenCaches)
{
    // The caller publishes the sphere enclosing old ∪ new bounds, so the exit
    // crossing still intersects (old pose inside) — one final re-render removes
    // the departed caster's shadow; subsequent far movement leaves B cached.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    planner.Plan(c, 4u, 0u, frame++, Cache(5));

    // Exit frame: old pose (103,0,0) inside, new (110,0,0) outside — enclosing
    // sphere center (106.5, 0, 0), radius 3.5 + 1. Intersects B (dist 6.5 <= 5+4.5).
    const ShadowCasterChangeSphere exitCrossing{{106.5f, 0.0f, 0.0f}, 4.5f};
    auto r1 = planner.Plan(c, 4u, 0u, frame++, CacheAttributed(6, {&exitCrossing, 1}));
    EXPECT_TRUE(AssignOf(r1, 2)->NeedsRender) << "exit crossing must remove the stale shadow";
    EXPECT_EQ(AssignOf(r1, 2)->DirtyCause, PointShadowDirtyCause::CasterMoved);

    // Fully outside now (dist 15 > 5 + 1): B stays cached.
    const ShadowCasterChangeSphere farAway{{115.0f, 0.0f, 0.0f}, 1.0f};
    auto r2 = planner.Plan(c, 4u, 0u, frame++, CacheAttributed(7, {&farAway, 1}));
    EXPECT_FALSE(AssignOf(r2, 2)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1b, AnimatingCharacterKeepsALightOutOfItsReachCached)
{
    // A pose change the extraction named dirties only the light whose range
    // the character's bounds touch, as EnsurePointShadowAssignment feeds it.
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr uint64_t kWorld = 3;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    rs.NotifyShadowCasterContentChanged(kWorld, {},
                                        GameEngine::Engine::Renderer::ShadowCasterChangeScope::Unbounded);
    CacheInputs cache = Cache(0);
    cache.TakeCasterChanges(rs.ReadShadowCasterChanges(kWorld));
    planner.Plan(c, 4u, 0u, frame++, cache); // FirstRender both
    planner.Plan(c, 4u, 0u, frame++, cache); // cached both

    rs.NotifySkinPaletteContentChanged(kWorld);
    const ShadowCasterChangeSphere posed{{103.0f, 0.0f, 0.0f}, 1.0f};
    rs.AttributeSkinPoseChange(kWorld, {&posed, 1});
    cache.TakeCasterChanges(rs.ReadShadowCasterChanges(kWorld));
    auto r = planner.Plan(c, 4u, 0u, frame++, cache);
    EXPECT_FALSE(AssignOf(r, 1)->NeedsRender) << "light A is out of the character's reach";
    EXPECT_TRUE(AssignOf(r, 2)->NeedsRender);
}

// A crowd that animates out of every light's reach keeps the maps, at any size below the ceiling of the change store.
TEST(PointShadowAtlasPlannerL1b, APosedCrowdOutOfReachKeepsEveryLightCached)
{
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr uint64_t kWorld = 3;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    rs.NotifyShadowCasterContentChanged(kWorld, {},
                                        GameEngine::Engine::Renderer::ShadowCasterChangeScope::Unbounded);
    CacheInputs cache = Cache(0);
    cache.TakeCasterChanges(rs.ReadShadowCasterChanges(kWorld));
    planner.Plan(c, 4u, 0u, frame++, cache); // FirstRender both

    std::vector<ShadowCasterChangeSphere> crowd;
    for (int i = 0; i < 1000; ++i)
        crowd.push_back({{200.0f + static_cast<float>(i), 0.0f, 0.0f}, 1.0f});
    for (const bool inReach : {false, true})
    {
        if (inReach)
            crowd.back().Center.X = 103.0;
        rs.NotifySkinPaletteContentChanged(kWorld);
        rs.AttributeSkinPoseChange(kWorld, crowd);
        cache.TakeCasterChanges(rs.ReadShadowCasterChanges(kWorld));
        const auto r = planner.Plan(c, 4u, 0u, frame++, cache);
        EXPECT_FALSE(AssignOf(r, 1)->NeedsRender);
        EXPECT_EQ(AssignOf(r, 2)->NeedsRender, inReach);
    }
}

// A light that holds no slot takes each change untested: a change in its reach meets it without a map, and the light
// draws when it gets the slot back.
TEST(PointShadowAtlasPlannerL1b, ALightThatGetsItsSlotBackDrawsTheChangesItMissed)
{
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    planner.Plan(c, 2u, 0u, frame++, Cache(5)); // FirstRender both
    const auto lost = planner.Plan(c, 1u, 0u, frame++, Cache(5));
    ASSERT_EQ(AssignOf(lost, 2), nullptr) << "premise: a budget of one slot takes the slot of the second light";

    const ShadowCasterChangeSphere nearB{{103.0f, 0.0f, 0.0f}, 1.0f};
    planner.Plan(c, 1u, 0u, frame++, CacheAttributed(6, {&nearB, 1}));
    const auto back = planner.Plan(c, 2u, 0u, frame++, Cache(6));
    ASSERT_NE(AssignOf(back, 2), nullptr);
    EXPECT_TRUE(AssignOf(back, 2)->NeedsRender);
    EXPECT_FALSE(AssignOf(back, 1)->NeedsRender);
}

namespace
{
// Frames of sway each test checks after the first render.
constexpr int kSwayFrames = 3;

// A frame of a world whose only change is the sway of a deforming caster, read
// the way EnsurePointShadowAssignment reads it.
// What a sway frame holds beside the sway.
struct SwayFrameState
{
    uint64_t DeformingCasterSet = 1u;
    uint64_t DeformationMarginRevision = 0u;
    // Casters a producer moved this frame, posted as a bounded change.
    std::span<const ShadowCasterChangeSphere> Moved{};
};

PlanResult PlanSwayFrame(GameEngine::Engine::Renderer::RenderServices& rs, GameEngine::uint64 worldId,
                         PointShadowAtlasPlanner& planner, std::span<const Candidate> lights,
                         uint64_t frame, const SwayFrameState& state = {})
{
    using GameEngine::Engine::Renderer::ShadowCasterChangeScope;
    if (!state.Moved.empty())
        rs.NotifyShadowCasterContentChanged(worldId, state.Moved, ShadowCasterChangeScope::Bounded);
    rs.NotifyShadowCasterContentChanged(worldId, {}, ShadowCasterChangeScope::VertexDeformation);
    CacheInputs cache = Cache(0);
    cache.TakeCasterChanges(rs.ReadShadowCasterChanges(worldId));
    cache.DeformingCasterSet = state.DeformingCasterSet;
    cache.DeformationMarginRevision = state.DeformationMarginRevision;
    return planner.Plan(lights, 4u, 0u, frame, cache);
}

// The slot mask for the given lights of a plan.
uint32_t SlotMaskOf(const PlanResult& r, std::initializer_list<uint32_t> sortIds)
{
    uint32_t mask = 0;
    for (const uint32_t sortId : sortIds)
        if (const int slot = SlotOf(r, sortId); slot >= 0)
            mask |= 1u << static_cast<uint32_t>(slot);
    return mask;
}
} // namespace

TEST(PointShadowAtlasPlannerL1b, SwayOutOfALightsReachKeepsItCached)
{
    // A swaying tree near light B: light A, which no deforming caster reaches,
    // keeps its cached map on every frame of the sway.
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr GameEngine::uint64 kWorld = 4;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    const PlanResult first = PlanSwayFrame(rs, kWorld, planner, c, frame++); // FirstRender both
    planner.RecordDeformingCasterReach(SlotMaskOf(first, {2}));

    for (int swayFrame = 0; swayFrame < kSwayFrames; ++swayFrame)
    {
        const PlanResult r = PlanSwayFrame(rs, kWorld, planner, c, frame++);
        planner.RecordDeformingCasterReach(SlotMaskOf(r, {2}));
        ASSERT_NE(AssignOf(r, 1), nullptr);
        EXPECT_FALSE(AssignOf(r, 1)->NeedsRender) << "a sway out of light A's reach re-rendered it";
    }
}

TEST(PointShadowAtlasPlannerL1b, SwayInALightsReachRefreshesItEveryFrame)
{
    // The swaying tree moves the shadow of the light that reaches it on every
    // frame, so that light renders on every frame of the sway.
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr GameEngine::uint64 kWorld = 4;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    const PlanResult first = PlanSwayFrame(rs, kWorld, planner, c, frame++);
    planner.RecordDeformingCasterReach(SlotMaskOf(first, {2}));

    for (int swayFrame = 0; swayFrame < kSwayFrames; ++swayFrame)
    {
        const PlanResult r = PlanSwayFrame(rs, kWorld, planner, c, frame++);
        planner.RecordDeformingCasterReach(SlotMaskOf(r, {2}));
        ASSERT_NE(AssignOf(r, 2), nullptr);
        EXPECT_TRUE(AssignOf(r, 2)->NeedsRender) << "light B froze the shadow of a swaying tree";
        EXPECT_EQ(AssignOf(r, 2)->DirtyCause, PointShadowDirtyCause::CasterMoved);
    }
}

TEST(PointShadowAtlasPlannerL1b, ANewDeformingCasterSetRefreshesEveryLightOnce)
{
    // A producer can add a swaying tree and post no caster change: the changed
    // set of the view's deforming casters makes every light test its reach again.
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr GameEngine::uint64 kWorld = 4;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    const PlanResult first = PlanSwayFrame(rs, kWorld, planner, c, frame++, {.DeformingCasterSet = 1u});
    planner.RecordDeformingCasterReach(SlotMaskOf(first, {2}));
    ASSERT_FALSE(AssignOf(PlanSwayFrame(rs, kWorld, planner, c, frame++, {.DeformingCasterSet = 1u}), 1)
                     ->NeedsRender);

    const PlanResult joined = PlanSwayFrame(rs, kWorld, planner, c, frame++, {.DeformingCasterSet = 2u});
    planner.RecordDeformingCasterReach(SlotMaskOf(joined, {1, 2}));
    EXPECT_TRUE(AssignOf(joined, 1)->NeedsRender) << "a tree that joined near light A left its map stale";

    const PlanResult after = PlanSwayFrame(rs, kWorld, planner, c, frame++, {.DeformingCasterSet = 2u});
    EXPECT_TRUE(AssignOf(after, 1)->NeedsRender) << "light A froze the shadow of the tree that joined";
}

TEST(PointShadowAtlasPlannerL1b, ALargerDeformationMarginMakesEveryLightTestItsReachAgain)
{
    // A wider sway can bring a tree's tips into a light's range with no caster
    // change: a new margin revision counts every slot as holding a deforming caster.
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr GameEngine::uint64 kWorld = 4;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    const PlanResult first = PlanSwayFrame(rs, kWorld, planner, c, frame++);
    planner.RecordDeformingCasterReach(SlotMaskOf(first, {2}));
    ASSERT_FALSE(AssignOf(PlanSwayFrame(rs, kWorld, planner, c, frame++), 1)->NeedsRender);

    const PlanResult wider = PlanSwayFrame(rs, kWorld, planner, c, frame++, {.DeformationMarginRevision = 1u});
    EXPECT_TRUE(AssignOf(wider, 1)->NeedsRender) << "a wider sway left light A's map without the tips";
}

TEST(PointShadowAtlasPlannerL1b, AMovedSwayingTreeRefreshesALightItReachesOnEverySwayFrame)
{
    // A producer posts the sphere of a tree it moves into light A's range. Light A
    // renders, records the tree, and then refreshes on every frame of the sway.
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr GameEngine::uint64 kWorld = 4;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    const PlanResult first = PlanSwayFrame(rs, kWorld, planner, c, frame++);
    planner.RecordDeformingCasterReach(SlotMaskOf(first, {2}));
    ASSERT_FALSE(AssignOf(PlanSwayFrame(rs, kWorld, planner, c, frame++), 1)->NeedsRender);

    const ShadowCasterChangeSphere moved{{25.0f, 0.0f, 0.0f}, 22.0f}; // from x=48 to x=2
    const PlanResult arrival =
        PlanSwayFrame(rs, kWorld, planner, c, frame++, {.Moved = std::span(&moved, 1u)});
    planner.RecordDeformingCasterReach(SlotMaskOf(arrival, {1, 2}));
    EXPECT_TRUE(AssignOf(arrival, 1)->NeedsRender) << "the tree moved into light A's range";

    for (int swayFrame = 0; swayFrame < kSwayFrames; ++swayFrame)
    {
        const PlanResult r = PlanSwayFrame(rs, kWorld, planner, c, frame++);
        planner.RecordDeformingCasterReach(SlotMaskOf(r, {1, 2}));
        EXPECT_TRUE(AssignOf(r, 1)->NeedsRender) << "light A froze the shadow of the tree that moved in";
    }
}

TEST(PointShadowAtlasPlannerL1b, SwayRefreshesALightWhoseReachWasNotRecorded)
{
    // A render that records no reach counts as reaching a deforming caster, also
    // after an earlier record said no caster reached the light.
    GameEngine::Engine::Renderer::RenderServices rs;
    constexpr GameEngine::uint64 kWorld = 4;
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    PlanSwayFrame(rs, kWorld, planner, c, frame++);

    const PlanResult r = PlanSwayFrame(rs, kWorld, planner, c, frame++);
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_TRUE(AssignOf(r, 2)->NeedsRender);

    // Light A records no reach, then renders for its own move and records nothing.
    planner.RecordDeformingCasterReach(0u);
    ASSERT_FALSE(AssignOf(PlanSwayFrame(rs, kWorld, planner, c, frame++), 1)->NeedsRender);
    std::vector<Candidate> movedA = c;
    movedA[0] = CandidateAt(1, 1.0f, 0.0f, 0.0f, 5.0f, 0xA3);
    ASSERT_TRUE(AssignOf(PlanSwayFrame(rs, kWorld, planner, movedA, frame++), 1)->NeedsRender);
    EXPECT_TRUE(AssignOf(PlanSwayFrame(rs, kWorld, planner, movedA, frame++), 1)->NeedsRender)
        << "a render without a record must count as holding a deforming caster";
}

TEST(PointShadowAtlasPlannerL1b, DeformingCasterReachesALightThroughItsDeformationMargin)
{
    using GameEngine::Engine::Renderer::FindSlotsReachedByDeformingCasters;
    using GameEngine::Engine::Renderer::PointShadowLightReach;
    // A tree of bounds radius 1 at x=8, scaled 2x, whose wind moves a vertex by
    // up to 0.5 local meters: it reaches 1 + 0.5 x 2 = 2 m from its center.
    GameEngine::Rendering::GPUInstance tree{};
    tree.transform = GameEngine::Mathematics::MakeScale({2.0f, 2.0f, 2.0f});
    tree.boundingCenter = {8.0f, 0.0f, 0.0f};
    tree.boundingRadius = 1.0f;
    tree.materialIndex = 1u;
    const std::vector<GameEngine::Rendering::GPUInstance> instances{GameEngine::Rendering::GPUInstance{}, tree};
    const std::vector<uint32_t> casters{1u};
    const std::vector<float> margins{0.0f, 0.5f};

    // Light slot 2 at the origin with range 6.5 meets the widened tree only
    // (8 - 2 = 6 < 6.5 < 8 - 1 = 7); light slot 5 at x=-10 meets nothing.
    const std::vector<PointShadowLightReach> lights{{2u, {{0.0f, 0.0f, 0.0f}, 6.5f}},
                                                    {5u, {{-10.0f, 0.0f, 0.0f}, 6.5f}}};
    EXPECT_EQ(FindSlotsReachedByDeformingCasters(casters, instances, margins, lights), 1u << 2u);
    EXPECT_EQ(FindSlotsReachedByDeformingCasters(casters, instances, std::vector<float>{0.0f, 0.0f}, lights), 0u)
        << "without the margin the tree's bounds stop at 7 m";
    EXPECT_EQ(FindSlotsReachedByDeformingCasters({}, instances, margins, lights), 0u);
}

TEST(PointShadowAtlasPlannerL1b, ASkinnedDeformingCasterReachesALightThroughItsPoseSlack)
{
    using GameEngine::Engine::Renderer::FindSlotsReachedByDeformingCasters;
    using GameEngine::Engine::Renderer::PointShadowLightReach;
    // A caster of bounds radius 1 at x=8: a skinned pose reaches 1.5 m from its center.
    std::vector<GameEngine::Rendering::GPUInstance> instances(1);
    GameEngine::Rendering::GPUInstance& caster = instances[0];
    caster.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    caster.boundingCenter = {8.0f, 0.0f, 0.0f};
    caster.boundingRadius = 1.0f;
    const std::vector<uint32_t> casters{0u};

    // The light's range of 6.75 meets the posed caster only (8 - 1.5 = 6.5 < 6.75 < 8 - 1 = 7).
    const std::vector<PointShadowLightReach> lights{{2u, {{0.0f, 0.0f, 0.0f}, 6.75f}}};
    EXPECT_EQ(FindSlotsReachedByDeformingCasters(casters, instances, {}, lights), 0u)
        << "a rigid caster's bounds stop at 7 m";
    caster.skinPaletteOffset = 64u;
    EXPECT_EQ(FindSlotsReachedByDeformingCasters(casters, instances, {}, lights), 1u << 2u)
        << "a skinned caster reaches the light through its pose slack";
}

TEST(PointShadowAtlasPlannerL1b, AChangeHoldsTheReachOfItsPreviousRow)
{
    // A caster that loses its palette or its swaying material shrinks its reach from 1.5 m
    // to 1 m: the change still holds the shadow that the previous row drew.
    using GameEngine::Engine::Renderer::AppendCasterRowChange;
    GameEngine::Rendering::GPUInstance rigid{};
    rigid.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    rigid.boundingRadius = 1.0f;
    rigid.flags = GameEngine::Rendering::kInstanceFlagCastsShadows;
    const std::vector<float> margins{0.0f, 0.5f};

    GameEngine::Rendering::GPUInstance skinned = rigid;
    skinned.skinPaletteOffset = 64u;
    GameEngine::Rendering::GPUInstance swaying = rigid;
    swaying.materialIndex = 1u;

    std::vector<ShadowCasterChangeSphere> changes;
    AppendCasterRowChange(&skinned, rigid, margins, changes);
    AppendCasterRowChange(&swaying, rigid, margins, changes);
    ASSERT_EQ(changes.size(), 2u);
    EXPECT_FLOAT_EQ(changes[0].Radius, 1.5f) << "the skinned row's pose slack";
    EXPECT_FLOAT_EQ(changes[1].Radius, 1.5f) << "the swaying row's deformation margin";
}

TEST(PointShadowAtlasPlannerL1b, AProducerRowWriteNamesTheCasterItMoved)
{
    // A producer outside the extraction (the tree generator) rewrites its rows on
    // every frame: only a row with other bounds is a change, and its sphere holds
    // the old place, the new place and the sway.
    using GameEngine::Engine::Renderer::AppendCasterRowChange;
    GameEngine::Rendering::GPUInstance rest{};
    rest.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    rest.boundingCenter = {48.0f, 0.0f, 0.0f};
    rest.boundingRadius = 1.0f;
    rest.materialIndex = 1u;
    rest.flags = GameEngine::Rendering::kInstanceFlagCastsShadows;
    const std::vector<float> margins{0.0f, 0.5f};

    std::vector<ShadowCasterChangeSphere> changes;
    AppendCasterRowChange(&rest, rest, margins, changes);
    EXPECT_TRUE(changes.empty()) << "a row written again unchanged is no caster change";

    GameEngine::Rendering::GPUInstance moved = rest;
    moved.boundingCenter = {2.0f, 0.0f, 0.0f};
    AppendCasterRowChange(&rest, moved, margins, changes);
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_DOUBLE_EQ(changes[0].Center.X, 25.0);
    EXPECT_FLOAT_EQ(changes[0].Radius, 23.0f + 1.5f) << "half the move plus the swaying radius";

    AppendCasterRowChange(nullptr, moved, margins, changes);
    ASSERT_EQ(changes.size(), 2u) << "a new row is a caster change";
    EXPECT_FLOAT_EQ(changes[1].Radius, 1.5f);

    GameEngine::Rendering::GPUInstance hidden = moved;
    hidden.flags = 0u;
    GameEngine::Rendering::GPUInstance hiddenMoved = hidden;
    hiddenMoved.boundingCenter = {9.0f, 0.0f, 0.0f};
    AppendCasterRowChange(&hidden, hiddenMoved, margins, changes);
    EXPECT_EQ(changes.size(), 2u) << "a row that casts no shadow changes no shadow";
}

TEST(PointShadowAtlasPlannerL1b, ARowWriteNamesTheCasterWhenAFieldThatAShadowPassReadsChanged)
{
    // Each field that the shadow depth passes, the shadow culling or the caster sphere read
    // makes a row write a caster change by itself. The motion vectors read the previous
    // transform and the skinning reads the runtime id: a change of those alone is none.
    using GameEngine::Engine::Renderer::AppendCasterRowChange;
    using Row = GameEngine::Rendering::GPUInstance;
    struct FieldEdit
    {
        const char* Field;
        void (*Edit)(Row&);
    };
    const FieldEdit readFields[] = {
        {"transform", [](Row& row) { row.transform.Data()[12] += 1.0f; }},
        {"sectorPacked[0]", [](Row& row) { row.sectorPacked[0] += 1u; }},
        {"sectorPacked[1]", [](Row& row) { row.sectorPacked[1] += 1u; }},
        {"boundingCenter", [](Row& row) { row.boundingCenter.z += 1.0f; }},
        {"boundingRadius", [](Row& row) { row.boundingRadius += 1.0f; }},
        {"meshIndex", [](Row& row) { row.meshIndex += 1u; }},
        {"materialIndex", [](Row& row) { row.materialIndex = 0u; }},
        {"flags", [](Row& row) { row.flags |= GameEngine::Rendering::kInstanceFlagDepthDoubleSided; }},
        {"lodBias", [](Row& row) { row.lodBias += 1.0f; }},
        {"skinPaletteOffset", [](Row& row) { row.skinPaletteOffset += 3u; }},
        {"renderLayerMask", [](Row& row) { row.renderLayerMask = 1u << 2u; }},
        {"normalMatrixCol0", [](Row& row) { row.normalMatrixCol0.z += 1.0f; }},
        {"normalMatrixCol1", [](Row& row) { row.normalMatrixCol1.x += 1.0f; }},
        {"normalMatrixCol2", [](Row& row) { row.normalMatrixCol2.y += 1.0f; }},
        {"custom0.xyz", [](Row& row) { row.custom0.y = 0.5f; }},
        {"custom0.w", [](Row& row) { row.custom0.w = 0.5f; }},
    };
    const FieldEdit unreadFields[] = {
        {"prevTransform", [](Row& row) { row.prevTransform.Data()[12] += 1.0f; }},
        {"runtimeId", [](Row& row) { row.runtimeId += 1u; }},
    };

    Row rest{};
    rest.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    rest.prevTransform = rest.transform;
    rest.normalMatrixCol0 = {1.0f, 0.0f, 0.0f};
    rest.normalMatrixCol1 = {0.0f, 1.0f, 0.0f, 0.0f};
    rest.normalMatrixCol2 = {0.0f, 0.0f, 1.0f, 0.0f};
    rest.boundingCenter = {4.0f, 0.0f, 0.0f};
    rest.boundingRadius = 1.0f;
    rest.meshIndex = 2u;
    rest.materialIndex = 1u;
    rest.flags = GameEngine::Rendering::kInstanceFlagCastsShadows;
    rest.lodBias = 0.0f;
    rest.skinPaletteOffset = 64u;
    rest.runtimeId = 5u;
    const std::vector<float> margins{0.0f, 0.5f};

    std::vector<ShadowCasterChangeSphere> changes;
    AppendCasterRowChange(&rest, rest, margins, changes);
    ASSERT_TRUE(changes.empty()) << "a row written again unchanged is no caster change";
    for (const FieldEdit& edit : readFields)
    {
        Row written = rest;
        edit.Edit(written);
        changes.clear();
        AppendCasterRowChange(&rest, written, margins, changes);
        EXPECT_EQ(changes.size(), 1u) << "a shadow pass reads " << edit.Field;
    }
    for (const FieldEdit& edit : unreadFields)
    {
        Row written = rest;
        edit.Edit(written);
        changes.clear();
        AppendCasterRowChange(&rest, written, margins, changes);
        EXPECT_TRUE(changes.empty()) << "no shadow pass reads " << edit.Field;
    }
}

namespace
{
using GameEngine::Engine::Renderer::ShadowCasterChanges;
using GameEngine::Engine::Renderer::ShadowCasterChangeStage;

constexpr GameEngine::uint64 kStagedWorld = 4;
constexpr int kSpheresPerProducer = 60; // two producers stay under the 128-sphere cap

// Posts the spheres of producer `producer` one at a time, so two producers interleave.
void PostProducerSpheres(ShadowCasterChangeStage& stage, int producer)
{
    for (int index = 0; index < kSpheresPerProducer; ++index)
    {
        const ShadowCasterChangeSphere sphere{{static_cast<float>(producer * 1000 + index), 0.0f, 0.0f}, 1.0f};
        stage.Post(kStagedWorld, std::span(&sphere, 1u));
    }
}
} // namespace

TEST(PointShadowAtlasPlannerL1b, TwoProducersPostingFromTwoWorkersJoinEveryChangeInOneOrder)
{
    // The render extraction and the tree generator post from one extraction wave on two
    // workers. Each owns its stage, and the join takes the stages in creation order, so
    // every change arrives and the joined list is the same on every frame.
    constexpr int kFrames = 300;
    JobSystem::WorkStealingThreadPool pool(2);
    ShadowCasterChanges changes;
    const std::shared_ptr<ShadowCasterChangeStage> first = changes.CreateStage();
    const std::shared_ptr<ShadowCasterChangeStage> second = changes.CreateStage();
    for (int frame = 0; frame < kFrames; ++frame)
    {
        JobSystem::JobCounter posts;
        pool.Run([&second] { PostProducerSpheres(*second, 2); }, posts);
        pool.Run([&first] { PostProducerSpheres(*first, 1); }, posts);
        pool.Wait(posts);
        changes.JoinStages();
        const auto joined = changes.ReadChanges(kStagedWorld);
        ASSERT_FALSE(joined.Unbounded) << "frame " << frame;
        ASSERT_EQ(joined.Spheres.size(), static_cast<size_t>(2 * kSpheresPerProducer)) << "frame " << frame;
        for (int index = 0; index < 2 * kSpheresPerProducer; ++index)
        {
            const int producer = index < kSpheresPerProducer ? 1 : 2;
            const float expected = static_cast<float>(producer * 1000 + index % kSpheresPerProducer);
            ASSERT_EQ(joined.Spheres[static_cast<size_t>(index)].Center.X, expected)
                << "frame " << frame << " sphere " << index;
        }
        changes.CloseAll();
    }
}

TEST(PointShadowAtlasPlannerL1b, CloseAllJoinsAChangeThatNoBatchKeyBuildJoined)
{
    // A frame without a batch-key build (no device) joins nothing; the next frame's
    // CloseAll joins the staged change before any read.
    ShadowCasterChanges changes;
    const std::shared_ptr<ShadowCasterChangeStage> stage = changes.CreateStage();
    PostProducerSpheres(*stage, 1);
    changes.CloseAll();
    const auto joined = changes.ReadChanges(kStagedWorld);
    ASSERT_EQ(joined.Spheres.size(), static_cast<size_t>(kSpheresPerProducer));
    EXPECT_EQ(joined.Spheres[0].Center.X, 1000.0f);
}

TEST(PointShadowAtlasPlannerL1b, AReleasedStagesChangeIsDroppedAtTheJoinWhileALiveStagesChangeJoins)
{
    // A producer constructed and destroyed again and again (a schedule rebuild, a play
    // session): a change it staged before its release is dropped at the next join, while
    // a live producer's change still joins.
    constexpr int kProducerLifetimes = 100;
    ShadowCasterChanges changes;
    const std::shared_ptr<ShadowCasterChangeStage> live = changes.CreateStage();
    for (int lifetime = 0; lifetime < kProducerLifetimes; ++lifetime)
    {
        const std::shared_ptr<ShadowCasterChangeStage> released = changes.CreateStage();
        PostProducerSpheres(*released, 2);
    }
    PostProducerSpheres(*live, 1);
    changes.JoinStages();
    const auto joined = changes.ReadChanges(kStagedWorld);
    ASSERT_EQ(joined.Spheres.size(), static_cast<size_t>(kSpheresPerProducer))
        << "a released producer's stage still joined its changes";
    EXPECT_EQ(joined.Spheres[0].Center.X, 1000.0f);
}

TEST(PointShadowAtlasPlannerL1b, StagesJoinInTheOrderTheyWereMadeAfterOneIsReleased)
{
    // One frame's input gives one order, whatever producers came and went: after the
    // first stage is released, the second stage's changes still join before the third's.
    ShadowCasterChanges changes;
    std::shared_ptr<ShadowCasterChangeStage> first = changes.CreateStage();
    const std::shared_ptr<ShadowCasterChangeStage> second = changes.CreateStage();
    const std::shared_ptr<ShadowCasterChangeStage> third = changes.CreateStage();
    first.reset();
    PostProducerSpheres(*second, 2);
    PostProducerSpheres(*third, 3);
    changes.JoinStages();
    const auto joined = changes.ReadChanges(kStagedWorld);
    ASSERT_EQ(joined.Spheres.size(), static_cast<size_t>(2 * kSpheresPerProducer));
    EXPECT_EQ(joined.Spheres[0].Center.X, 2000.0f) << "the third stage joined before the second";
    EXPECT_EQ(joined.Spheres[kSpheresPerProducer].Center.X, 3000.0f);
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
namespace
{
// Reads a world while its producer's staged change still waits for the join.
void ReadBeforeTheJoin()
{
    ShadowCasterChanges changes;
    const ShadowCasterChangeSphere sphere{{1.0f, 0.0f, 0.0f}, 1.0f};
    const std::shared_ptr<ShadowCasterChangeStage> stage = changes.CreateStage();
    stage->Post(kStagedWorld, std::span(&sphere, 1u));
    changes.ReadChanges(kStagedWorld);
}
} // namespace

TEST(PointShadowAtlasPlannerL1bDeathTest, AReadWhileAStagedChangeWaitsAsserts)
{
    // A read before the join would hand out an advance without the staged change.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(ReadBeforeTheJoin(), "join the staged caster changes");
}
#endif

TEST(PointShadowAtlasPlannerL1b, UnattributedChangeDirtiesEveryLight)
{
    // Full-lane frames / vertex-mod casters / overflow publish no spheres: the
    // pre-L1b world-scoped behavior is the explicit fallback.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    planner.Plan(c, 4u, 0u, frame++, Cache(5));

    auto r = planner.Plan(c, 4u, 0u, frame++, Cache(6)); // Unattributed defaults true
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_TRUE(AssignOf(r, 2)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1b, EpochJumpGlobalizesDespiteAttribution)
{
    // The sphere list explains exactly ONE epoch step. A planner that missed an
    // epoch (inactive view) cannot trust the list for the steps it never saw.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    planner.Plan(c, 4u, 0u, frame++, Cache(5));

    const ShadowCasterChangeSphere farFromBoth{{50.0f, 0.0f, 0.0f}, 1.0f};
    auto r = planner.Plan(c, 4u, 0u, frame++, CacheAttributed(7, {&farFromBoth, 1}));
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_TRUE(AssignOf(r, 2)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1b, AttributedEmptyListKeepsAllCached)
{
    // A bump whose only instance changes were non-casters publishes an attributed
    // EMPTY list: no light's shadow depth can have changed, so none re-render.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto c = TwoFarLights();
    planner.Plan(c, 4u, 0u, frame++, Cache(5));

    auto r = planner.Plan(c, 4u, 0u, frame++, CacheAttributed(6, {}));
    EXPECT_FALSE(AssignOf(r, 1)->NeedsRender);
    EXPECT_FALSE(AssignOf(r, 2)->NeedsRender);
}

TEST(PointShadowAtlasPlannerL1b, LightOwnMovementStillReRenders)
{
    // L1b must not weaken the L1a content key: the light itself moving re-renders
    // its faces via ContentChanged even when no caster sphere is anywhere near.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    planner.Plan(std::vector<Candidate>{CandidateAt(1, 0.0f, 0.0f, 0.0f, 5.0f, 0xA1)}, 4u, 0u,
                 frame++, Cache(5));

    auto r = planner.Plan(std::vector<Candidate>{CandidateAt(1, 1.0f, 0.0f, 0.0f, 5.0f, 0xA2)},
                          4u, 0u, frame++, Cache(5));
    EXPECT_TRUE(AssignOf(r, 1)->NeedsRender);
    EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::ContentChanged);
}

TEST(PointShadowAtlasPlannerL1b, ReturningLightReRendersWhenEpochAdvancedWhileAbsent)
{
    // The reap + reseed couple: Plan() erases state for lights absent from the
    // candidate list, and a returning light reseeds its relevant epoch at the
    // CURRENT value — so a change that landed while it was away must surface as
    // a re-render, never as a stale cached map. This is the invariant a future
    // "keep LightState for absent lights" optimization would silently break.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto both = TwoFarLights();
    planner.Plan(both, 4u, 0u, frame++, Cache(5)); // FirstRender both
    planner.Plan(both, 4u, 0u, frame++, Cache(5)); // cached both

    // B drops out of candidacy for a frame during which the epoch advances,
    // attributed to a change inside B's range (which B never saw).
    const std::vector<Candidate> onlyA{both[0]};
    const ShadowCasterChangeSphere nearB{{102.0f, 0.0f, 0.0f}, 1.0f};
    planner.Plan(onlyA, 4u, 0u, frame++, CacheAttributed(6, {&nearB, 1}));

    // B returns: whatever the surfaced cause, it must NOT serve the stale map.
    auto r = planner.Plan(both, 4u, 0u, frame++, Cache(6));
    ASSERT_NE(AssignOf(r, 2), nullptr);
    EXPECT_TRUE(AssignOf(r, 2)->NeedsRender)
        << "light returned after an epoch advance while absent and served a stale shadow map";
}

TEST(PointShadowAtlasPlannerL1b, ReturningLightStaysCachedWhenNothingChangedWhileAbsent)
{
    // Twin of the above: absence with NO epoch advance must not cost a re-render
    // on return — that reuse is the designed win of the render cache.
    PointShadowAtlasPlanner planner;
    uint64_t frame = 0;
    const auto both = TwoFarLights();
    planner.Plan(both, 4u, 0u, frame++, Cache(5));
    planner.Plan(both, 4u, 0u, frame++, Cache(5));

    const std::vector<Candidate> onlyA{both[0]};
    planner.Plan(onlyA, 4u, 0u, frame++, Cache(5));

    auto r = planner.Plan(both, 4u, 0u, frame++, Cache(5));
    ASSERT_NE(AssignOf(r, 2), nullptr);
    EXPECT_FALSE(AssignOf(r, 2)->NeedsRender)
        << "unchanged world: a light re-admitted to its old slot should reuse its cached map";
}

// ───────────────────── far from the origin ─────────────────────

namespace
{
using GameEngine::Engine::Renderer::EnclosingCasterSphere;
using GameEngine::Engine::Renderer::ShadowCasterChangeSource;
using GameEngine::Engine::Renderer::HashPointShadowContent;
using GameEngine::Mathematics::WorldPosition;

// A shadow-casting row at an exact world position: its sector and its fp32 offset in it.
GameEngine::Rendering::GPUInstance CasterRowAt(const WorldPosition& center, float radius)
{
    GameEngine::Mathematics::Vector3Int sector;
    GameEngine::Mathematics::Vector3 local;
    center.ToSector(sector, local);
    GameEngine::Rendering::GPUInstance row{};
    row.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    row.boundingCenter = local;
    row.boundingRadius = radius;
    row.flags = GameEngine::Rendering::kInstanceFlagCastsShadows;
    GameEngine::Rendering::PackSector(sector.x, sector.y, sector.z, row.sectorPacked[0], row.sectorPacked[1]);
    return row;
}

// The layout of the far tests near the origin (sector (0,0,0)) and 300 km out (sector (293, 0, 293)).
// At 300 km fp32 steps by 31.25 mm, and the offsets below are off that grid.
const WorldPosition kNearBase{100.0, 2.0, 100.0};
const WorldPosition kFarBase{300000.0, 2.0, 300000.0};
} // namespace

// A caster moves 5 mm into a point light's reach 300 km out, and the light re-renders, as near the origin.
// Light x = 300000.015 (fp32: 300000.0), reach 4 m + 0.51 m; the caster moves from x = 300004.516 to 300004.521
// (both fp32: 300004.53125). Exact, the change sphere meets the reach by 9 mm.
TEST(PointShadowAtlasPlannerFarFromOrigin, ACasterThatMovesIntoReachRendersTheLight)
{
    constexpr float kRange = 4.0f;
    constexpr float kCasterRadius = 0.51f;
    for (const WorldPosition& base : {kNearBase, kFarBase})
    {
        PointShadowAtlasPlanner planner;
        uint64_t frame = 0;
        Candidate light = MakeCandidate(1, 300.0f, 0u, 1024u, 0u, 0xA1);
        light.Influence = {WorldPosition{base.X + 0.015, base.Y, base.Z}, kRange};
        const std::vector<Candidate> lights{light};
        planner.Plan(lights, 4u, 0u, frame++, Cache(5));
        planner.Plan(lights, 4u, 0u, frame++, Cache(5));

        const auto previous = CasterRowAt(WorldPosition{base.X + 4.516, base.Y, base.Z}, kCasterRadius);
        const auto current = CasterRowAt(WorldPosition{base.X + 4.521, base.Y, base.Z}, kCasterRadius);
        const ShadowCasterChangeSphere sphere =
            EnclosingCasterSphere(previous, current, ShadowCasterChangeSource::Transform, {});
        const auto r = planner.Plan(lights, 4u, 0u, frame++, CacheAttributed(6, {&sphere, 1}));
        ASSERT_NE(AssignOf(r, 1), nullptr);
        EXPECT_TRUE(AssignOf(r, 1)->NeedsRender) << "light at x = " << base.X + 0.015;
        EXPECT_EQ(AssignOf(r, 1)->DirtyCause, PointShadowDirtyCause::CasterMoved);
    }
}

// The change sphere of a caster 300 km out lies at the exact midpoint of its two poses, within 0.1 mm.
TEST(PointShadowAtlasPlannerFarFromOrigin, TheChangeSphereHoldsTheExactMidpoint)
{
    for (const WorldPosition& base : {kNearBase, kFarBase})
    {
        const auto previous = CasterRowAt(WorldPosition{base.X + 4.516, base.Y, base.Z + 0.007}, 0.5f);
        const auto current = CasterRowAt(WorldPosition{base.X + 4.521, base.Y, base.Z + 0.011}, 0.5f);
        const ShadowCasterChangeSphere sphere =
            EnclosingCasterSphere(previous, current, ShadowCasterChangeSource::Transform, {});
        EXPECT_NEAR(sphere.Center.X, base.X + 4.5185, 1e-4) << "caster at x = " << base.X;
        EXPECT_NEAR(sphere.Center.Y, base.Y, 1e-4) << "caster at x = " << base.X;
        EXPECT_NEAR(sphere.Center.Z, base.Z + 0.009, 1e-4) << "caster at x = " << base.X;
        EXPECT_NEAR(sphere.Radius, 0.5 + 0.5 * std::sqrt(0.005 * 0.005 + 0.004 * 0.004), 1e-4);
    }
}

// A point light that moves by 5 mm 300 km out changes its cache key, so its tile renders again, as near the
// origin. A light that does not move keeps its key. At 300 km both x = 300000.002 and 300000.007 round to
// the fp32 300000.0.
TEST(PointShadowAtlasPlannerFarFromOrigin, ALightThatMovesFiveMillimetersChangesItsKey)
{
    constexpr float kRange = 4.0f;
    constexpr uint8_t kFaces = 0x3Fu;
    constexpr uint32_t kLayers = 1u;
    for (const WorldPosition& base : {kNearBase, kFarBase})
    {
        const WorldPosition light{base.X + 0.002, base.Y, base.Z};
        const WorldPosition moved{base.X + 0.007, base.Y, base.Z};
        EXPECT_EQ(HashPointShadowContent(light, kRange, kFaces, kLayers),
                  HashPointShadowContent(light, kRange, kFaces, kLayers));
        EXPECT_NE(HashPointShadowContent(light, kRange, kFaces, kLayers),
                  HashPointShadowContent(moved, kRange, kFaces, kLayers))
            << "light at x = " << light.X;
    }
}
