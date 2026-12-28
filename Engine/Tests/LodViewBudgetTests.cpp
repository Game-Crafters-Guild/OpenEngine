// Per-view-class LOD error budgets: the override layered over the global
// SSE budget, resolved by view class (Rendering::ViewPurpose).
//
// These drive the REAL production function, RenderServices::ComputeViewSseScales
// — the one ShadowMapRenderFeature folds into the cascade static-cache key and
// the one ViewLodPolicy feeds to the scatter — rather than the pure helper
// alone, because the thing that can actually break is the class lookup, not the
// arithmetic.
//
// Expected values are computed from first principles (2*budgetPx/viewportH, the
// definition in MeshLODThresholds.h's header comment) instead of by calling
// LodSseThresholdToCoverage. Deriving the expectation from the function under
// test would pass no matter what that function did.

#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "MeshLevelZeroBox.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/GPUScene.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>

namespace gr = GameEngine::Rendering;
using GameEngine::Engine::Renderer::RenderServices;

namespace
{
// No view publishes a world-pass height in these tests, so every view falls back
// to kLodSseFallbackViewportH inside the conversion — fixed and known, which is
// what lets the expectations below be written out longhand.
constexpr float kFallbackH = static_cast<float>(gr::kLodSseFallbackViewportH);

float ExpectedScale(float budgetPx)
{
    return 2.0f * budgetPx / kFallbackH;
}

gr::ViewId MakeView(RenderServices& rs, const char* name, gr::ViewPurpose purpose)
{
    return rs.Views().AllocateView(name, rs.Views().AllocateCamera(name), purpose);
}
} // namespace

// --- The pure resolver -------------------------------------------------------

TEST(LodViewBudgetResolve, DisabledReturnsTheGlobalBudgetUnchanged)
{
    gr::LodViewBudgetOverride budget;
    budget.Enabled = false;
    // A stale percent must not leak through a disabled override: this is the
    // difference between "disabled" and "100%", and only this asserts it.
    budget.BudgetPercent = 50.0f;
    EXPECT_FLOAT_EQ(gr::ResolveLodBudgetPx(10.0f, budget), 10.0f);
}

TEST(LodViewBudgetResolve, EnabledScalesByPercent)
{
    gr::LodViewBudgetOverride budget;
    budget.Enabled = true;
    budget.BudgetPercent = 50.0f;
    EXPECT_FLOAT_EQ(gr::ResolveLodBudgetPx(10.0f, budget), 5.0f);
    budget.BudgetPercent = 200.0f;
    EXPECT_FLOAT_EQ(gr::ResolveLodBudgetPx(10.0f, budget), 20.0f);
    budget.BudgetPercent = 100.0f;
    EXPECT_FLOAT_EQ(gr::ResolveLodBudgetPx(10.0f, budget), 10.0f);
}

TEST(LodViewBudgetResolve, PercentClampsToTheSupportedRange)
{
    gr::LodViewBudgetOverride budget;
    budget.Enabled = true;
    budget.BudgetPercent = 1.0f; // below kMinLodBudgetPercent
    EXPECT_FLOAT_EQ(gr::ResolveLodBudgetPx(10.0f, budget),
                    10.0f * gr::kMinLodBudgetPercent / 100.0f);
    budget.BudgetPercent = 100000.0f; // above kMaxLodBudgetPercent
    EXPECT_FLOAT_EQ(gr::ResolveLodBudgetPx(10.0f, budget),
                    10.0f * gr::kMaxLodBudgetPercent / 100.0f);
}

// --- Where a level starts -----------------------------------------------------

// A unit-radius chain with an extent of 2: LOD3's switch point clamps to half of LOD2's and LOD4's to half of that.
// The sizes are written out from 2 * budget * switch point; at 400 rows (under the mesh's break-even height of 500)
// the mesh's coverage cap holds, 0.02 * 2 of the height per unit of switch point.
TEST(LodLevelStart, EachLevelStartsAtItsClampedSwitchPointAtTheGlobalBias)
{
    gr::GPUMesh row{};
    row.lodCount = 5u;
    row.lodFlags = 0xFu;
    row.lodCoverageScale = 0.5f; // a culling sphere twice as wide as LOD0's
    row.lodSseScaleCeil = gr::LodSseScaleCeil(1.0f, 2.0f);
    const float switchPoints[] = {12.5f, 5.0f, 2.5f, 2.5f};
    std::copy(std::begin(switchPoints), std::end(switchPoints), row.lodThreshold);

    GameEngine::Engine::Renderer::ViewLodPolicy policy;
    policy.SetDensityBudget(0.0f);
    const auto start = [&](uint32_t level, uint32_t heightPx) {
        return policy.LevelStartDiameterPx(
            row, level, heightPx, policy.SseScales(gr::LodSelectionMode::Sse, heightPx, 10.0f, 0.75f));
    };
    constexpr float kTolerancePx = 0.01f;
    EXPECT_NEAR(start(1u, 1080u), 250.0f, kTolerancePx);
    EXPECT_NEAR(start(2u, 1080u), 100.0f, kTolerancePx);
    EXPECT_NEAR(start(3u, 1080u), 50.0f, kTolerancePx);
    EXPECT_NEAR(start(4u, 1080u), 25.0f, kTolerancePx);
    EXPECT_NEAR(start(4u, 400u), 1.25f * 0.04f * 400.0f, kTolerancePx);
    EXPECT_EQ(start(5u, 1080u), 0.0f) << "the row holds no LOD5";

    policy.SetGlobalBias(1.0f);
    EXPECT_NEAR(start(4u, 1080u), 12.5f, kTolerancePx) << "a bias of 1 holds detail to half the size";
}

// A pose can let an inner layer show through a thinned outer one, and the generator measures the bind pose. So LOD2 and
// LOD3 of a skinned chain start at a fixed share of their size, however small their error and dense their triangles.
TEST(LodLevelStart, ASkinnedChainStartsItsFarLevelsWhereAPoseHidesTheirLoss)
{
    constexpr uint32_t kHeightPx = 1080;
    constexpr float kTolerancePx = 0.01f;
    constexpr float kSmallError = 0.001f;
    constexpr uint32_t kLevelTriangles[] = {40000, 20000, 10000, 4000};
    GameEngine::Mesh mesh;
    mesh.Vertices.resize(3);
    mesh.Vertices[1].Position[0] = 1.0f;
    mesh.Vertices[2].Position[1] = 1.0f;
    const auto triangles = [](uint32_t count) {
        GameEngine::Vector<uint32_t> indices(count * 3u);
        for (uint32_t index = 0; index < indices.size(); ++index)
            indices[index] = index % 3u;
        return indices;
    };
    mesh.Indices = triangles(kLevelTriangles[0]);
    for (uint32_t level = 1; level < std::size(kLevelTriangles); ++level)
    {
        mesh.ExtraLODs.push_back(triangles(kLevelTriangles[level]));
        mesh.ExtraLODErrors.push_back(kSmallError);
        mesh.ExtraLODSloppy.push_back(0u);
    }
    GameEngine::TestUtils::SetLevelZeroBox(mesh);
    const float diameterPerExtent = std::sqrt(2.0f); // of the sphere about a unit square

    const GameEngine::Engine::Renderer::ViewLodPolicy policy;
    const auto start = [&](uint32_t level) {
        const gr::GPUMesh row = gr::MeshGPURegistry::BuildSelectionRow(mesh, gr::LodSelectionMode::Sse);
        return policy.LevelStartDiameterPx(
            row, level, kHeightPx, policy.SseScales(gr::LodSelectionMode::Sse, kHeightPx, 10.0f, 0.75f));
    };
    const float staticStartPx[] = {start(1u), start(2u), start(3u)};
    EXPECT_GT(staticStartPx[1], 100.0f) << "the triangles must start LOD2 early, or this proves nothing";

    mesh.Skinned = true;
    mesh.Joints0.assign(mesh.Vertices.size() * 4u, 0u);
    mesh.Weights0.assign(mesh.Vertices.size() * 4u, 0.25f);
    EXPECT_NEAR(start(1u), 7.5f / 0.04f * diameterPerExtent, kTolerancePx);
    EXPECT_NEAR(start(2u), 7.5f / 0.16f * diameterPerExtent, kTolerancePx);
    EXPECT_NEAR(start(3u), 7.5f / 0.64f * diameterPerExtent, kTolerancePx);
}

// --- Through ComputeViewSseScales -------------------------------------------

TEST(LodViewBudgetScales, NoOverrideSpendsTheGlobalBudgetInEveryClass)
{
    RenderServices rs;
    rs.SetLODErrorBudgetPx(10.0f);

    const gr::ViewId game = MakeView(rs, "Game", gr::ViewPurpose::Game);
    const gr::ViewId scene = MakeView(rs, "Scene", gr::ViewPurpose::EditorScene);

    // A fresh RenderServices must be byte-identical to the pre-override path:
    // all-disabled is the same renderer as no overrides at all.
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(game).Default, ExpectedScale(10.0f));
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(scene).Default, ExpectedScale(10.0f));
}

TEST(LodViewBudgetScales, DisabledOverrideFallsThroughToTheGlobalBudget)
{
    RenderServices rs;
    rs.SetLODErrorBudgetPx(10.0f);
    const gr::ViewId game = MakeView(rs, "Game", gr::ViewPurpose::Game);

    // Stored but off, with a percent that WOULD change the result if honoured.
    gr::LodViewBudgetOverride budget;
    budget.Enabled = false;
    budget.BudgetPercent = 200.0f;
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, budget);

    // MUTATION THAT MUST FAIL THIS: force-enable the override (drop the
    // `if (!classOverride.Enabled)` early-out in ResolveLodBudgetPx) and this
    // becomes ExpectedScale(20.0f).
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(game).Default, ExpectedScale(10.0f));
}

TEST(LodViewBudgetScales, PercentScalesExactlyTheTargetedClass)
{
    RenderServices rs;
    rs.SetLODErrorBudgetPx(10.0f);

    const gr::ViewId game = MakeView(rs, "Game", gr::ViewPurpose::Game);
    const gr::ViewId scene = MakeView(rs, "Scene", gr::ViewPurpose::EditorScene);
    const gr::ViewId preview = MakeView(rs, "Preview", gr::ViewPurpose::EditorPreview);

    gr::LodViewBudgetOverride budget;
    budget.Enabled = true;
    budget.BudgetPercent = 50.0f;
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, budget);

    // MUTATION THAT MUST FAIL THIS: apply the override to every class (index
    // the table with a constant instead of desc->purpose) and the Scene and
    // Preview expectations below break while the Game one still passes.
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(game).Default, ExpectedScale(5.0f));
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(scene).Default, ExpectedScale(10.0f));
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(preview).Default, ExpectedScale(10.0f));
}

TEST(LodViewBudgetScales, TwoClassesCarryDifferentBudgetsAtOnce)
{
    RenderServices rs;
    rs.SetLODErrorBudgetPx(10.0f);

    const gr::ViewId game = MakeView(rs, "Game", gr::ViewPurpose::Game);
    const gr::ViewId scene = MakeView(rs, "Scene", gr::ViewPurpose::EditorScene);

    gr::LodViewBudgetOverride coarse;
    coarse.Enabled = true;
    coarse.BudgetPercent = 200.0f;
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, coarse);

    gr::LodViewBudgetOverride fine;
    fine.Enabled = true;
    fine.BudgetPercent = 50.0f;
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::EditorScene, fine);

    // The shipped case: Game View coarser than Scene View in one session.
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(game).Default, ExpectedScale(20.0f));
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(scene).Default, ExpectedScale(5.0f));
}

TEST(LodViewBudgetScales, TheTightSkinnedScaleTracksTheOverrideToo)
{
    RenderServices rs;
    rs.SetLODErrorBudgetPx(10.0f);
    rs.SetLODSkinnedBudgetScale(0.5f);
    const gr::ViewId game = MakeView(rs, "Game", gr::ViewPurpose::Game);

    gr::LodViewBudgetOverride budget;
    budget.Enabled = true;
    budget.BudgetPercent = 50.0f;
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, budget);

    // The override scales the budget the skinned multiplier then tightens, so
    // characters keep their relationship to props inside the overridden class.
    const auto scales = rs.ComputeViewSseScales(game);
    EXPECT_FLOAT_EQ(scales.Default, ExpectedScale(5.0f));
    EXPECT_FLOAT_EQ(scales.Tight, ExpectedScale(2.5f));
}

TEST(LodViewBudgetScales, AnUnregisteredViewSpendsTheGlobalBudget)
{
    RenderServices rs;
    rs.SetLODErrorBudgetPx(10.0f);

    gr::LodViewBudgetOverride budget;
    budget.Enabled = true;
    budget.BudgetPercent = 400.0f;
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, budget);

    // No view with this id was ever allocated. ViewPurpose::Game is the ViewDesc
    // default, so a lookup that silently defaulted instead of reporting "absent"
    // would apply the Game override to a view that has no class at all.
    constexpr gr::ViewId kNeverAllocated = 4242u;
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(kNeverAllocated).Default, ExpectedScale(10.0f));
}

// The view's pixel budget is the detail dial of the density budget too: a class that spends half
// the budget allows twice the triangles per pixel. Mode Off draws LOD0, so it spends no density budget.
TEST(LodViewBudgetScales, TheDensityBudgetFollowsTheViewsPixelBudgetAndModeOffDropsIt)
{
    RenderServices rs;
    rs.SetLODErrorBudgetPx(10.0f);
    rs.GetViewLodPolicy().SetDensityBudget(0.25f);
    const gr::ViewId game = MakeView(rs, "Game", gr::ViewPurpose::Game);
    const gr::ViewId scene = MakeView(rs, "Scene", gr::ViewPurpose::EditorScene);

    gr::LodViewBudgetOverride budget;
    budget.Enabled = true;
    budget.BudgetPercent = 50.0f;
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, budget);

    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(game).DensityBudget, 0.5f);
    EXPECT_FLOAT_EQ(rs.ComputeViewSseScales(scene).DensityBudget, 0.25f);

    rs.GetMeshGPURegistry().SetLodSelectionMode(gr::LodSelectionMode::Off);
    EXPECT_EQ(rs.ComputeViewSseScales(game).DensityBudget, 0.0f);
    EXPECT_EQ(rs.ComputeViewSseScales(scene).DensityBudget, 0.0f);
}
