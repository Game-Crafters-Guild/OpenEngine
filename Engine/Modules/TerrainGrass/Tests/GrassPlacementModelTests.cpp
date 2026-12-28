#include "TerrainGrass/GrassClumpModel.h"
#include "TerrainGrass/GrassPlacementModel.h"
#include "TerrainGrass/TerrainGrassPlacementStats.h"
#include "Terrain/TerrainTypes.h"

#include "GlslShim.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>
#include <string>
#include <cmath>
#include <set>
#include <utility>
#include <vector>

// The placement model is the arithmetic the GPU runs, mirrored on the CPU so the budget fit and the
// dispatch extent are derived from the same slot counts the compute spawns. These tests pin the
// determinism contract, the scale-invariance claim, and the golden hash values a GLSL drift would
// break (grass_placement.glsl is the mirror; a change to one without the other reds this suite).

// The shared grass canopy block (Includes/terrain_grass_canopy.glsl), compiled from the shipped
// shader through GlslShim.h so the contact's occlusion parity is measured on the expressions that
// render.
namespace GrassCanopyShader
{
using namespace GameEngine::GlslShim;
#include "GrassCanopyExtracted.h"
} // namespace GrassCanopyShader

// The shipped pack and unpack of the instance's blade shape and per-blade random (grass_clump.glsl),
// on the placement model's hash, which is the GLSL hash's mirror.
namespace GrassBladeShapeShader
{
using namespace GameEngine::GlslShim;
using GameEngine::GlslShim::clamp;
using GameEngine::GlslShim::floor;
using GameEngine::GlslShim::fract;
using GameEngine::GlslShim::sqrt;
using GameEngine::TerrainGrass::GrassHashNext;
using GameEngine::TerrainGrass::GrassHashToUnit;
#include "GrassBladeShapeExtracted.h"
} // namespace GrassBladeShapeShader

// The shipped floor-band thinning (grass_placement.glsl), compiled through GlslShim.h so the CPU
// mirror is compared with the expression the plan kernel runs.
namespace GrassFloorThinningShader
{
using namespace GameEngine::GlslShim;
using GameEngine::GlslShim::max;
using GameEngine::GlslShim::min;
using GameEngine::GlslShim::sqrt;
#include "GrassFloorThinningExtracted.h"
} // namespace GrassFloorThinningShader

// The shipped packing of the blade wind record (grass_blade_wind.glsl): the wind kernel packs, the
// vertex stage unpacks.
namespace GrassBladeWindShader
{
using namespace GameEngine::GlslShim;
using GameEngine::GlslShim::clamp;
using GameEngine::GlslShim::cos;
using GameEngine::GlslShim::floor;
using GameEngine::GlslShim::fract;
using GameEngine::GlslShim::sin;
using GameEngine::TerrainGrass::kGrassGustLevels;
#include "GrassBladeWindExtracted.h"
} // namespace GrassBladeWindShader

// The shipped wind dispatch map (grass_placement.glsl): the plan kernel writes the group count, the wind
// kernel maps each invocation to its slot.
namespace GrassWindDispatchShader
{
using namespace GameEngine::GlslShim;
#include "GrassWindDispatchExtracted.h"
} // namespace GrassWindDispatchShader

namespace GameEngine::TerrainGrass
{
namespace
{

// Defaults read from the struct rather than repeating literals: a bare 8.0f here read as a
// statement about the shipped density, and went stale the moment that changed.
GrassPlacementParams MakeParams(float32 nearDensity = GrassPlacementParams{}.NearDensity,
                                float32 range = GrassPlacementParams{}.FarRadius,
                                float32 falloff = GrassPlacementParams{}.Falloff,
                                float32 seed = GrassPlacementParams{}.Seed)
{
    GrassPlacementParams p;
    p.NearDensity = nearDensity;
    p.FarRadius = range;
    p.Falloff = falloff;
    p.Seed = seed;
    return p;
}

} // namespace

// --- Determinism --------------------------------------------------------------------------------

TEST(GrassPlacementModel, SameSiteAndSeedProduceBitIdenticalBlades)
{
    for (int32 cellX : {-2048, -7, 0, 13, 100000})
    {
        for (uint32 slot : {0u, 1u, 63u, 511u})
        {
            const GrassSlotSample a = GrassSampleSlot(cellX, cellX / 3, slot, 3u);
            const GrassSlotSample b = GrassSampleSlot(cellX, cellX / 3, slot, 3u);
            EXPECT_EQ(a.CellU, b.CellU);
            EXPECT_EQ(a.CellV, b.CellV);
            EXPECT_EQ(a.Yaw01, b.Yaw01);
            EXPECT_EQ(a.ScaleRand, b.ScaleRand);
            EXPECT_EQ(a.WidthRand, b.WidthRand);
            EXPECT_EQ(a.MaskRand, b.MaskRand);
        }
    }
}

// The control for the test above: identical output for identical input is only meaningful if a
// different seed actually reshuffles the field.
TEST(GrassPlacementModel, ADifferentSeedMovesEssentiallyEveryBlade)
{
    constexpr uint32 kSamples = 512;
    uint32 moved = 0;
    for (uint32 slot = 0; slot < kSamples; ++slot)
    {
        const GrassSlotSample a = GrassSampleSlot(4, -9, slot, 3u);
        const GrassSlotSample b = GrassSampleSlot(4, -9, slot, 4u);
        if (a.CellU != b.CellU || a.CellV != b.CellV)
            ++moved;
    }
    EXPECT_EQ(moved, kSamples);
}

TEST(GrassPlacementModel, NeighbouringCellsDoNotShareTheirBladePattern)
{
    uint32 differing = 0;
    for (uint32 slot = 0; slot < 128; ++slot)
    {
        const GrassSlotSample a = GrassSampleSlot(0, 0, slot, 3u);
        const GrassSlotSample b = GrassSampleSlot(1, 0, slot, 3u);
        if (a.CellU != b.CellU || a.CellV != b.CellV)
            ++differing;
    }
    // The cells share a Halton sequence but not the per-cell rotation, so every slot lands
    // somewhere else. Identical cells would read as a tiled pattern at the cell size.
    EXPECT_EQ(differing, 128u);
}

// The anti-teleport property the fixed lattice could not have: a blade's identity is (cell, slot),
// so how many slots the cell currently wants — which moves with the camera every frame — cannot
// disturb a blade that already exists.
TEST(GrassPlacementModel, ABladeDoesNotMoveWhenTheCellsSlotCountChanges)
{
    const GrassPlacementParams params = MakeParams();
    const std::array<float32, 4> distances = {0.0f, 50.0f, 200.0f, 400.0f};

    std::vector<float32> slotCounts;
    for (float32 d : distances)
        slotCounts.push_back(GrassSlotsWantedForCell(params, d));
    // Guard the premise: the slot count really does change over these distances.
    EXPECT_GT(slotCounts.front(), slotCounts.back());

    const GrassSlotSample reference = GrassSampleSlot(11, -3, 7u, 3u);
    for (size_t i = 0; i < distances.size(); ++i)
    {
        if (GrassSlotsToIterate(slotCounts[i]) <= 7u)
            continue; // the cell no longer reaches slot 7 at this distance
        const GrassSlotSample s = GrassSampleSlot(11, -3, 7u, 3u);
        EXPECT_EQ(s.CellU, reference.CellU);
        EXPECT_EQ(s.CellV, reference.CellV);
    }
}

// Golden values. These are the exact numbers grass_placement.glsl must produce; they exist so a
// drift between the two mirrors is a red test rather than a subtly different field of grass.
TEST(GrassPlacementModel, HashGoldenValues)
{
    EXPECT_EQ(GrassHashSite(0, 0, 0u, 3u), 0x826E2BE1u);
    EXPECT_EQ(GrassHashSite(0, 0, 1u, 3u), 0xC87A800Cu);
    EXPECT_EQ(GrassHashSite(-7, 13, 5u, 3u), 0xC262619Cu);
    EXPECT_EQ(GrassHashSite(1000, -1000, 63u, 777u), 0xF0C98D84u);
    EXPECT_EQ(GrassHashNext(GrassHashSite(0, 0, 0u, 3u)), 0xCBD0E7E7u);
}

TEST(GrassPlacementModel, RadicalInverseGoldenValues)
{
    EXPECT_FLOAT_EQ(GrassRadicalInverse2(0u), 0.0f);
    EXPECT_FLOAT_EQ(GrassRadicalInverse2(1u), 0.5f);
    EXPECT_FLOAT_EQ(GrassRadicalInverse2(2u), 0.25f);
    EXPECT_FLOAT_EQ(GrassRadicalInverse2(3u), 0.75f);
    EXPECT_FLOAT_EQ(GrassRadicalInverse3(1u), 1.0f / 3.0f);
    EXPECT_FLOAT_EQ(GrassRadicalInverse3(2u), 2.0f / 3.0f);
    EXPECT_FLOAT_EQ(GrassRadicalInverse3(3u), 1.0f / 9.0f);
}

// --- Scale invariance ---------------------------------------------------------------------------

// The headline claim of the rewrite. Nothing about a terrain's size enters the density model, so
// the authored blades/m² is what a cell at the camera spawns, at every terrain scale.
TEST(GrassPlacementModel, DensityAtTheCameraIsTheAuthoredBladesPerSquareMetre)
{
    for (float32 authored : {2.0f, 8.0f, 32.0f, 64.0f})
    {
        const GrassPlacementParams params = MakeParams(authored);
        const float32 slots = GrassSlotsWantedForCell(params, 0.0f);
        EXPECT_NEAR(slots / kGrassCellArea, authored, 1e-4f) << "authored=" << authored;
    }
}

TEST(GrassPlacementModel, DensityFallsToZeroExactlyAtTheRange)
{
    const GrassPlacementParams params = MakeParams(8.0f, 500.0f, 2.0f);
    EXPECT_NEAR(GrassDensityAtDistance(params, 500.0f), 0.0f, 1e-6f);
    EXPECT_NEAR(GrassDensityAtDistance(params, 600.0f), 0.0f, 1e-6f);
    EXPECT_GT(GrassDensityAtDistance(params, 499.0f), 0.0f);
}

TEST(GrassPlacementModel, DensityIsMonotonicallyDecreasingWithDistance)
{
    const GrassPlacementParams params = MakeParams();
    float32 previous = GrassDensityAtDistance(params, 0.0f);
    for (float32 d = 1.0f; d <= 500.0f; d += 1.0f)
    {
        const float32 current = GrassDensityAtDistance(params, d);
        EXPECT_LE(current, previous) << "d=" << d;
        previous = current;
    }
}

TEST(GrassPlacementModel, PerCellSlotsAreCappedSoOneCellCannotStallTheDispatch)
{
    const GrassPlacementParams params = MakeParams(10000.0f);
    EXPECT_LE(GrassSlotsWantedForCell(params, 0.0f), static_cast<float32>(kGrassMaxSlotsPerCell));
    EXPECT_LE(GrassSlotsToIterate(GrassSlotsWantedForCell(params, 0.0f)), kGrassMaxSlotsPerCell);
}

// --- Growth -------------------------------------------------------------------------------------

TEST(GrassPlacementModel, TheNewestSlotsScaleInInsteadOfPopping)
{
    constexpr float32 kSlotsWanted = 512.0f;
    // Fully grown well below the top of the range.
    EXPECT_FLOAT_EQ(GrassGrowthForSlot(kSlotsWanted, 0u), 1.0f);
    EXPECT_FLOAT_EQ(GrassGrowthForSlot(kSlotsWanted, 100u), 1.0f);
    // The topmost slot is the one mid-growth, and the slot past the count is absent.
    EXPECT_GT(GrassGrowthForSlot(kSlotsWanted, 511u), 0.0f);
    EXPECT_LT(GrassGrowthForSlot(kSlotsWanted, 511u), 1.0f);
    EXPECT_FLOAT_EQ(GrassGrowthForSlot(kSlotsWanted, 512u), 0.0f);
    EXPECT_FLOAT_EQ(GrassGrowthForSlot(kSlotsWanted, 900u), 0.0f);
}

TEST(GrassPlacementModel, GrowthIsContinuousAsTheCameraApproaches)
{
    const GrassPlacementParams params = MakeParams();
    constexpr uint32 kSlot = 300u;
    // Walk a cell from the far range to the camera; a blade's scale must never jump.
    float32 previous = 0.0f;
    float32 largestStep = 0.0f;
    for (float32 d = 500.0f; d >= 0.0f; d -= 0.25f)
    {
        const float32 growth = GrassGrowthForSlot(GrassSlotsWantedForCell(params, d), kSlot);
        largestStep = std::max(largestStep, std::abs(growth - previous));
        previous = growth;
    }
    // A pop would be a step of order 1. A quarter-metre of camera travel must not change a blade's
    // scale by more than a few percent.
    EXPECT_LT(largestStep, 0.05f);
}

TEST(GrassPlacementModel, EverySlotWithVisibleGrowthIsIterated)
{
    for (float32 wanted : {0.5f, 1.0f, 25.6f, 511.5f, 4096.0f})
    {
        const uint32 iterated = GrassSlotsToIterate(wanted);
        // No slot beyond the iteration bound may still be visible.
        EXPECT_LE(GrassGrowthForSlot(wanted, iterated), kGrassMinGrowth) << "wanted=" << wanted;
    }
}

// --- Floor-band thinning ------------------------------------------------------------------------

namespace
{

// A 1080 px viewport at a 60 degree vertical field of view: H * P11 / 2 pixels per meter at 1 m.
constexpr float32 kThinningPixelsPerMeter = 1080.0f * 1.7320508f * 0.5f;
// The strategy pose C2: a 929 px Game View at a 42 degree vertical field of view.
constexpr float32 kStrategyPixelsPerMeter = 929.0f * 2.6050891f * 0.5f;
constexpr float32 kThinningBladeWidth = 0.032f;
constexpr float32 kThinningBladeHeight = 0.5f;

float32 EyeDistance(float32 distance, float32 cameraHeight)
{
    return std::sqrt(distance * distance + cameraHeight * cameraHeight);
}

// The factor for a cell on the view axis, where the view depth is the eye distance.
float32 OnAxisFactor(float32 density, float32 bladeWidth, float32 distance, float32 cameraHeight,
                     float32 pixelsPerMeter)
{
    return GrassFloorThinningFactor(density, bladeWidth, kThinningBladeHeight, distance,
                                    EyeDistance(distance, cameraHeight), cameraHeight, pixelsPerMeter);
}

// The optical depth of the field along the view ray, written from the design rather than from the
// mirror: blades per square meter times the drawn leaf area times the grazing factor d / h.
float32 FieldOpticalDepth(float32 density, float32 distance, float32 cameraHeight)
{
    const float32 floorWidth = 1.5f * EyeDistance(distance, cameraHeight) / kThinningPixelsPerMeter;
    const float32 drawnWidth = std::clamp(floorWidth, kThinningBladeWidth, kThinningBladeWidth * 6.0f);
    return density * drawnWidth * kThinningBladeHeight * (distance / cameraHeight);
}

} // namespace

TEST(GrassPlacementModel, FloorThinningKeepsEveryBladeAboveTheFloorUnderASteepView)
{
    // 10 m up, 2 m out: the leaf projects wider than the floor, and the field is open.
    for (float32 density : {21.0f, 128.0f})
    {
        EXPECT_EQ(OnAxisFactor(density, kThinningBladeWidth, 2.0f, 10.0f, kThinningPixelsPerMeter), 1.0f)
            << "density=" << density;
    }
}

TEST(GrassPlacementModel, FloorThinningKeepsEveryBladeOfAFirstPersonEyeAboveTheFloor)
{
    // An eye 1.7 m over ground near the world's lowest point: the 32 mm blade is wider than the floor
    // out to about 19.9 m, on the view axis and off it, so the near field is unchanged.
    for (float32 d = 0.5f; d <= 19.5f; d += 0.5f)
    {
        for (float32 depthShare : {1.0f, 0.6f, 0.0f})
        {
            const float32 kept = GrassFloorThinningFactor(128.0f, kThinningBladeWidth, kThinningBladeHeight, d,
                                                          EyeDistance(d, 1.7f) * depthShare, 1.7f,
                                                          kThinningPixelsPerMeter);
            EXPECT_EQ(kept, 1.0f) << "d=" << d << " depth share=" << depthShare;
        }
    }
    // Past the floor, the strip under the horizon thins.
    EXPECT_LT(OnAxisFactor(128.0f, kThinningBladeWidth, 40.0f, 1.7f, kThinningPixelsPerMeter), 1.0f);
}

TEST(GrassPlacementModel, FloorThinningFallsMonotonicallyWithTheGrazingFactor)
{
    // The strategy camera 34 m up: the field closes with distance, so the kept share falls.
    float32 previous = 1.0f;
    for (float32 d = 1.0f; d <= 105.0f; d += 1.0f)
    {
        const float32 kept = OnAxisFactor(128.0f, kThinningBladeWidth, d, 34.0f, kStrategyPixelsPerMeter);
        EXPECT_LE(kept, previous) << "d=" << d;
        EXPECT_GT(kept, 0.0f) << "d=" << d;
        previous = kept;
    }
    EXPECT_LT(previous, 0.5f) << "a closed field 105 m out under a 34 m camera keeps every blade";
}

TEST(GrassPlacementModel, FloorThinningFallsContinuouslyToZeroAtTheLowestGround)
{
    // A floor-band cell 60 m out: the kept share falls with the camera height and has no step at h = 0.
    float32 previous = OnAxisFactor(128.0f, kThinningBladeWidth, 60.0f, 2.0f, kThinningPixelsPerMeter);
    for (float32 h = 1.99f; h >= -1.0f; h -= 0.01f)
    {
        const float32 kept = OnAxisFactor(128.0f, kThinningBladeWidth, 60.0f, h, kThinningPixelsPerMeter);
        EXPECT_LE(kept, previous) << "h=" << h;
        EXPECT_LT(previous - kept, 0.001f) << "h=" << h;
        previous = kept;
    }
    EXPECT_EQ(OnAxisFactor(128.0f, kThinningBladeWidth, 60.0f, 0.0f, kThinningPixelsPerMeter), 0.0f);
}

TEST(GrassPlacementModel, FloorThinningNeverRaisesTheShowThroughByMoreThanTwoPoints)
{
    constexpr float32 kAllowedRise = 0.02f;
    constexpr float32 kTolerance = 1e-5f;
    for (float32 density : {4.0f, 21.0f, 64.0f, 128.0f, 256.0f})
    {
        for (float32 cameraHeight : {1.7f, 10.0f, 34.0f, 120.0f})
        {
            for (float32 d = 0.5f; d <= 200.0f; d *= 1.5f)
            {
                const float32 tau = FieldOpticalDepth(density, d, cameraHeight);
                const float32 kept =
                    OnAxisFactor(density, kThinningBladeWidth, d, cameraHeight, kThinningPixelsPerMeter);
                const float32 before = std::exp(-tau);
                const float32 after = std::exp(-tau * kept);
                EXPECT_LE(after - before, kAllowedRise + kTolerance)
                    << "density=" << density << " h=" << cameraHeight << " d=" << d;
                EXPECT_LE(after, std::max(before, kAllowedRise) + kTolerance)
                    << "density=" << density << " h=" << cameraHeight << " d=" << d;
            }
        }
    }
}

TEST(GrassPlacementModel, FloorThinningMirrorMatchesTheShippedGlslOnATable)
{
    struct Row
    {
        float32 Distance;
        float32 ViewDepth;
        float32 CameraHeight;
        float32 Density;
        float32 BladeWidth; // with the pixel size, sets the floor widening k
        float32 PixelsPerMeter;
    };
    const Row rows[] = {
        {2.0f, 10.2f, 10.0f, 128.0f, 0.032f, kThinningPixelsPerMeter},    // k = 1, open field
        {60.0f, 69.0f, 34.0f, 128.0f, 0.032f, kStrategyPixelsPerMeter},   // strategy pose, k about 2.7
        {60.0f, 42.0f, 34.0f, 128.0f, 0.032f, kStrategyPixelsPerMeter},   // the same cell off the axis
        {60.0f, 10.0f, 34.0f, 128.0f, 0.032f, kStrategyPixelsPerMeter},   // depth under half the eye distance
        {100.0f, 106.0f, 34.0f, 128.0f, 0.016f, kStrategyPixelsPerMeter}, // k at its cap
        {40.0f, 40.0f, 1.7f, 21.0f, 0.032f, kThinningPixelsPerMeter},     // first person, grazing
        {10.0f, 10.1f, 1.7f, 128.0f, 0.032f, kThinningPixelsPerMeter},    // first person, above the floor
        {80.0f, 501.0f, 500.0f, 64.0f, 0.064f, kThinningPixelsPerMeter},  // flight, steep
        {30.0f, 36.0f, 20.0f, 0.0f, 0.032f, kThinningPixelsPerMeter},     // no grass
        {30.0f, 36.0f, 20.0f, 128.0f, 0.0f, kThinningPixelsPerMeter},     // texture cards: no blade width
        {30.0f, 36.0f, 20.0f, 128.0f, 0.032f, 0.0f},                      // pixel size unknown
        {60.0f, 60.0f, 0.0f, 128.0f, 0.032f, kThinningPixelsPerMeter},    // camera at the lowest ground
        {30.0f, 30.0f, -2.0f, 128.0f, 0.032f, kThinningPixelsPerMeter},   // camera under the lowest ground
    };
    for (const Row& row : rows)
    {
        const float32 cpu = GrassFloorThinningFactor(row.Density, row.BladeWidth, kThinningBladeHeight, row.Distance,
                                                     row.ViewDepth, row.CameraHeight, row.PixelsPerMeter);
        const float32 gpu = GrassFloorThinningShader::GrassFloorThinningFactor(
            row.Density, row.BladeWidth, kThinningBladeHeight, row.Distance, row.ViewDepth, row.CameraHeight,
            row.PixelsPerMeter);
        EXPECT_FLOAT_EQ(cpu, gpu) << "d=" << row.Distance << " z=" << row.ViewDepth << " h=" << row.CameraHeight
                                  << " n=" << row.Density << " w=" << row.BladeWidth;
        const float32 cpuRing = GrassFloorThinningRingFactor(row.Density, 2.0f * row.BladeWidth, row.BladeWidth,
                                                             kThinningBladeHeight, row.Distance, row.CameraHeight,
                                                             row.PixelsPerMeter);
        const float32 gpuRing = GrassFloorThinningShader::GrassFloorThinningRingFactor(
            row.Density, 2.0f * row.BladeWidth, row.BladeWidth, kThinningBladeHeight, row.Distance,
            row.CameraHeight, row.PixelsPerMeter);
        EXPECT_FLOAT_EQ(cpuRing, gpuRing) << "ring d=" << row.Distance << " h=" << row.CameraHeight
                                          << " n=" << row.Density << " w=" << row.BladeWidth;
        // The cell ground at 1000 m, the ground under the camera 5 m higher, the view pitched down.
        const float32 cpuCell = GrassFloorThinningCellFactor(row.Density, row.BladeWidth, kThinningBladeHeight,
                                                             row.Distance, row.ViewDepth, -0.5f,
                                                             1000.0f + row.CameraHeight, 1000.0f, 1005.0f,
                                                             row.PixelsPerMeter);
        const float32 gpuCell = GrassFloorThinningShader::GrassFloorThinningCellFactor(
            row.Density, row.BladeWidth, kThinningBladeHeight, row.Distance, row.ViewDepth, -0.5f,
            1000.0f + row.CameraHeight, 1000.0f, 1005.0f, row.PixelsPerMeter);
        EXPECT_FLOAT_EQ(cpuCell, gpuCell) << "cell d=" << row.Distance << " h=" << row.CameraHeight
                                          << " n=" << row.Density << " w=" << row.BladeWidth;
    }
}

// The strategy pose C2: 120 m over its local ground, which is 1971 m above the world's lowest ground,
// pitched 40 degrees down. A dense field 150 m out is in the floor band and closed.
TEST(GrassPlacementModel, FloorThinningReadsTheCameraHeightAboveTheCellsGround)
{
    constexpr float32 kGroundY = 1971.22f;
    constexpr float32 kCameraY = kGroundY + 120.0f;
    const float32 forwardY = -std::sin(0.6981317f);
    const float32 forwardXZ = std::cos(0.6981317f);
    const float32 kept = GrassFloorThinningCellFactor(64.0f, kThinningBladeWidth, kThinningBladeHeight, 150.0f,
                                                      150.0f * forwardXZ, forwardY, kCameraY, kGroundY, kGroundY,
                                                      kStrategyPixelsPerMeter);
    EXPECT_GT(kept, 0.3f);
    EXPECT_LT(kept, 0.7f) << "the field 150 m under a camera 120 m over its ground is closed: it thins";
    const float32 tau = FieldOpticalDepth(64.0f, 150.0f, 120.0f);
    EXPECT_LE(std::exp(-tau * kept) - std::exp(-tau), 0.02f);
}

// A first-person eye 1.75 m over its ground, and a meadow ahead that rises above the eye. The cell's h
// is the eye's height over its own ground: the flat-ground share, never zero.
TEST(GrassPlacementModel, FloorThinningKeepsTheFlatGroundShareForGroundAboveTheEye)
{
    constexpr float32 kGroundUnderCameraY = 100.0f;
    constexpr float32 kCameraY = kGroundUnderCameraY + 1.75f;
    for (float32 d = 10.0f; d <= 80.0f; d += 10.0f)
    {
        const float32 uphill = GrassFloorThinningCellFactor(128.0f, kThinningBladeWidth, kThinningBladeHeight, d, d,
                                                            0.0f, kCameraY, 103.0f, kGroundUnderCameraY,
                                                            kThinningPixelsPerMeter);
        const float32 flat = GrassFloorThinningFactor(128.0f, kThinningBladeWidth, kThinningBladeHeight, d, d, 1.75f,
                                                      kThinningPixelsPerMeter);
        EXPECT_EQ(uphill, flat) << "d=" << d;
        EXPECT_GT(uphill, 0.0f) << "d=" << d;
    }
}

// A camera 20 m over a hilltop, and a dense field in the valley 120 m below it. The cell's h is the
// camera's height over the valley floor, not over the hilltop.
TEST(GrassPlacementModel, FloorThinningReadsTheValleyCellsOwnGround)
{
    constexpr float32 kValleyY = 1000.0f;
    constexpr float32 kCameraY = kValleyY + 120.0f;
    const float32 forwardY = -std::sin(0.6981317f);
    const float32 depth = 150.0f * std::cos(0.6981317f);
    const float32 overHill = GrassFloorThinningCellFactor(64.0f, kThinningBladeWidth, kThinningBladeHeight, 150.0f,
                                                          depth, forwardY, kCameraY, kValleyY, kCameraY - 20.0f,
                                                          kStrategyPixelsPerMeter);
    const float32 overValley = GrassFloorThinningCellFactor(64.0f, kThinningBladeWidth, kThinningBladeHeight, 150.0f,
                                                            depth, forwardY, kCameraY, kValleyY, kValleyY,
                                                            kStrategyPixelsPerMeter);
    EXPECT_EQ(overHill, overValley);
}

// A dense far cell seen by a first-person eye is in the floor band and thinned. The dial at 0 keeps
// every slot of it in both copies, and at 1 keeps the band's share.
TEST(GrassPlacementModel, FarThinningZeroKeepsEveryBladeWhereTheFullDialThins)
{
    const float32 share = OnAxisFactor(128.0f, kThinningBladeWidth, 40.0f, 1.7f, kThinningPixelsPerMeter);
    ASSERT_LT(share, 0.5f);
    EXPECT_FLOAT_EQ(GrassFarThinningKeptShare(share, 0.0f), 1.0f);
    EXPECT_FLOAT_EQ(GrassFloorThinningShader::GrassFarThinningKeptShare(share, 0.0f), 1.0f);
    EXPECT_EQ(GrassFarThinningKeptShare(share, 1.0f), share);
    EXPECT_EQ(GrassFloorThinningShader::GrassFarThinningKeptShare(share, 1.0f), share);
}

// The dial at 0.5 thins half the share the full dial thins, in both copies.
TEST(GrassPlacementModel, FarThinningHalfThinsHalfTheThinnedShare)
{
    const float32 share = OnAxisFactor(128.0f, kThinningBladeWidth, 40.0f, 1.7f, kThinningPixelsPerMeter);
    ASSERT_LT(share, 0.5f);
    const float32 expected = 1.0f - 0.5f * (1.0f - share);
    EXPECT_FLOAT_EQ(GrassFarThinningKeptShare(share, 0.5f), expected);
    EXPECT_FLOAT_EQ(GrassFloorThinningShader::GrassFarThinningKeptShare(share, 0.5f), expected);
}

// The ring bound reads h above the world's lowest ground and the floor at the ring's inner distance, so
// a cell in a valley below the camera's ground, or on a rise, stays under it.
TEST(GrassPlacementModel, TheRingBoundHoldsForCellsBelowAndAboveTheGroundUnderTheCamera)
{
    constexpr float32 kRange = 400.0f;
    constexpr float32 kWorldMinY = 0.0f;
    constexpr float32 kGroundUnderCameraY = 50.0f;
    constexpr float32 kMinWidth = 0.016f;
    constexpr float32 kMaxWidth = 0.064f;
    constexpr float32 kMinHeight = 0.3f;
    const GrassPlacementParams summary = MakeParams(300.0f, kRange, 1.0f);
    for (float32 eyeHeight : {1.7f, 53.0f})
    {
        const float32 cameraY = kGroundUnderCameraY + eyeHeight;
        for (uint32 ring = 0u; ring < 50u; ++ring)
        {
            const float32 inner = static_cast<float32>(ring) * kGrassCellSize;
            const float32 boundWanted = GrassSlotsWantedForCell(summary, inner);
            const uint32 bound = GrassSlotsToIterate(
                boundWanted * GrassFloorThinningRingFactor(boundWanted / kGrassCellArea, kMaxWidth, kMinWidth,
                                                           kMinHeight, inner, cameraY - kWorldMinY,
                                                           kStrategyPixelsPerMeter));
            for (float32 cellGroundY : {kWorldMinY, 20.0f, kGroundUnderCameraY, 70.0f})
            {
                for (float32 density : {21.0f, 128.0f, 300.0f})
                {
                    for (float32 width : {kMinWidth, kMaxWidth})
                    {
                        for (float32 offset : {0.0f, 7.9f})
                        {
                            for (float32 forwardY : {0.0f, -0.64f})
                            {
                                const float32 d = inner + offset;
                                const float32 wanted = GrassSlotsWantedForCell(MakeParams(density, kRange, 1.0f), d);
                                const uint32 slots = GrassSlotsToIterate(
                                    wanted * GrassFloorThinningCellFactor(wanted / kGrassCellArea, width, kMinHeight,
                                                                          d, 0.0f, forwardY, cameraY, cellGroundY,
                                                                          kGroundUnderCameraY,
                                                                          kStrategyPixelsPerMeter));
                                EXPECT_LE(slots, bound) << "eye=" << eyeHeight << " ring=" << ring
                                                        << " ground=" << cellGroundY << " n=" << density
                                                        << " w=" << width << " d=" << d << " fy=" << forwardY;
                            }
                        }
                    }
                }
            }
        }
    }
}

TEST(GrassPlacementModel, TheThinnedSlotCountNeverExceedsTheRingBoundTheFitReserves)
{
    // The ring bound thins the densest, flattest request at the ring's inner distance: the floor is
    // read against the widest blade, the leaf against the thinnest and shortest. Every cell stays
    // under it: the widest blade, the shortest, a cell off the view axis, a cell the slot cap clamps.
    constexpr float32 kRange = 400.0f;
    constexpr float32 kMinWidth = 0.016f;
    constexpr float32 kMaxWidth = 0.064f;
    constexpr float32 kMinHeight = 0.3f;
    const GrassPlacementParams summary = MakeParams(300.0f, kRange, 1.0f);
    for (float32 cameraHeight : {1.7f, 53.0f})
    {
        for (uint32 ring = 0u; ring < 50u; ++ring)
        {
            const float32 inner = static_cast<float32>(ring) * kGrassCellSize;
            const float32 boundWanted = GrassSlotsWantedForCell(summary, inner);
            const uint32 bound = GrassSlotsToIterate(
                boundWanted * GrassFloorThinningRingFactor(boundWanted / kGrassCellArea, kMaxWidth, kMinWidth,
                                                           kMinHeight, inner, cameraHeight,
                                                           kStrategyPixelsPerMeter));
            for (float32 density : {21.0f, 128.0f, 260.0f, 300.0f})
            {
                for (float32 falloff : {1.0f, 1.85f})
                {
                    for (float32 width : {kMinWidth, 0.032f, kMaxWidth})
                    {
                        for (float32 height : {kMinHeight, kThinningBladeHeight})
                        {
                            for (float32 offset : {0.0f, 3.0f, 7.9f})
                            {
                                for (float32 depthShare : {1.0f, 0.0f})
                                {
                                    const float32 d = inner + offset;
                                    const float32 wanted =
                                        GrassSlotsWantedForCell(MakeParams(density, kRange, falloff), d);
                                    const uint32 slots = GrassSlotsToIterate(
                                        wanted * GrassFloorThinningFactor(wanted / kGrassCellArea, width, height, d,
                                                                          EyeDistance(d, cameraHeight) * depthShare,
                                                                          cameraHeight, kStrategyPixelsPerMeter));
                                    EXPECT_LE(slots, bound)
                                        << "h=" << cameraHeight << " ring=" << ring << " n=" << density
                                        << " p=" << falloff << " w=" << width << " hb=" << height << " d=" << d
                                        << " depth share=" << depthShare;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

// --- Halton distribution ------------------------------------------------------------------------

// The pre-registered R2 risk was that a clean per-cell hash reads as a grid. Halton is prefix
// uniform, so ANY slot count fills the cell evenly — this is the property that both removes the
// lattice artefact and keeps blades still while the count changes.
//
// The bounds below are MEASURED worst cases over the swept cells, not chosen thresholds: a cell
// covers its quadrants at every slot count, covers a 4x4 grid from 64 slots, and its deviation
// from a perfectly even fill shrinks as the count rises. A hash that degenerated — aliasing at
// large cell coordinates, or collapsing the rotation — breaks these by a wide margin.
namespace
{

struct CellFillStats
{
    uint32 EmptyBuckets = 0;
    float32 WorstRelativeDeviation = 0.0f;
};

CellFillStats MeasureCellFill(uint32 buckets, uint32 slotCount)
{
    CellFillStats worst{};
    for (int32 cell = 0; cell < 40; ++cell)
    {
        std::vector<uint32> histogram(buckets * buckets, 0u);
        for (uint32 slot = 0; slot < slotCount; ++slot)
        {
            const GrassSlotSample s = GrassSampleSlot(cell, cell * 7 + 3, slot, 3u);
            const uint32 bx = std::min(static_cast<uint32>(s.CellU * buckets), buckets - 1);
            const uint32 by = std::min(static_cast<uint32>(s.CellV * buckets), buckets - 1);
            ++histogram[by * buckets + bx];
        }
        const float32 ideal = static_cast<float32>(slotCount) / (buckets * buckets);
        for (uint32 h : histogram)
        {
            if (h == 0u)
                ++worst.EmptyBuckets;
            worst.WorstRelativeDeviation = std::max(
                worst.WorstRelativeDeviation, std::abs(static_cast<float32>(h) - ideal) / ideal);
        }
    }
    return worst;
}

} // namespace

TEST(GrassPlacementModel, EverySlotPrefixCoversAllFourQuadrantsOfItsCell)
{
    // Even the sparsest cell the far field produces must reach every quadrant; a prefix that
    // clumped into one corner is the visible artefact this sequence exists to prevent.
    for (uint32 count : {16u, 25u, 64u, 256u, 512u})
        EXPECT_EQ(MeasureCellFill(2u, count).EmptyBuckets, 0u) << "count=" << count;
}

TEST(GrassPlacementModel, CellFillEvensOutAsTheSlotCountRises)
{
    const CellFillStats quadrantsSparse = MeasureCellFill(2u, 16u);
    const CellFillStats quadrantsDense = MeasureCellFill(2u, 512u);
    EXPECT_LT(quadrantsSparse.WorstRelativeDeviation, 0.6f);
    EXPECT_LT(quadrantsDense.WorstRelativeDeviation, 0.10f);
    EXPECT_LT(quadrantsDense.WorstRelativeDeviation, quadrantsSparse.WorstRelativeDeviation);

    // A finer grid needs more slots before every bucket is reached — base 3 does not align with a
    // power-of-two grid — but the fill still converges.
    EXPECT_EQ(MeasureCellFill(4u, 64u).EmptyBuckets, 0u);
    EXPECT_LT(MeasureCellFill(4u, 64u).WorstRelativeDeviation, 0.9f);
    EXPECT_LT(MeasureCellFill(4u, 512u).WorstRelativeDeviation, 0.20f);
}

// --- Budget fit ---------------------------------------------------------------------------------

TEST(GrassPlacementModel, AFittingRequestIsLeftAlone)
{
    const GrassPlacementParams params = MakeParams(8.0f, 500.0f, 2.0f);
    const GrassPlacementPlan plan = GrassFitPlacementToBudget(params, 524288u);
    EXPECT_FALSE(plan.RangeReduced);
    EXPECT_FLOAT_EQ(plan.Params.NearDensity, params.NearDensity);
    EXPECT_FLOAT_EQ(plan.Params.FarRadius, params.FarRadius);
}

// The budget is spent near first: blades per m² at the camera is what the author specified and what
// they can see, so over-subscription costs range and never near-field density.
TEST(GrassPlacementModel, OverSubscriptionShortensRangeAndHoldsNearDensity)
{
    const GrassPlacementParams params = MakeParams(50.0f, 500.0f, 2.0f);
    const GrassPlacementPlan plan = GrassFitPlacementToBudget(params, 524288u);
    EXPECT_TRUE(plan.RangeReduced);
    EXPECT_FLOAT_EQ(plan.Params.NearDensity, 50.0f);
    EXPECT_LT(plan.Params.FarRadius, params.FarRadius);
    EXPECT_GT(plan.Params.FarRadius, 0.0f);
    EXPECT_LE(plan.PlannedCandidates, 524288u);
}

TEST(GrassPlacementModel, TheFitNeverCollapsesTheNearField)
{
    const GrassPlacementParams params = MakeParams(64.0f, 2000.0f, 1.0f);
    const GrassPlacementPlan plan = GrassFitPlacementToBudget(params, 4096u);
    EXPECT_GE(plan.Params.FarRadius, 32.0f);
    EXPECT_FLOAT_EQ(plan.Params.NearDensity, 64.0f);
}

// The whole budget is one pool the two LOD ranges fill from opposite ends, so neither range can be
// starved by a share that a different camera pitch would have wanted the other way.
TEST(GrassPlacementModel, TheBudgetIsOnePoolForBothLodRanges)
{
    constexpr uint32 kBudget = 524288u;
    const GrassPlacementPlan plan = GrassFitPlacementToBudget(MakeParams(), kBudget);
    EXPECT_EQ(plan.Capacity, kBudget);
    EXPECT_GT(plan.Lod1StartDistance, 0.0f);
    EXPECT_LT(plan.Lod1StartDistance, plan.Params.FarRadius);
}

TEST(GrassPlacementModel, TheCellWindowCoversTheFittedRange)
{
    const GrassPlacementPlan plan = GrassFitPlacementToBudget(MakeParams(8.0f, 500.0f), 524288u);
    const uint32 halfSpan = (plan.CellSpan - 1u) / 2u;
    EXPECT_GE(static_cast<float32>(halfSpan) * kGrassCellSize, plan.Params.FarRadius);
    EXPECT_EQ(plan.CellCount, plan.CellSpan * plan.CellSpan);
}

TEST(GrassPlacementModel, AZeroBudgetOrZeroDensityPlansNothing)
{
    EXPECT_EQ(GrassFitPlacementToBudget(MakeParams(), 0u).CellCount, 0u);
    EXPECT_EQ(GrassFitPlacementToBudget(MakeParams(0.0f), 524288u).CellCount, 0u);
    EXPECT_EQ(GrassFitPlacementToBudget(MakeParams(8.0f, 0.0f), 524288u).CellCount, 0u);
}

// The scale-invariance claim itself is carried by the GPU oracle
// (RenderPipelineDeclareTests.GrassPlacementIsIndependentOfTerrainSize), which places on two
// terrain sizes and compares. What the model can assert on its own is the property that makes it
// possible: the hash stays well-distributed at world-scale cell coordinates. A float hash chain
// aliases out there, which would show up as a distant cell degenerating toward the origin cell's
// pattern — the reason this uses an integer hash.
TEST(GrassPlacementModel, SlotSamplingStaysWellFormedAtWorldScaleCoordinates)
{
    for (int32 cell : {0, 2000, -2000, 1000000, -1000000})
    {
        const GrassSlotSample s = GrassSampleSlot(cell, cell / 3 - 11, 42u, 3u);
        EXPECT_GE(s.CellU, 0.0f) << "cell=" << cell;
        EXPECT_LT(s.CellU, 1.0f) << "cell=" << cell;
        EXPECT_GE(s.CellV, 0.0f) << "cell=" << cell;
        EXPECT_LT(s.CellV, 1.0f) << "cell=" << cell;
    }
    const GrassSlotSample atOrigin = GrassSampleSlot(0, 0, 42u, 3u);
    const GrassSlotSample farOut = GrassSampleSlot(1000000, -1000000, 42u, 3u);
    EXPECT_NE(atOrigin.CellU, farOut.CellU);
    EXPECT_NE(atOrigin.CellV, farOut.CellV);
}

TEST(GrassPlacementModel, TheAuthoredSeedReachesTheGpuAsTheSameBits)
{
    // The component stores a float and the shader hashes floatBitsToUint of it; this is the CPU
    // mirror of that reinterpretation, so a test can reason about the same seed the GPU uses.
    EXPECT_EQ(GrassSeedBits(3.0f), GrassSeedBits(3.0f));
    EXPECT_NE(GrassSeedBits(3.0f), GrassSeedBits(4.0f));
    EXPECT_NE(GrassSampleSlot(0, 0, 0u, GrassSeedBits(3.0f)).CellU,
              GrassSampleSlot(0, 0, 0u, GrassSeedBits(4.0f)).CellU);
}

TEST(GrassPlacementModel, TheDispatchNeverExceedsTheGuaranteedWorkgroupCount)
{
    // One workgroup per cell against Vulkan's guaranteed 65535 per dimension.
    for (float32 range : {500.0f, 1200.0f, 2000.0f, 16000.0f})
    {
        const GrassPlacementPlan plan =
            GrassFitPlacementToBudget(MakeParams(0.5f, range, 1.0f), 524288u);
        EXPECT_LE(plan.CellCount, 65535u) << "range=" << range;
        EXPECT_LE(plan.CellSpan, kGrassMaxCellHalfSpan * 2u + 1u) << "range=" << range;
    }
}


// --- Clumping ------------------------------------------------------------------------------------

// The clump lattice is the second world lattice, the one that groups blades into tufts. It carries
// the SAME determinism contract as the placement lattice — a pure function of (worldX, worldZ,
// clumpSize, seed) — and grass_clump.glsl is its GPU mirror. The golden values below were derived
// from an independent reimplementation of the hash rather than from this header, and that
// reimplementation was validated by reproducing HashGoldenValues above before any clump number was
// read off it.

namespace
{

float32 ClumpDistance(float32 worldX, float32 worldZ, const GrassClumpSample& c)
{
    const float32 dx = worldX - c.CenterX;
    const float32 dz = worldZ - c.CenterZ;
    return std::sqrt(dx * dx + dz * dz);
}

} // namespace

TEST(GrassClumpModel, SameSiteAndSeedProduceBitIdenticalClumps)
{
    for (float32 x : {-4096.5f, -7.25f, 0.0f, 13.75f, 100000.5f})
    {
        for (float32 z : {-311.5f, 0.0f, 42.25f})
        {
            const GrassClumpSample a = GrassSampleClump(x, z, 1.1f, 3u);
            const GrassClumpSample b = GrassSampleClump(x, z, 1.1f, 3u);
            EXPECT_EQ(a.CenterX, b.CenterX);
            EXPECT_EQ(a.CenterZ, b.CenterZ);
            EXPECT_EQ(a.ColorRand, b.ColorRand);
            EXPECT_EQ(a.HeightRand, b.HeightRand);
            EXPECT_EQ(a.FacingRand, b.FacingRand);
            EXPECT_EQ(a.CellX, b.CellX);
            EXPECT_EQ(a.CellZ, b.CellZ);
        }
    }
}

// The control for the test above: identical output for identical input only means something if a
// different seed actually relays the tufts.
TEST(GrassClumpModel, ADifferentSeedRelaysTheTufts)
{
    constexpr uint32 kSamples = 256;
    uint32 moved = 0;
    for (uint32 i = 0; i < kSamples; ++i)
    {
        const float32 x = static_cast<float32>(i) * 0.37f;
        const GrassClumpSample a = GrassSampleClump(x, -x * 0.5f, 1.1f, 3u);
        const GrassClumpSample b = GrassSampleClump(x, -x * 0.5f, 1.1f, 4u);
        if (a.CenterX != b.CenterX || a.CenterZ != b.CenterZ)
            ++moved;
    }
    EXPECT_EQ(moved, kSamples);
}

// The exact numbers grass_clump.glsl must produce. A drift between the two mirrors is a red test
// rather than a subtly differently-clumped field.
TEST(GrassClumpModel, ClumpGoldenValues)
{
    const GrassClumpSample origin = GrassSampleClump(0.0f, 0.0f, 1.1f, 3u);
    EXPECT_EQ(origin.CellX, 0);
    EXPECT_EQ(origin.CellZ, 0);
    EXPECT_FLOAT_EQ(origin.ColorRand, 0.377299845f);
    EXPECT_FLOAT_EQ(origin.HeightRand, 0.655676484f);
    EXPECT_FLOAT_EQ(origin.FacingRand, 0.298224688f);
    EXPECT_FLOAT_EQ(origin.CenterX, 0.0516854376f);
    EXPECT_FLOAT_EQ(origin.CenterZ, 0.0312289894f);

    const GrassClumpSample offset = GrassSampleClump(3.7f, -2.4f, 1.1f, 3u);
    EXPECT_EQ(offset.CellX, 2);
    EXPECT_EQ(offset.CellZ, -3);
    EXPECT_FLOAT_EQ(offset.ColorRand, 0.771366894f);
    EXPECT_FLOAT_EQ(offset.HeightRand, 0.279884219f);
    EXPECT_FLOAT_EQ(offset.FacingRand, 0.344435632f);

    // Far from the origin: the cell-local distance form must not degrade out here.
    const GrassClumpSample farOut = GrassSampleClump(1000.5f, -999.25f, 1.1f, 3u);
    EXPECT_EQ(farOut.CellX, 909);
    EXPECT_EQ(farOut.CellZ, -909);
    EXPECT_FLOAT_EQ(farOut.ColorRand, 0.201008916f);
    EXPECT_FLOAT_EQ(farOut.HeightRand, 0.528636038f);
    EXPECT_FLOAT_EQ(farOut.FacingRand, 0.710813403f);

    const GrassClumpSample reseeded = GrassSampleClump(0.0f, 0.0f, 1.1f, 4u);
    EXPECT_EQ(reseeded.CellX, 0);
    EXPECT_EQ(reseeded.CellZ, -1);
    EXPECT_FLOAT_EQ(reseeded.ColorRand, 0.291421115f);
}

// The property the whole slice exists for: blades standing next to each other mostly belong to the
// same tuft, and blades a few clumps apart mostly do not. Both halves are needed — a function that
// returned a constant would pass the first half on its own.
TEST(GrassClumpModel, NeighbouringBladesShareATuftAndDistantOnesDoNot)
{
    constexpr float32 kClumpSize = 1.1f;
    constexpr uint32 kSamples = 2000;
    uint32 nearShared = 0;
    uint32 farShared = 0;
    for (uint32 i = 0; i < kSamples; ++i)
    {
        // A deterministic sweep rather than a PRNG, so a failure is reproducible from the index.
        const float32 x = -50.0f + static_cast<float32>(i) * 0.05f;
        const float32 z = 37.0f - static_cast<float32>(i) * 0.031f;
        const GrassClumpSample a = GrassSampleClump(x, z, kClumpSize, 3u);
        const GrassClumpSample nearBlade = GrassSampleClump(x + 0.1f, z, kClumpSize, 3u);
        const GrassClumpSample farBlade = GrassSampleClump(x + 4.0f * kClumpSize, z, kClumpSize, 3u);
        if (a.CellX == nearBlade.CellX && a.CellZ == nearBlade.CellZ)
            ++nearShared;
        if (a.CellX == farBlade.CellX && a.CellZ == farBlade.CellZ)
            ++farShared;
    }
    // 10 cm apart at a 1.1 m clump: such a pair straddles a boundary only near one, so the large
    // majority share. Measured 89 % on the shipped hash; the bound is loose enough to survive the
    // sample choice and tight enough that a per-blade (unclumped) assignment fails it outright.
    EXPECT_GT(nearShared, kSamples * 3u / 4u);
    // Four clumps apart, sharing is the coincidence it should be.
    EXPECT_LT(farShared, kSamples / 20u);
}

// Nearest-of-nine always has the centre cell's own site among its candidates, and that site is at
// most one cell away on each axis. A blade therefore can never be adopted by a tuft further off
// than the cell diagonal — the bound that makes "clump size" mean something in metres.
TEST(GrassClumpModel, TheAdoptingTuftIsNeverFurtherThanTheCellDiagonal)
{
    for (float32 clumpSize : {0.4f, 1.1f, 3.0f})
    {
        const float32 bound = clumpSize * 1.41421356f;
        for (uint32 i = 0; i < 500; ++i)
        {
            const float32 x = -120.0f + static_cast<float32>(i) * 0.47f;
            const float32 z = 61.0f - static_cast<float32>(i) * 0.29f;
            const GrassClumpSample c = GrassSampleClump(x, z, clumpSize, 3u);
            EXPECT_LE(ClumpDistance(x, z, c), bound * 1.0001f)
                << "clumpSize=" << clumpSize << " i=" << i;
        }
    }
}

TEST(GrassClumpModel, ClumpAssignmentStaysWellFormedAtWorldScaleCoordinates)
{
    for (float32 world : {0.0f, 2000.0f, -2000.0f, 100000.0f, -100000.0f})
    {
        const float32 z = world * 0.5f - 11.0f;
        const GrassClumpSample c = GrassSampleClump(world, z, 1.1f, 3u);
        EXPECT_GE(c.ColorRand, 0.0f) << "world=" << world;
        EXPECT_LT(c.ColorRand, 1.0f) << "world=" << world;
        EXPECT_GE(c.HeightRand, 0.0f) << "world=" << world;
        EXPECT_LT(c.HeightRand, 1.0f) << "world=" << world;
        EXPECT_GE(c.FacingRand, 0.0f) << "world=" << world;
        EXPECT_LT(c.FacingRand, 1.0f) << "world=" << world;
        // The winning site really is the one the cell index claims, at every scale.
        EXPECT_LE(ClumpDistance(world, z, c), 1.1f * 1.4143f) << "world=" << world;
    }
}

// Clump size is a metre quantity, not a shape knob: halving it must roughly quadruple how many
// tufts a fixed patch of ground holds.
TEST(GrassClumpModel, ClumpSizeSetsHowManyTuftsAPatchHolds)
{
    auto tuftsInPatch = [](float32 clumpSize) {
        std::set<std::pair<int32, int32>> tufts;
        for (uint32 i = 0; i < 200u; ++i)
        {
            for (uint32 j = 0; j < 200u; ++j)
            {
                const GrassClumpSample c = GrassSampleClump(
                    static_cast<float32>(i) * 0.1f, static_cast<float32>(j) * 0.1f, clumpSize, 3u);
                tufts.insert({c.CellX, c.CellZ});
            }
        }
        return tufts.size();
    };
    // A 20 m x 20 m patch: the tuft count tracks (20 / clumpSize)^2 to within the boundary cells
    // the window clips. Measured 373 at 1.1 m against the 368 lattice cells the patch spans.
    const size_t coarse = tuftsInPatch(2.2f);
    const size_t fine = tuftsInPatch(1.1f);
    EXPECT_GT(fine, coarse * 3u);
    EXPECT_LT(fine, coarse * 5u);
    EXPECT_GT(coarse, 60u);
    EXPECT_LT(coarse, 130u);
}

// Zero variance is EXACTLY the unclumped field, not merely close to it. "Inert at its off setting"
// has to mean bit-identical, or an author who dials a knob back to zero still gets a different
// field than the one they had before they touched it.
TEST(GrassClumpModel, ZeroVarianceIsExactlyTheAuthoredHeight)
{
    for (float32 heightRand : {0.0f, 0.25f, 0.5f, 0.9999f})
    {
        EXPECT_EQ(GrassClumpHeightMultiplier(heightRand, 0.0f), 1.0f);
        for (float32 height : {0.24f, 0.72f, 3.1415f})
            EXPECT_EQ(height * GrassClumpHeightMultiplier(heightRand, 0.0f), height);
    }
    // A live variance is symmetric about the authored height.
    EXPECT_FLOAT_EQ(GrassClumpHeightMultiplier(0.5f, 0.3f), 1.0f);
    EXPECT_FLOAT_EQ(GrassClumpHeightMultiplier(0.0f, 0.3f), 0.7f);
    EXPECT_FLOAT_EQ(GrassClumpHeightMultiplier(1.0f, 0.3f), 1.3f);
    // An out-of-range variance cannot invert a blade.
    EXPECT_GE(GrassClumpHeightMultiplier(0.0f, 5.0f), 0.0f);
}

// The tuft's shape: tallest at its site, ClumpTaper shorter at its edge, and no change at all at a
// taper of 0, so an author who dials it back gets the field they had before touching it.
TEST(GrassClumpModel, TaperShapesATuftFromItsSiteToItsEdge)
{
    for (float32 d : {0.0f, 0.3f, kGrassClumpTaperEdge, 2.0f})
        EXPECT_EQ(GrassClumpTaperMultiplier(d, 0.0f), 1.0f) << "d=" << d;
    EXPECT_EQ(GrassClumpTaperMultiplier(0.0f, 0.35f), 1.0f);
    EXPECT_FLOAT_EQ(GrassClumpTaperMultiplier(kGrassClumpTaperEdge, 0.35f), 0.65f);
    EXPECT_FLOAT_EQ(GrassClumpTaperMultiplier(1.5f, 0.35f), 0.65f);
    float32 previous = 1.0f;
    for (int step = 1; step <= 20; ++step)
    {
        const float32 m = GrassClumpTaperMultiplier(static_cast<float32>(step) * 0.05f, 0.35f);
        EXPECT_LE(m, previous) << "the taper rises again at step " << step;
        previous = m;
    }
    // An out-of-range taper cannot invert a blade.
    EXPECT_GE(GrassClumpTaperMultiplier(1.0f, 5.0f), 0.0f);
}

// The distance the taper reads is the blade's distance to the site it joined, in clump cells.
TEST(GrassClumpModel, DistanceCellsIsTheDistanceToTheAdoptingSite)
{
    constexpr float32 kClumpSize = 1.1f;
    for (float32 x : {-7.25f, 0.0f, 3.7f, 1000.5f})
    {
        for (float32 z : {-2.4f, 0.55f, 12.0f})
        {
            const GrassClumpSample c = GrassSampleClump(x, z, kClumpSize, 3u);
            EXPECT_NEAR(c.DistanceCells * kClumpSize, ClumpDistance(x, z, c), 2e-3f)
                << "x=" << x << " z=" << z;
        }
    }
}

// The clump code and the minimum-width scale ride in the instance's Flags word beside the LOD
// index, which is the whole reason both cost zero bytes per blade. No field may corrupt another.
TEST(GrassClumpModel, TheFlagsWordCarriesLodClumpCodeAndMinWidthIndependently)
{
    for (uint32 lod = 0; lod < 4u; ++lod)
    {
        for (uint32 code = 0; code <= 255u; ++code)
        {
            for (float32 scale : {0.0f, 0.5f, 1.0f, 3.25f, kGrassMaxWidthExpansion})
            {
                const uint32 flags = GrassPackFlags(lod, code, scale);
                EXPECT_EQ(GrassLodFromFlags(flags), lod) << "code=" << code << " scale=" << scale;
                EXPECT_EQ(GrassClumpCodeFromFlags(flags), code) << "lod=" << lod
                                                                << " scale=" << scale;
                // One quantization step over the encoded range, which is what the 16 bits buy.
                EXPECT_NEAR(GrassMinWidthScaleFromFlags(flags), scale,
                            kGrassMaxWidthExpansion / static_cast<float32>(kGrassMinWidthScaleMask))
                    << "lod=" << lod << " code=" << code;
            }
        }
    }
    // Out-of-range input is masked or clamped, never allowed to bleed into a neighbouring field.
    EXPECT_EQ(GrassLodFromFlags(GrassPackFlags(0u, 0xFFFFFFFFu, 0.0f)), 0u);
    EXPECT_EQ(GrassClumpCodeFromFlags(GrassPackFlags(0xFFFFFFFFu, 0u, 0.0f)), 0u);
    EXPECT_EQ(GrassLodFromFlags(GrassPackFlags(0u, 0u, 1.0e30f)), 0u);
    EXPECT_EQ(GrassClumpCodeFromFlags(GrassPackFlags(0u, 0u, 1.0e30f)), 0u);
    EXPECT_FLOAT_EQ(GrassMinWidthScaleFromFlags(GrassPackFlags(0u, 0u, 1.0e30f)),
                    kGrassMaxWidthExpansion);
    EXPECT_FLOAT_EQ(GrassMinWidthScaleFromFlags(GrassPackFlags(0u, 0u, -5.0f)), 0.0f);
    // Bits 26-31 are still unused, so nothing the packer writes may reach them.
    EXPECT_EQ(GrassPackFlags(3u, 255u, kGrassMaxWidthExpansion) >> 26u, 0u);
}

// The substitution the S3b bench rests on: main's vertex modifier reads Flags only through the LOD
// and clump-code accessors, so a placement compute that also writes the min-width field must be
// invisible to it. If either accessor could see those bits, running one binary's compute under the
// other binary's material would not be a controlled arm.
TEST(GrassClumpModel, TheLodAndClumpAccessorsAreBlindToTheMinWidthField)
{
    for (uint32 lod = 0; lod < 4u; ++lod)
    {
        for (uint32 code : {0u, 1u, 127u, 254u, 255u})
        {
            const uint32 without = GrassPackFlags(lod, code, 0.0f);
            for (float32 scale : {0.25f, 1.0f, 2.5f, kGrassMaxWidthExpansion})
            {
                const uint32 with = GrassPackFlags(lod, code, scale);
                EXPECT_EQ(GrassLodFromFlags(with), GrassLodFromFlags(without));
                EXPECT_EQ(GrassClumpCodeFromFlags(with), GrassClumpCodeFromFlags(without));
            }
        }
    }
}

TEST(GrassClumpModel, TheClumpCodeSpansItsEightBitsAcrossTheField)
{
    std::set<uint32> codes;
    for (uint32 i = 0; i < 4000u; ++i)
    {
        const GrassClumpSample c = GrassSampleClump(static_cast<float32>(i) * 1.7f,
                                                    static_cast<float32>(i) * -0.9f, 1.1f, 3u);
        codes.insert(GrassClumpCodeFromRand(c.ColorRand));
        EXPECT_LE(GrassClumpCodeFromRand(c.ColorRand), 255u);
    }
    // A quantizer that collapsed, or a hash that banded, would show up as a handful of codes.
    EXPECT_GT(codes.size(), 200u);
    // The round trip stays inside one quantization step.
    for (uint32 code : {0u, 1u, 127u, 254u, 255u})
        EXPECT_NEAR(static_cast<float32>(GrassClumpCodeFromRand(GrassClumpRandFromCode(code))),
                    static_cast<float32>(code), 1.0f);
}


// --- Site purity of the shader seed paths --------------------------------------------------------

// gl_InstanceIndex is the compacted slot a blade landed in, and the placement compute reallocates
// those slots with a subgroup atomicAdd every frame — workgroup completion order decides who gets
// which. A blade's slot is therefore NOT a stable identity: anything that seeds an attribute from
// it re-rolls every frame and reads as field-wide jitter on a perfectly static camera. That defect
// shipped once (the blade-lean jitter, fixed on probe/grass-churn) and clumping adds a second,
// larger family of per-blade attributes with exactly the same temptation.
//
// So this is a source sweep, not a value test: every seed path in the grass shaders must draw from
// the blade's SITE. It reads the shipped GLSL and fails on the pattern rather than waiting for a
// human to notice a shimmer. Each assertion carries a positive control — a scan that matched
// nothing would otherwise pass green, which is the failure mode this class of test is prone to.

#if defined(TERRAIN_GRASS_SHADER_SOURCE_DIR)

namespace
{

// COMMENTS ARE STRIPPED before any scan below. The rule is about what the shader COMPUTES, and a
// test that also matched prose would forbid the files from documenting the very rule they keep —
// which is exactly what this test did on its first run, firing on grass_clump.glsl's own header.
std::string StripComments(const std::string& src)
{
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size();)
    {
        if (src.compare(i, 2, "//") == 0)
        {
            while (i < src.size() && src[i] != '\n')
                ++i;
        }
        else if (src.compare(i, 2, "/*") == 0)
        {
            i += 2;
            while (i + 1 < src.size() && src.compare(i, 2, "*/") != 0)
                ++i;
            i = std::min(i + 2, src.size());
        }
        else
        {
            out.push_back(src[i]);
            ++i;
        }
    }
    return out;
}

// The source with every whitespace character removed, so a scan matches a statement however it is
// laid out.
std::string StripWhitespace(std::string source)
{
    source.erase(std::remove_if(source.begin(), source.end(), [](unsigned char c) { return std::isspace(c) != 0; }),
                 source.end());
    return source;
}

std::string ReadShaderSourceRaw(const std::string& name)
{
    const std::string path = std::string(TERRAIN_GRASS_SHADER_SOURCE_DIR) + "/" + name;
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.good()) << "could not open " << path;
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string ReadShaderSource(const std::string& name)
{
    return StripComments(ReadShaderSourceRaw(name));
}

// The body of the function that `signature` opens, from its first '{' up to the matching '}'.
// Empty when the signature is absent or the body does not close.
std::string FunctionBody(const std::string& src, const std::string& signature)
{
    const size_t start = src.find(signature);
    if (start == std::string::npos)
        return {};
    const size_t open = src.find('{', start);
    if (open == std::string::npos)
        return {};
    int depth = 0;
    for (size_t close = open; close < src.size(); ++close)
    {
        if (src[close] == '{')
            ++depth;
        else if (src[close] == '}' && --depth == 0)
            return src.substr(open, close - open);
    }
    return {};
}

// The argument text of every call to `callee(`, brace-matched so nested calls come back whole.
std::vector<std::string> CallArguments(const std::string& src, const std::string& callee)
{
    std::vector<std::string> args;
    const std::string needle = callee + "(";
    size_t at = 0;
    while ((at = src.find(needle, at)) != std::string::npos)
    {
        // Skip the declaration/definition site and any identifier that merely ENDS with the name.
        const bool boundedLeft = at == 0 || (!std::isalnum(static_cast<unsigned char>(src[at - 1])) &&
                                             src[at - 1] != '_');
        size_t i = at + needle.size();
        int depth = 1;
        const size_t start = i;
        for (; i < src.size() && depth > 0; ++i)
        {
            if (src[i] == '(')
                ++depth;
            else if (src[i] == ')')
                --depth;
        }
        if (boundedLeft && depth == 0)
            args.push_back(src.substr(start, i - 1 - start));
        at = at + needle.size();
    }
    return args;
}

bool MentionsInstanceSlot(const std::string& text)
{
    return text.find("gl_InstanceIndex") != std::string::npos || text.find("instanceIdx") != std::string::npos ||
           text.find("gl_GlobalInvocationID") != std::string::npos || text.find("slot") != std::string::npos;
}

} // namespace

// The two files this slice adds or extends are pure site functions end to end: the instance slot
// must not appear in them at all.
TEST(GrassShaderSitePurity, TheClumpAndPlacementMirrorsNeverSeeTheInstanceSlot)
{
    for (const char* name : {"grass_clump.glsl", "grass_placement.glsl"})
    {
        const std::string src = ReadShaderSource(name);
        // Positive control: prove we read the file we think we did, and that the comment stripper
        // left the code behind, before trusting the file's silence about the instance slot.
        ASSERT_GT(src.size(), 200u) << name << " read back empty, truncated, or stripped to nothing";
        EXPECT_NE(src.find("GrassHashSite"), std::string::npos)
            << name << " does not look like the placement/clump mirror";
        EXPECT_EQ(src.find("gl_InstanceIndex"), std::string::npos)
            << name << " seeds from the instance slot, which is reallocated every frame";
    }
    // The clump mirror specifically must expose the sampler this suite pins.
    EXPECT_NE(ReadShaderSource("grass_clump.glsl").find("GrassSampleClump"), std::string::npos);
}

// The placement compute has no such builtin, and must not grow one: every blade attribute it
// writes has to be derivable before the blade is allocated a slot at all.
TEST(GrassShaderSitePurity, ThePlacementComputeNeverSeedsFromAnInstanceSlot)
{
    const std::string src = ReadShaderSource("terrain_grass_place.comp");
    ASSERT_NE(src.find("GrassSampleClump"), std::string::npos)
        << "positive control failed: the compute no longer samples the clump lattice";
    EXPECT_EQ(src.find("gl_InstanceIndex"), std::string::npos);
}

// The vertex modifier legitimately uses gl_InstanceIndex to SUBSCRIPT the instance buffer — that is
// what it is for. What it must never do is feed it to a hash: the subscript reads a blade's data,
// a hash of the subscript invents data that changes when the slot changes.
TEST(GrassShaderSitePurity, NoHashInTheVertexModifierIsSeededFromTheInstanceSlot)
{
    const std::string src = ReadShaderSource("terrain_grass_vertex_modifier.glsl");
    // The wind noise runs in the wind kernel, one invocation per slot: the same rule holds there.
    const std::string windPath = ReadShaderSource("grass_wind.glsl") + ReadShaderSource("terrain_grass_wind.comp");

    const std::vector<std::string> hashArgs = CallArguments(src, "hash11");
    const std::vector<std::string> noiseArgs = CallArguments(windPath, "WindSimplexNoise2D");
    // Positive controls: a scanner that matched nothing would pass every assertion below.
    ASSERT_FALSE(hashArgs.empty()) << "found no hash11 call sites - the scan is not working";
    ASSERT_FALSE(noiseArgs.empty()) << "found no WindSimplexNoise2D call sites - the scan is not working";

    for (const std::string& arg : hashArgs)
        EXPECT_FALSE(MentionsInstanceSlot(arg))
            << "hash11(" << arg << ") is seeded from the instance slot, which is reallocated by a "
               "subgroup atomicAdd every frame";
    for (const std::string& arg : noiseArgs)
        EXPECT_FALSE(MentionsInstanceSlot(arg))
            << "WindSimplexNoise2D(" << arg << ") is seeded from the instance slot";

    // The control that keeps the scan honest in the other direction: the file really does use the
    // instance slot somewhere (to subscript the buffer), so "no mentions in hash arguments" is a
    // statement about WHERE it is used, not about the file being empty of it.
    EXPECT_NE(src.find("gl_InstanceIndex"), std::string::npos)
        << "the vertex modifier no longer reads the instance buffer at all - this test's premise "
           "has changed and its scan needs revisiting";
}

TEST(GrassPlacement, PlacementNeverReadsTheWindFieldsOmittedFromItsKey)
{
    for (const char* name : {"terrain_grass_plan.comp", "terrain_grass_classify.comp", "terrain_grass_place.comp",
                             "grass_placement.glsl", "grass_clump.glsl", "grass_ground_height.glsl",
                             "grass_root_ground_color.glsl", "grass_surface_pages.glsl"})
    {
        const std::string src = StripWhitespace(ReadShaderSource(name));
        ASSERT_FALSE(src.empty()) << name;
        EXPECT_EQ(src.find(".GrassWind"), std::string::npos)
            << name << " reads a wind field that GrassPlacementElisionInputs omits from the placement key";
    }
}

// A rejected slot can retain unrelated data from an earlier placement in every other field.
TEST(GrassEmptySlot, ARejectedSlotWritesOnlyItsSizeAndNeverUsesItsOldPosition)
{
    const auto place =
        StripWhitespace(FunctionBody(ReadShaderSource("terrain_grass_place.comp"), "uint emitCellSlots("));
    const auto vertex = StripWhitespace(FunctionBody(ReadShaderSource("terrain_grass_vertex_modifier.glsl"),
                                                     "void ModifyVertex("));
    const size_t accepted = place.find("if(accepted)");
    ASSERT_NE(accepted, std::string::npos);
    EXPECT_NE(FunctionBody(place, "if(accepted)").find("outInstances[index]=blade;"), std::string::npos);
    const auto rejected = FunctionBody(place.substr(accepted), "else");
    EXPECT_EQ(std::count(rejected.begin(), rejected.end(), ';'), 2);
    EXPECT_NE(rejected.find("outInstances[index].BladeHeight=0.0;"), std::string::npos);
    EXPECT_NE(rejected.find("outInstances[index].BladeWidth=0.0;"), std::string::npos);
    const size_t leave = vertex.find("return;");
    ASSERT_NE(leave, std::string::npos);
    EXPECT_LT(vertex.find("v.position=vec3(0.0);"), leave);
    EXPECT_GT(vertex.find("blade.WorldX"), leave);
}

TEST(GrassWindClock, CalmRootsKeepTheirRestingLeanWithoutSamplingAnimatedNoise)
{
    const auto src = ReadShaderSource("grass_wind.glsl");
    const auto lean = StripWhitespace(FunctionBody(src, "vec2 GrassWindEndpoint("));
    const size_t calm = lean.find("if(!hasScene&&!hasVolumes)");
    ASSERT_NE(calm, std::string::npos);
    const size_t rest = lean.find("returnrestDir*tp.GrassWindRestingLean;", calm);
    ASSERT_NE(rest, std::string::npos);
    EXPECT_LT(lean.find("gust=0.0;", calm), rest);
    EXPECT_LT(lean.find("gate=0.0;", calm), rest);
    EXPECT_LT(rest, lean.find("GrassWeatherResponse("));
    EXPECT_EQ(lean.find("GrassBladeLeanAt("), std::string::npos);
    const auto weather = StripWhitespace(FunctionBody(src, "vec2 GrassWeatherResponse("));
    const auto moving = weather.find("WindGustStrengthAndDetail(");
    ASSERT_NE(moving, std::string::npos);
    EXPECT_LT(weather.find("if(sway<=0.0)"), moving);
}

// The draws cover every reserved slot, and a rejected candidate keeps its slot as a blade of zero
// height and width. ModifyVertex must leave such a blade before it reads the terrain, the wind or
// the noise, or each empty slot costs a real blade's vertex work in the prepass and the colour pass.
TEST(GrassEmptySlot, TheModifierLeavesAZeroBladeBeforeAnyTerrainWindOrNoiseRead)
{
    const std::string body =
        FunctionBody(ReadShaderSource("terrain_grass_vertex_modifier.glsl"), "void ModifyVertex(");
    ASSERT_FALSE(body.empty()) << "the vertex modifier has no ModifyVertex body that closes";

    std::smatch zeroBlade;
    const std::regex zeroBladeTest(
        R"(if\s*\(\s*blade\.BladeHeight\s*<=\s*0\.0\s*&&\s*blade\.BladeWidth\s*<=\s*0\.0\s*\))");
    ASSERT_TRUE(std::regex_search(body, zeroBlade, zeroBladeTest)) << "ModifyVertex does not test for a zero blade";
    const size_t test = static_cast<size_t>(zeroBlade.position(0));
    const size_t leave = body.find("return;", test);
    ASSERT_NE(leave, std::string::npos) << "the zero-blade test is not followed by a return";
    EXPECT_LT(body.find("grassInstances["), test) << "the zero-blade test runs before the blade is read";
    // Every vertex of the blade gets the same point: nothing on the way out reads the vertex attribute.
    EXPECT_EQ(body.substr(test, leave - test).find("aBlade"), std::string::npos);

    for (const char* work : {"terrains[", "sampleHeight01(", "sampleTerrainNormalWS(", "grassBladeWinds[",
                             "GrassBuildBladeVertex("})
    {
        const size_t at = body.find(work);
        // Positive control: the order check below passes for a call that the body does not make.
        ASSERT_NE(at, std::string::npos) << "ModifyVertex does not call " << work;
        EXPECT_LT(leave, at) << work << " runs before the zero-blade return, so an empty slot pays for it";
    }

    // The wind kernel leaves the same blade before it resolves any wind.
    const std::string kernel = FunctionBody(ReadShaderSource("terrain_grass_wind.comp"), "void main(");
    ASSERT_TRUE(std::regex_search(kernel, zeroBlade, zeroBladeTest)) << "the wind kernel does not test for a zero blade";
    const size_t kernelTest = static_cast<size_t>(zeroBlade.position(0));
    const size_t kernelLeave = kernel.find("return;", kernelTest);
    const size_t resolve = kernel.find("GrassResolveBladeWind(");
    ASSERT_NE(resolve, std::string::npos) << "the wind kernel does not resolve the wind";
    EXPECT_LT(kernelLeave, resolve) << "the wind kernel resolves the wind of an empty slot";
}

TEST(GrassMotionEndpoint, WidthMatchesPlacementAtALargeRenderOriginAndNearTheEye)
{
    using GrassFloorThinningShader::GrassPreviousWidthScale;
    using GrassFloorThinningShader::GrassWidthCenter;
    using GrassFloorThinningShader::vec3;
    const vec3 forward(0.0f, 0.0f, 1.0f);
    const vec3 up(0.0f, 1.0f, 0.0f);

    // Placement rounds the center in world space before subtracting the origin.
    // At this altitude 0.165 meters rounds to 0.125 meters.
    const vec3 center = GrassWidthCenter(vec3(0.0f, 1048576.0f, 10.0f), 0.33f, vec3(0.0f, 1048576.0f, 0.0f));
    const vec3 relative = center - vec3(0.0f, 0.30f, 0.0f);
    EXPECT_FLOAT_EQ(center.y, 0.125f);
    EXPECT_NEAR(GrassPreviousWidthScale(relative, forward, forward, up, 2000.0f, 0.33f),
                1.5f / (0.175f * 1000.0f / 100.0f) / 0.33f, 1.0e-5f);

    // At the clamped depth an end-on width still projects to zero pixels.
    EXPECT_EQ(GrassPreviousWidthScale(vec3(0.0f, 0.0f, -0.1f), forward, forward, up, 256.0f, 0.3f),
              GrassFloorThinningShader::kGrassMaxWidthExpansion);
    // The W row of an orthographic projection has no spatial part.
    EXPECT_EQ(GrassPreviousWidthScale(relative, forward, vec3(0.0f, 0.0f, 0.0f), up, 256.0f, 0.3f), 0.0f);
}

// Both the facing rule and the width floor use the eye for their endpoint.
TEST(GrassMotionEndpoint, TheVertexStageShapesThePreviousBladeFromThePreviousCamera)
{
    const std::string modifier = StripWhitespace(ReadShaderSource("terrain_grass_vertex_modifier.glsl"));
    ASSERT_GT(modifier.size(), 200u) << "the vertex modifier read back empty or stripped to nothing";
    EXPECT_NE(modifier.find("vec3eyeRel=GE_EndpointCameraEyeRel();"), std::string::npos)
        << "the blade does not take the eye of its endpoint";
    EXPECT_EQ(modifier.find("GE_CameraEyeRel()"), std::string::npos) << "the blade reads this frame's eye";
    EXPECT_NE(modifier.find("minWidthScale=GrassFloorScaleAtPreviousEndpoint("),
              std::string::npos)
        << "the previous blade keeps this frame's floor";
    EXPECT_NE(modifier.find("transpose(MotionParams.uMotionPrevViewProj)"),
              std::string::npos)
        << "the previous floor is not measured through the previous view-projection";
}

// The wind kernel resolves the wind once per blade per frame at the view's animation clock and, when the draws
// export a previous motion endpoint, at the clock of the view's previous frame; the node passes both in. The
// vertex stage reads the record and samples no wind. It reads no clock: at the previous motion endpoint it takes
// the previous lean. A second clock from wall time (a `uTimeSeconds` field) would skip the clock's cap and double
// every authored speed.
TEST(GrassWindClock, TheWindKernelResolvesTheWindAtTheViewClockAndTheVertexStageReadsIt)
{
    const std::string modifier = ReadShaderSource("terrain_grass_vertex_modifier.glsl");
    const std::string kernel = ReadShaderSource("terrain_grass_wind.comp");
    // Positive controls: prove the files were read and survived the comment strip.
    ASSERT_GT(modifier.size(), 200u) << "the vertex modifier read back empty or stripped to nothing";
    ASSERT_GT(kernel.size(), 200u) << "the wind kernel read back empty or stripped to nothing";
    EXPECT_NE(StripWhitespace(kernel).find("GrassResolveBladeWind(tp,previousTp,vec2(blade.WorldX,blade.WorldZ),"
                                           "GrassBladeDrawnRootY(blade,tp),WindParams.TimeSeconds,"
                                           "WindParams.PrevTimeSeconds,WindParams.ResolvePrevious!=0u)"),
              std::string::npos)
        << "the wind kernel does not resolve the blade's wind at the two clocks its params carry";
    EXPECT_NE(StripWhitespace(kernel).find("WindParams.ResolvePrevious!=0u?GrassPreviousWindSettings(tp,"
                                           "blade.TerrainIndex):tp"),
              std::string::npos)
        << "the wind kernel does not take the previous wind settings for the previous lean";
    EXPECT_NE(modifier.find("grassBladeWinds[instanceIdx]"), std::string::npos)
        << "the vertex modifier does not read the blade's wind record";
    for (const char* work : {"sampleWindField", "restingLeanDir", "WindSimplexNoise2D", "grassApplyWindVolumes",
                             "deformationTimeSeconds", "Light.uTimeParams"})
        EXPECT_EQ(modifier.find(work), std::string::npos) << "the vertex modifier still evaluates " << work;
    EXPECT_NE(StripWhitespace(modifier).find("GE_IsPreviousMotionEndpoint()?bladeWind.PrevLean:bladeWind.Lean"),
              std::string::npos)
        << "the vertex modifier does not take the previous lean at the previous motion endpoint";
    EXPECT_EQ(kernel.find("Light.uTimeParams"), std::string::npos)
        << "the wind kernel reads the light block's clock instead of its own params";

    for (const char* name : {"terrain_grass_vertex_modifier.glsl", "terrain_grass_surface.glsl",
                             "terrain_grass_place.comp", "grass_placement.glsl", "grass_clump.glsl",
                             "grass_wind.glsl", "grass_blade_wind.glsl", "terrain_grass_wind.comp"})
    {
        const std::string src = ReadShaderSource(name);
        ASSERT_GT(src.size(), 200u) << name << " read back empty, truncated, or stripped to nothing";
        EXPECT_EQ(src.find("uTimeSeconds"), std::string::npos)
            << name << " carries a second, wall-derived clock alongside Light.uTimeParams: summing "
                       "them defeats the animation clock's hitch cap and doubles the wind rate";
    }
}

// The previous lean takes the wind settings of the view's previous frame: GrassPreviousWindSettings copies each
// wind field of the previous params element by name. A wind field that the copy leaves out keeps this frame's
// value at the previous endpoint, so a change of that setting gives a wrong vector for one frame.
TEST(GrassWindClock, ThePreviousLeanTakesEveryWindFieldOfThePreviousFrame)
{
    const std::string kernel = ReadShaderSource("terrain_grass_wind.comp");
    const std::string entry = FunctionBody(kernel, "struct TerrainParamsEntry");
    const std::string copy = StripWhitespace(FunctionBody(kernel, "TerrainParamsEntry GrassPreviousWindSettings("));
    ASSERT_FALSE(entry.empty()) << "the wind kernel declares no TerrainParamsEntry";
    ASSERT_FALSE(copy.empty()) << "the wind kernel has no GrassPreviousWindSettings body";

    std::set<std::string> windFields;
    const std::regex windField(R"(\b(GrassWind\w+)\s*;)");
    for (std::sregex_iterator it(entry.begin(), entry.end(), windField), end; it != end; ++it)
        windFields.insert((*it)[1].str());
    // Positive control: the scan finds the first and the last wind field of the entry.
    ASSERT_TRUE(windFields.count("GrassWindStrength") == 1 && windFields.count("GrassWindFlutterSpeed") == 1)
        << "the scan found no wind fields in TerrainParamsEntry";

    // The wind path reads only wind fields of the entry, so a setting under another name cannot skip the copy.
    const std::string windPath = ReadShaderSource("grass_wind.glsl") + ReadShaderSource("grass_wind_volumes.glsl");
    const std::regex entryField(R"(\btp\.(\w+))");
    for (std::sregex_iterator it(windPath.begin(), windPath.end(), entryField), end; it != end; ++it)
        EXPECT_EQ(windFields.count((*it)[1].str()), 1u)
            << "the wind path reads tp." << (*it)[1].str() << ", which GrassPreviousWindSettings does not copy";

    for (const std::string& field : windFields)
        EXPECT_NE(copy.find("tp." + field + "=previous." + field + ";"), std::string::npos)
            << "GrassPreviousWindSettings does not copy " << field << ": the previous lean takes this frame's value";
}

// The ground resolves in one place. GrassGroundSource tests what that place decides; this tests that
// both stages include it. A shader with its own tap keeps those tests green while the blade and its
// ground disagree.
TEST(GrassSurfaceSharing, BothStagesResolveTheGroundThroughTheSharedInclude)
{
    // The placement and the classify kernel read the ground through grass_ground_height.glsl.
    for (const char* name : {"grass_ground_height.glsl", "terrain_grass_surface.glsl"})
    {
        const std::string src = ReadShaderSource(name);
        ASSERT_GT(src.size(), 200u) << name << " read back empty, truncated, or stripped to nothing";
        EXPECT_NE(src.find("TerrainGrass/grass_surface_pages.glsl"), std::string::npos)
            << name << " does not include the shared ground resolve";
        EXPECT_EQ(src.find("uniform GrassSurfaceParamsBuffer"), std::string::npos)
            << name << " re-declares the surface params block the shared include owns";
    }
    for (const char* name : {"terrain_grass_place.comp", "terrain_grass_classify.comp"})
    {
        const std::string src = ReadShaderSource(name);
        EXPECT_NE(src.find("TerrainGrass/grass_ground_height.glsl"), std::string::npos)
            << name << " does not include the shared ground height";
        EXPECT_EQ(src.find("uniform GrassSurfaceParamsBuffer"), std::string::npos)
            << name << " re-declares the surface params block the shared include owns";
    }

    // The surface reaches the splat only through the shared resolve: the struct field plus the one
    // argument handed to GrassSurface_UnifiedSplat. A third mention is a direct or aliased tap.
    const std::string surface = StripWhitespace(ReadShaderSource("terrain_grass_surface.glsl"));
    EXPECT_NE(surface.find("GrassSurface_UnifiedSplat(tp.SplatmapBindless,uv)"), std::string::npos)
        << "the grass surface no longer takes its ground weights from the shared resolve";
    size_t splatmapMentions = 0;
    for (size_t at = surface.find("SplatmapBindless"); at != std::string::npos;
         at = surface.find("SplatmapBindless", at + 1))
        ++splatmapMentions;
    EXPECT_EQ(splatmapMentions, 2u) << "terrain_grass_surface.glsl mentions SplatmapBindless " << splatmapMentions
                                    << " times; only the struct field and the shared resolve's argument are allowed";

    // The extraction markers are comments, so this reads the raw file.
    const std::string sharedRaw = ReadShaderSourceRaw("grass_surface_pages.glsl");
    ASSERT_GT(sharedRaw.size(), 200u) << "the shared resolve read back empty or truncated";
    for (const char* marker : {"// GE_SHARED_GRASS_GROUND_SOURCE_BEGIN", "// GE_SHARED_GRASS_GROUND_SOURCE_END"})
        EXPECT_NE(sharedRaw.find(marker), std::string::npos)
            << "the extraction marker " << marker << " GrassGroundSourceExtracted.h is generated from is gone";
}

// The blade and the ground under it read one locate: the placement hands the terrain fragment's own
// resolve (CBT_SurfPagesAt, cbt_surface_pages.glsl) the footprint of a pixel on the ground at the root,
// and GrassGroundFootprint executes that footprint against the fragment's derivatives.
TEST(GrassSurfaceSharing, ThePlacementReadsTheGroundsOwnLocateAtTheGroundsLevel)
{
    const std::string shared = StripWhitespace(ReadShaderSource("grass_surface_pages.glsl"));
    EXPECT_NE(shared.find("returnCBT_SurfPagesAt(uv,footprint,tp.WorldSizeX,tp.WorldSizeZ,Surface.SurfacePageBase,"),
              std::string::npos)
        << "the grass no longer reads the surface through the terrain fragment's resolve";
    const std::string groundHeight = StripWhitespace(ReadShaderSource("grass_ground_height.glsl"));
    EXPECT_NE(groundHeight.find("#include\"cbt_surface_pages.glsl\""), std::string::npos)
        << "the shared ground height does not include the terrain's surface page resolve";
    const std::string placement = StripWhitespace(ReadShaderSource("terrain_grass_place.comp"));
    EXPECT_NE(shared.find("returnGrassSurface_HeightPaged(row)&&Surface.SurfacePlanes!=0u;"), std::string::npos)
        << "a terrain with only height pages needs no surface footprint";
    EXPECT_NE(placement.find("if(GrassSurface_HasPages(row)){"), std::string::npos);
    EXPECT_EQ(placement.find("GrassSurface_PagedHeight01(uv)"), std::string::npos)
        << "the center of the slope stencil already supplied the root height";
    EXPECT_NE(placement.find("g.Pages=GrassSurface_Pages(tp,uv,grassGroundPixelFootprint(tp,uv,rootWS,g.Height01));"),
              std::string::npos)
        << "the placement reads the pages at a level other than the ground's pixel footprint";
    EXPECT_NE(placement.find("returnGrassSurface_GroundPixelFootprintAcrossFaces("), std::string::npos)
        << "the placement's footprint is not the shared one the host suite executes";
}


TEST(GrassSurfaceSharing, OnlyTheSurfaceFootprintNeedsHeightBeforeMaskAcceptance)
{
    const std::string placement = StripWhitespace(ReadShaderSource("terrain_grass_place.comp"));
    const std::string ground = FunctionBody(placement, "GrassGroundgrassGroundAt(");
    const std::string footprint = FunctionBody(ground, "if(GrassSurface_HasPages(row))");
    ASSERT_FALSE(footprint.empty());
    EXPECT_NE(footprint.find("g.Height01=GrassGroundHeight01(row,tp,uv);"), std::string::npos);
    EXPECT_NE(footprint.find("g.HasHeight=true;"), std::string::npos);
    EXPECT_EQ(ground.find("GrassGroundHeight01("), ground.rfind("GrassGroundHeight01("));

    const std::string emit = FunctionBody(placement, "uintemitCellSlots(");
    const std::string accepted = FunctionBody(emit, "if(mask>0.0&&s.MaskRand<=mask)");
    EXPECT_NE(accepted.find("if(!ground.HasHeight)ground.Height01=GrassGroundHeight01(uint(siteIdx),stp,uv);"),
              std::string::npos);
    EXPECT_EQ(emit.find("GrassGroundHeight01("), emit.rfind("GrassGroundHeight01("));
}


// A blade's grounded end is the terrain's own resolved colour, UNSCALED. Any factor on it is a
// value step at the contact line, and a blade that reads darker than the ground it grows out of is
// the wrong way round — the base is supposed to disappear into its surroundings. The contact is
// structural rather than authored, so nothing outside this expression can express that factor, and
// the expression is therefore what holds the invariant.
TEST(GrassContactIdentity, TheGroundedEndTakesTheTerrainColourAndOcclusionUnscaled)
{
    const std::string surface = ReadShaderSource("terrain_grass_surface.glsl");
    ASSERT_GT(surface.size(), 200u) << "the grass surface read back empty or stripped to nothing";

    // The one mix that spans the blade's ground handover: grounded end to canopy end, weighted by
    // the handover itself.
    std::vector<std::string> scheduleMixes;
    for (const std::string& arg : CallArguments(surface, "mix"))
        if (arg.find("groundedEnd") != std::string::npos &&
            arg.find("groundedRise") != std::string::npos)
            scheduleMixes.push_back(arg);
    ASSERT_EQ(scheduleMixes.size(), 1u)
        << "expected exactly one groundedEnd-to-canopy handover mix in the grass surface, found "
        << scheduleMixes.size() << " — re-point this scan before trusting it";

    std::string grounded = scheduleMixes[0].substr(0, scheduleMixes[0].find(','));
    grounded.erase(std::remove_if(grounded.begin(), grounded.end(),
                                  [](unsigned char c) { return std::isspace(c) != 0; }),
                   grounded.end());
    EXPECT_EQ(grounded, "groundedEnd")
        << "the grounded end of the blade's ground handover is `" << grounded
        << "`, not the grounded colour itself — a scaled contact reads as a colour mismatch at the "
           "root rather than as the blade being seated in its ground";
    // And the grounded colour is the terrain's own, unscaled, whenever Splat Root Color is on.
    std::string stripped = surface;
    stripped.erase(std::remove_if(stripped.begin(), stripped.end(),
                                  [](unsigned char c) { return std::isspace(c) != 0; }),
                   stripped.end());
    EXPECT_NE(stripped.find("vec3groundedEnd=((tp.GrassEnabled&2u)!=0u)?terrainColor:rootColor;"),
              std::string::npos)
        << "the grounded colour is no longer the unscaled terrain colour under Splat Root Color";

    // The blade reflects as the ground over a longer span than it is coloured as the ground, so the
    // write that weights its face-on reflection reads the reflection's handover, not the colour's.
    std::vector<std::string> weightWrites;
    for (const std::string& arg : CallArguments(surface, "GrassBladeSpecularWeight"))
        if (arg.find("float") == std::string::npos)
            weightWrites.push_back(arg);
    ASSERT_EQ(weightWrites.size(), 1u)
        << "expected exactly one specular weight write in the grass surface, found " << weightWrites.size();
    EXPECT_NE(weightWrites[0].find("reflectionRise"), std::string::npos)
        << "the specular weight reads `" << weightWrites[0]
        << "`, not the reflection's handover: the leaf colour shows at the base before the contact fades";
    EXPECT_EQ(weightWrites[0].find("groundedRise"), std::string::npos)
        << "the specular weight reads the colour's handover `" << weightWrites[0] << "`";

    // The contact's indirect light: the blade root and the ground under a full field take the same
    // canopy occlusion, executed on the shipped shared block, at every depth a row can carry.
    // At every coverage a field edge or a region can leave, too: the root and the ground beside it
    // take the same occlusion.
    namespace C = GrassCanopyShader;
    for (float32 depth : {0.0f, 0.1f, Terrain::TerrainGrassCanopyOcclusionDepth(Terrain::TerrainGPUParams{}, 1.0f),
                          Terrain::kTerrainGrassCanopyOcclusionMax})
    {
        for (float32 coverage : {0.25f, 0.5f, 1.0f})
        {
            EXPECT_FLOAT_EQ(C::GrassBladeCanopyOcclusion(depth, coverage, 0.0f),
                            C::GrassGroundCanopyOcclusion(depth, coverage))
                << "depth " << depth << " coverage " << coverage;
            EXPECT_FLOAT_EQ(C::GrassBladeCanopyOcclusion(depth, coverage, 1.0f), 1.0f)
                << "the canopy occludes the top of the blade at depth " << depth;
        }
        EXPECT_LT(C::GrassGroundCanopyOcclusion(depth, 0.5f), 1.0f + 1e-6f);
        if (depth > 0.0f)
        {
            EXPECT_GT(C::GrassGroundCanopyOcclusion(depth, 0.5f), C::GrassGroundCanopyOcclusion(depth, 1.0f))
                << "a half-covered ground is less occluded than a full field";
        }
    }
    // The field coverage is the placement's spawn probability: the splat coverage times the region's
    // density, and nothing where a region removes the grass. There the ground takes no occlusion.
    EXPECT_FLOAT_EQ(C::GrassFieldCoverage(0.8f, C::vec2(1.0f, 1.0f)), 0.8f);
    EXPECT_FLOAT_EQ(C::GrassFieldCoverage(0.8f, C::vec2(1.0f, 0.5f)), 0.4f);
    EXPECT_EQ(C::GrassFieldCoverage(0.8f, C::vec2(1.0f, 0.0f)), 0.0f);
    EXPECT_EQ(C::GrassFieldCoverage(0.8f, C::vec2(0.0f, 1.0f)), 0.0f);
    EXPECT_EQ(C::GrassGroundCanopyOcclusion(Terrain::kTerrainGrassCanopyOcclusionMax,
                                            C::GrassFieldCoverage(1.0f, C::vec2(1.0f, 0.0f))),
              1.0f);
    // And both sides apply it, from the one row field, on the ground where the placement spawns.
    EXPECT_NE(stripped.find("floatcanopyOcclusion=GrassBladeCanopyOcclusion("
                            "tp.GrassCanopyOcclusion,vGrassSpineAndCoverage.w,t);"),
              std::string::npos)
        << "the blade no longer takes the row's canopy depth at its site's coverage and its own height";
    const std::string vertex = ReadShaderSource("terrain_grass_vertex_modifier.glsl");
    EXPECT_NE(vertex.find("GrassUnpackCoverage(blade.RandAndCoverage)"), std::string::npos)
        << "the vertex stage no longer hands the surface the coverage its site was placed with";
    EXPECT_NE(stripped.find("o.baseColor=col;o.lightVisibility=canopyOcclusion;"), std::string::npos)
        << "the blade no longer hands its canopy shade to the lighting as the light that reaches it";
    std::ifstream groundFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl");
    ASSERT_TRUE(groundFile.good()) << "cannot read cbt_surface.glsl";
    std::string ground = StripComments(std::string((std::istreambuf_iterator<char>(groundFile)),
                                                   std::istreambuf_iterator<char>()));
    ground.erase(std::remove_if(ground.begin(), ground.end(),
                                [](unsigned char c) { return std::isspace(c) != 0; }),
                 ground.end());
    EXPECT_NE(ground.find("GrassGroundCanopyOcclusion(tp.GrassCanopyOcclusion,GrassFieldCoverage(GrassSplatCoverage(weights,"),
              std::string::npos)
        << "the ground no longer occludes by the row's canopy depth over the placement's field coverage";
    EXPECT_NE(ground.find("CBT_GrassRegionControls(tp,sIn.uv0)));"), std::string::npos)
        << "the ground's field coverage no longer reads the grass region controls";
    EXPECT_NE(ground.find("o.baseColor=baseColor;o.lightVisibility=grassCanopy;"), std::string::npos)
        << "the ground no longer hands its canopy shade to the lighting as the light that reaches it";
    EXPECT_NE(ground.find("floatgrassCanopy=1.0;if(tp.GrassCanopyOcclusion>0.0){grassCanopy=GrassGroundCanopyOcclusion("),
              std::string::npos)
        << "a terrain with no grass depth now pays for the ground's coverage reads";
    EXPECT_NE(ground.find("if(sp.AtlasGrassBindless==0u&&sp.AtlasGrassCoarseBindless==0u)returnvec2(1.0);"
                          "AtlasResolver=CBT_SurfResolve(uv,sp);"),
              std::string::npos)
        << "the ground resolves the atlas for a grass control map that is not bound";
    std::string placement = ReadShaderSource("terrain_grass_place.comp");
    placement.erase(std::remove_if(placement.begin(), placement.end(),
                                   [](unsigned char c) { return std::isspace(c) != 0; }),
                    placement.end());
    EXPECT_NE(placement.find("returnGrassSplatCoverage(weights,"), std::string::npos)
        << "the placement no longer spawns by the coverage the ground darkens by";
    const std::string emit = FunctionBody(placement, "uintemitCellSlots(");
    EXPECT_LT(emit.find("floatmask=0.0;"), emit.find("if(ground.Readable)"))
        << "unreadable ground must start with zero coverage";
    const std::string readable = FunctionBody(emit, "if(ground.Readable)");
    EXPECT_NE(readable.find("weights=grassGroundWeights(stp,uv,ground);"), std::string::npos);
    EXPECT_NE(readable.find("mask=GrassFieldCoverage(grassMaskFactor(stp,weights,ground),regional);"), std::string::npos)
        << "the placement no longer spawns by the shared field coverage";
    EXPECT_EQ(emit.find("grassGroundWeights("), emit.rfind("grassGroundWeights("))
        << "the accepted blade recomputes the weights that determined its mask";
    const std::string accepted = FunctionBody(emit, "if(mask>0.0&&s.MaskRand<=mask)");
    EXPECT_NE(accepted.find("root.Weights=weights;"), std::string::npos)
        << "root color must use the same ground weights as the placement mask";
    EXPECT_NE(placement.find("GrassPackRandAndCoverage(s.WidthRand,mask)"), std::string::npos)
        << "the placement no longer stores the coverage it spawned the blade by";
}

// The canopy depth is the field's one-sided coverage at the camera, blades/m2 x width x height,
// scaled and capped, and nothing where no blade stands.
TEST(GrassContactIdentity, TheCanopyDepthIsTheFieldsCoverageAndZeroWhereNoBladeStands)
{
    Terrain::TerrainGPUParams meadow{};
    meadow.GrassEnabled = Terrain::kTerrainGrassBitEnabled;
    const float32 cover = 21.0f * 0.036f * 0.72f;
    EXPECT_NEAR(Terrain::TerrainGrassCanopyOcclusionDepth(meadow, 1.0f),
                cover * Terrain::kTerrainGrassCanopyOcclusionScale, 1e-6f);
    // Canopy Shade scales the physical depth: 0 is open ground under the grass, 2 twice the shade.
    EXPECT_EQ(Terrain::TerrainGrassCanopyOcclusionDepth(meadow, 0.0f), 0.0f);
    EXPECT_NEAR(Terrain::TerrainGrassCanopyOcclusionDepth(meadow, 2.0f),
                2.0f * cover * Terrain::kTerrainGrassCanopyOcclusionScale, 1e-6f);

    Terrain::TerrainGPUParams dense = meadow;
    dense.GrassDensity = 256.0f;
    EXPECT_FLOAT_EQ(Terrain::TerrainGrassCanopyOcclusionDepth(dense, 1.0f), Terrain::kTerrainGrassCanopyOcclusionMax);

    Terrain::TerrainGPUParams disabled = meadow;
    disabled.GrassEnabled = 0u;
    EXPECT_EQ(Terrain::TerrainGrassCanopyOcclusionDepth(disabled, 1.0f), 0.0f);

    Terrain::TerrainGPUParams cards = meadow;
    cards.GrassEnabled |= Terrain::kTerrainGrassBitTextureCard;
    EXPECT_EQ(Terrain::TerrainGrassCanopyOcclusionDepth(cards, 1.0f), 0.0f);
}

// THE GROUND UNDER A FIELD IS THE TERRAIN'S OWN MATERIAL, at every distance and every density: the
// field shades the ground (Canopy Shade) and never recolours it, and the blade's base resolves onto
// that same colour. A darker ground under grass is authored in the terrain's materials.
TEST(GrassContactIdentity, TheGroundUnderAFieldIsTheTerrainsMaterialAtEveryDistanceAndDensity)
{
    std::ifstream groundFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl");
    ASSERT_TRUE(groundFile.good()) << "cannot read cbt_surface.glsl";
    const std::string ground = StripWhitespace(StripComments(
        std::string((std::istreambuf_iterator<char>(groundFile)), std::istreambuf_iterator<char>())));
    const std::string surface = StripWhitespace(ReadShaderSource("terrain_grass_surface.glsl"));

    // The ground's colour is its resolved material, and the canopy shades the light that reaches it.
    EXPECT_NE(ground.find("o.baseColor=baseColor;o.lightVisibility=grassCanopy;"), std::string::npos)
        << "the ground under a field is no longer its own material under the canopy shade";
    // The blade's ground colour is the terrain's resolved albedo at its root, never reassigned.
    EXPECT_NE(surface.find("vec3terrainColor=vGrassBlade.yzw;"), std::string::npos)
        << "the blade no longer takes the ground's colour from its root";
    EXPECT_EQ(surface.find("terrainColor=Grass"), std::string::npos)
        << "the blade's ground colour is replaced or mixed before the ground handover";
}

// The plan step WRITES the indirect block the placement then adds to, each through its own copy
// of the layout, and the CPU reads the same block back. A field added to one copy without the
// others would put LOD 1's first instance in the wrong word, so the three are pinned against each
// other here rather than discovered as duplicated blades.
TEST(GrassIndirectBlockMirror, ThePlanStepWritesTheBlockThePlacementReads)
{
    // One span of a shader with comments and whitespace stripped, from `from` to the first `to`
    // after it. Used for the draw-record struct and for the block separately: the record layout
    // is part of what the plan writes, so a reordered field there is as wrong as one in the
    // counters, but the two copies sit in different surroundings.
    auto spanOf = [](const std::string& source, const char* from, const char* to) {
        const size_t begin = source.find(from);
        const size_t end = begin == std::string::npos ? begin : source.find(to, begin);
        if (begin == std::string::npos || end == std::string::npos)
            return std::string{};
        std::string out;
        std::istringstream lines(source.substr(begin, end - begin));
        for (std::string line; std::getline(lines, line);)
        {
            const size_t comment = line.find("//");
            if (comment != std::string::npos)
                line.erase(comment);
            line.erase(std::remove_if(line.begin(), line.end(),
                                      [](unsigned char c) { return std::isspace(c) != 0; }),
                       line.end());
            out += line;
        }
        return out;
    };
    const std::string placementSource = ReadShaderSource("terrain_grass_place.comp");
    const std::string planSource = ReadShaderSource("terrain_grass_plan.comp");
    const std::string placementRecord = spanOf(placementSource, "struct DrawIndexedIndirectCommand", "};");
    const std::string planRecord = spanOf(planSource, "struct DrawIndexedIndirectCommand", "};");
    ASSERT_FALSE(placementRecord.empty()) << "the placement compute lost its DrawIndexedIndirectCommand";
    ASSERT_FALSE(planRecord.empty()) << "the plan compute lost its DrawIndexedIndirectCommand";
    EXPECT_EQ(placementRecord, planRecord);
    const std::string placement = spanOf(placementSource, "buffer TerrainGrassIndirectArgs", "} Args;");
    const std::string plan = spanOf(planSource, "buffer TerrainGrassIndirectArgs", "} Args;");
    ASSERT_FALSE(placement.empty()) << "the placement compute lost its TerrainGrassIndirectArgs block";
    ASSERT_FALSE(plan.empty()) << "the plan compute lost its TerrainGrassIndirectArgs block";
    EXPECT_EQ(placement, plan);

    // The classify kernel writes no counter and no draw record, so it declares no copy of that
    // block at all — a copy it never reads would be a layout to keep in step for nothing.
    const std::string classifySource = ReadShaderSource("terrain_grass_classify.comp");
    EXPECT_TRUE(spanOf(classifySource, "buffer TerrainGrassIndirectArgs", "} Args;").empty())
        << "the classify compute declares the indirect args block it does not use";

    // All three kernels bind the CELL PLAN at the same binding, and it carries a ring histogram
    // ahead of the cell array. A kernel that declares the array without the header still compiles
    // and still reads plausible numbers — it just reads them from the wrong cell, one header's
    // length away. The counters come from the kernel that declares the header, so they read
    // healthy while the field is empty: only the picture shows that failure.
    const std::string placeCells = spanOf(placementSource, "buffer TerrainGrassCellPlanBuffer", "} CellPlan;");
    const std::string planCells = spanOf(planSource, "buffer TerrainGrassCellPlanBuffer", "} CellPlan;");
    const std::string classifyCells = spanOf(classifySource, "buffer TerrainGrassCellPlanBuffer", "} CellPlan;");
    ASSERT_FALSE(placeCells.empty()) << "the placement compute lost its cell plan block";
    ASSERT_FALSE(planCells.empty()) << "the plan compute lost its cell plan block";
    ASSERT_FALSE(classifyCells.empty()) << "the classify compute lost its cell plan block";
    EXPECT_EQ(placeCells, planCells);
    EXPECT_EQ(placeCells, classifyCells);

    // The counters after the draw records are plain uints in both copies; their count is the
    // C++ mirror's tail, word for word.
    size_t counterWords = 0;
    for (size_t at = placement.find("uint"); at != std::string::npos; at = placement.find("uint", at + 4))
        ++counterWords;
    EXPECT_EQ(counterWords,
              (sizeof(GrassIndirectBlockGPU) - kGrassLodCount * sizeof(GrassIndirectDrawGPU)) / sizeof(uint32));
}

// The per-blade shape word: four eight-bit fields that round-trip within one step each, a fan
// direction that wraps rather than clamps, and the per-blade random and the field coverage beside it.
// Executed on the shipped GLSL.
TEST(GrassClumpModel, TheBladeShapeWordRoundTripsItsFourFields)
{
    namespace G = GrassBladeShapeShader;
    constexpr float32 kStep = 1.0f / 255.0f;
    for (float32 tilt : {0.0f, 0.2f, 0.5f, 0.999f})
    {
        for (float32 twist : {0.0f, 0.3f, 0.5f, 1.0f})
        {
            for (float32 distance : {0.0f, 0.42f, 0.75f, G::kGrassBladeShapeMaxDistanceCells})
            {
                for (float32 turn : {0.0f, 0.25f, 0.6f, 0.99f})
                {
                    const uint32 shape = G::GrassPackBladeShape(tilt, twist, turn, distance);
                    EXPECT_NEAR(G::GrassBladeShapeTiltRand(shape), tilt, 0.5f * kStep + 1e-6f);
                    EXPECT_NEAR(G::GrassBladeShapeTwistSigned(shape), twist * 2.0f - 1.0f, kStep + 1e-6f);
                    EXPECT_NEAR(G::GrassBladeShapeDistanceCells(shape), distance,
                                0.5f * kStep * G::kGrassBladeShapeMaxDistanceCells + 1e-6f);
                    EXPECT_NEAR(G::GrassBladeShapeFanTurn(shape), turn, 1.0f / 256.0f + 1e-6f);
                }
            }
        }
    }
    // A heading a quarter turn below zero is three quarters of a turn, not a clamped zero.
    EXPECT_NEAR(G::GrassBladeShapeFanTurn(G::GrassPackBladeShape(0.0f, 0.0f, -0.25f, 0.0f)), 0.75f, 1e-6f);
    // Out-of-range input clamps inside its own field and never reaches a neighbour.
    const uint32 saturated = G::GrassPackBladeShape(9.0f, -9.0f, 0.0f, 99.0f);
    EXPECT_EQ(saturated & G::kGrassBladeShapeFieldMask, 255u);
    EXPECT_EQ((saturated >> G::kGrassBladeShapeTwistShift) & G::kGrassBladeShapeFieldMask, 0u);
    EXPECT_EQ((saturated >> G::kGrassBladeShapeFanShift) & G::kGrassBladeShapeFieldMask, 0u);
    EXPECT_EQ(saturated >> G::kGrassBladeShapeDistanceShift, 255u);
    // The bend and the lean side are rehashed from the tilt code: both take their whole range.
    std::set<bool> sides;
    float32 bendMin = 1.0f;
    float32 bendMax = 0.0f;
    for (uint32 code = 0; code <= 255u; ++code)
    {
        sides.insert(G::GrassBladeShapeJitterSign(code) > 0.0f);
        bendMin = std::min(bendMin, G::GrassBladeShapeBendRand(code));
        bendMax = std::max(bendMax, G::GrassBladeShapeBendRand(code));
    }
    EXPECT_EQ(sides.size(), 2u);
    EXPECT_LT(bendMin, 0.05f);
    EXPECT_GT(bendMax, 0.95f);
    // The per-blade random to one unorm16 step, the coverage to one unorm8 step, independently.
    for (float32 rand : {0.0f, 0.123456f, 0.5f, 0.999f})
    {
        for (float32 coverage : {0.0f, 0.25f, 0.5f, 1.0f})
        {
            const uint32 packed = G::GrassPackRandAndCoverage(rand, coverage);
            EXPECT_NEAR(G::GrassUnpackRand(packed), rand, 0.5f / 65535.0f + 1e-7f);
            EXPECT_NEAR(G::GrassUnpackCoverage(packed), coverage, 0.5f * kStep + 1e-6f);
        }
    }
    EXPECT_EQ(G::GrassPackRandAndCoverage(1.0f, 1.0f) >> 24u, 0u) << "bits 24-31 stay unused";
}

// The root ground colour the placement compute packs and the vertex stage decodes: each channel
// within half a 10-bit step of its square root, so within 0.1% of full scale and within 1% of the
// value down to 0.01, with the channels independent and the range clamped to [0, 1]. Executed on
// the shipped GLSL.
TEST(GrassClumpModel, TheRootColorWordRoundTripsWithinHalfAStepOfItsSquareRoot)
{
    namespace G = GrassBladeShapeShader;
    constexpr float32 kHalfStep = 0.5f / 1023.0f;
    for (float32 r : {0.0f, 0.0004f, 0.01f, 0.03f, 0.18f, 0.5f, 1.0f})
    {
        for (float32 g : {0.0f, 0.02f, 0.27f, 0.91f})
        {
            const float32 b = 0.5f * (r + g);
            const G::vec3 decoded = G::GrassUnpackRootColor(G::GrassPackRootColor(G::vec3(r, g, b)));
            for (const auto& [value, got] : {std::pair{r, decoded.x}, std::pair{g, decoded.y}, std::pair{b, decoded.z}})
            {
                const float32 encoded = std::sqrt(value);
                EXPECT_NEAR(got, value, kHalfStep * (2.0f * encoded + kHalfStep) + 1e-7f) << value;
                if (value >= 0.01f)
                {
                    EXPECT_LT(std::abs(got - value), 0.01f * value) << value;
                }
            }
        }
    }
    const G::vec3 clamped = G::GrassUnpackRootColor(G::GrassPackRootColor(G::vec3(-0.5f, 1.5f, 0.25f)));
    EXPECT_EQ(clamped.x, 0.0f);
    EXPECT_EQ(clamped.y, 1.0f);
    EXPECT_NEAR(clamped.z, 0.25f, 1e-3f) << "a clamped neighbour does not leak into this channel";
    EXPECT_EQ(G::GrassPackRootColor(G::vec3(1.0f, 1.0f, 1.0f)) >> 30u, 0u) << "bits 30-31 stay unused";
}

// The blade instance is 52 bytes in every shader that declares it, the root ground colour last at
// byte 48: the size and offset TerrainGrassRenderFeature.cpp's GrassBladeInstanceGPU asserts.
TEST(GrassBladeInstanceLayout, TheInstanceIsFiftyTwoBytesWithTheRootColorLastInEveryShaderThatDeclaresIt)
{
    std::vector<std::vector<std::string>> declared;
    for (const char* file : {"terrain_grass_place.comp", "terrain_grass_vertex_modifier.glsl"})
    {
        const std::string src = ReadShaderSource(file);
        const size_t begin = src.find("struct GrassBladeInstance");
        ASSERT_NE(begin, std::string::npos) << file << " lost its GrassBladeInstance";
        const size_t open = src.find('{', begin);
        const size_t close = src.find('}', open);
        const std::string body = src.substr(open + 1, close - open - 1);
        std::vector<std::string> fields;
        const std::regex field(R"((\w+)\s+(\w+)\s*;)");
        for (auto it = std::sregex_iterator(body.begin(), body.end(), field); it != std::sregex_iterator(); ++it)
        {
            const std::string type = (*it)[1].str();
            EXPECT_TRUE(type == "float" || type == "uint") << file << ": " << (*it)[2].str()
                                                            << " is a " << type << ", not a 4-byte scalar";
            fields.push_back(type + " " + (*it)[2].str());
        }
        EXPECT_EQ(fields.size() * 4u, 52u) << file << " declares " << fields.size() << " instance fields";
        ASSERT_FALSE(fields.empty());
        EXPECT_EQ(fields.back(), "uint RootColor") << file << ": the root colour is not the last word";
        declared.push_back(std::move(fields));
    }
    EXPECT_EQ(declared[0], declared[1]) << "the placement and the vertex stage disagree on the instance";
}

#endif // TERRAIN_GRASS_SHADER_SOURCE_DIR


// The vertex stage hands the surface the terrain row and the clump code in ONE float, because
// custom0 is the only channel the surface contract carries and grass already spends the other
// three. That float is a reinterpreted integer, and a reinterpreted small integer is a DENORMAL —
// precisely the class of value a driver is permitted to flush to zero. A flushed payload does not
// look like a failure: it reads back as terrain row 0 and clump 0.
TEST(GrassClumpModel, TheCustomVaryingPayloadIsAlwaysANormalFloat)
{
    for (uint32 terrain : {0u, 1u, 2u, 7u, 255u, 4096u, 32767u})
    {
        for (uint32 code = 0; code <= 255u; ++code)
        {
            const uint32 bits = GrassPackTerrainAndClumpBits(terrain, code);
            EXPECT_EQ(GrassUnpackTerrainIndexBits(bits), terrain) << "code=" << code;
            EXPECT_EQ(GrassUnpackClumpCodeBits(bits), code) << "terrain=" << terrain;
            const float32 f = GrassPackedCustomAsFloat(bits);
            EXPECT_TRUE(std::isnormal(f)) << "terrain=" << terrain << " code=" << code;
            EXPECT_GE(f, 1.0f) << "terrain=" << terrain << " code=" << code;
            EXPECT_LT(f, 2.0f) << "terrain=" << terrain << " code=" << code;
        }
    }
    // The control that makes the assertion above mean anything: the SAME payloads without the
    // exponent bias really are denormal, so the test is measuring the bias and not measuring
    // nothing. (0 is a special case - it is zero, not denormal - so it is not asserted here.)
    EXPECT_FALSE(std::isnormal(GrassPackedCustomAsFloat(1u)));
    EXPECT_FALSE(std::isnormal(GrassPackedCustomAsFloat(255u << kGrassCustomClumpShift)));
    EXPECT_FALSE(std::isnormal(GrassPackedCustomAsFloat(kGrassTerrainIndexMask)));

    // The two fields cannot reach each other, and neither can reach the exponent.
    EXPECT_EQ(GrassUnpackClumpCodeBits(GrassPackTerrainAndClumpBits(0xFFFFFFFFu, 0u)), 0u);
    EXPECT_EQ(GrassUnpackTerrainIndexBits(GrassPackTerrainAndClumpBits(0u, 0xFFFFFFFFu)), 0u);
    EXPECT_TRUE(std::isnormal(GrassPackedCustomAsFloat(
        GrassPackTerrainAndClumpBits(0xFFFFFFFFu, 0xFFFFFFFFu))));
}

// custom0.x carries two [0,1] scalars whose quantization has to stay under an 8-bit output level,
// and the same denormal hazard applies to it as to the lane above.
TEST(GrassClumpModel, TheFarLodAndGustLaneRoundTripsWithinAnOutputLevel)
{
    // 1/255 is the coarsest an 8-bit output can resolve; both fields must land well inside it.
    constexpr float32 kOutputLevel = 1.0f / 255.0f;
    for (int i = 0; i <= 200; ++i)
    {
        const float32 v = static_cast<float32>(i) / 200.0f;
        for (int j = 0; j <= 200; ++j)
        {
            const float32 w = static_cast<float32>(j) / 200.0f;
            const uint32 bits = GrassPackFarLodAndGustBits(v, w);
            ASSERT_NEAR(GrassUnpackFarLodBits(bits), v, kOutputLevel * 0.5f);
            ASSERT_NEAR(GrassUnpackGustBits(bits), w, kOutputLevel * 0.5f);
            ASSERT_TRUE(std::isnormal(GrassPackedCustomAsFloat(bits)));
        }
    }
    // Endpoints are exact, so a still field and a fully gusting one are not merely close.
    EXPECT_EQ(GrassUnpackFarLodBits(GrassPackFarLodAndGustBits(0.0f, 0.0f)), 0.0f);
    EXPECT_EQ(GrassUnpackFarLodBits(GrassPackFarLodAndGustBits(1.0f, 0.0f)), 1.0f);
    EXPECT_EQ(GrassUnpackGustBits(GrassPackFarLodAndGustBits(0.0f, 1.0f)), 1.0f);
    // Neither field reaches the other or the exponent.
    EXPECT_EQ(GrassUnpackGustBits(GrassPackFarLodAndGustBits(1.0f, 0.0f)), 0.0f);
    EXPECT_EQ(GrassUnpackFarLodBits(GrassPackFarLodAndGustBits(0.0f, 1.0f)), 0.0f);
}

// The vertex stage packs the gust it reads from the blade wind record into custom0.x. The record keeps
// the gust at the custom0 level, so custom0 gets the same bits as from the gust the kernel resolved.
// The resting lean direction is used only where the lean plane has no direction; it stays within one step.
TEST(GrassClumpModel, TheBladeWindRecordGivesTheVertexStageTheGustBitsAndTheRestDirectionWithinAStep)
{
    using GrassBladeWindShader::GrassBladeWind;
    for (int i = 0; i <= 200000; ++i)
    {
        const float32 gust = static_cast<float32>(i) / 200000.0f;
        GrassBladeWind wind{};
        wind.GustAndRestDir = GrassBladeWindShader::GrassPackBladeWindGustAndRestDir(gust, {1.0f, 0.0f});
        for (const float32 farLod : {0.0f, 0.37f, 1.0f})
            ASSERT_EQ(GrassPackFarLodAndGustBits(farLod, GrassBladeWindShader::GrassBladeWindGust(wind)),
                      GrassPackFarLodAndGustBits(farLod, gust))
                << "gust " << gust;
    }
    constexpr float32 kTwoPi = 6.28318530718f;
    constexpr float32 kAngleStep = kTwoPi / 65536.0f;
    for (int i = 0; i < 3600; ++i)
    {
        const float32 angle = kTwoPi * static_cast<float32>(i) / 3600.0f - 0.5f * kTwoPi;
        GrassBladeWind wind{};
        wind.GustAndRestDir =
            GrassBladeWindShader::GrassPackBladeWindGustAndRestDir(0.5f, {std::cos(angle), std::sin(angle)});
        const auto dir = GrassBladeWindShader::GrassBladeWindRestDir(wind);
        const float32 error = std::fabs(std::remainder(std::atan2(dir.y, dir.x) - angle, kTwoPi));
        ASSERT_LE(error, 0.5f * kAngleStep + 1e-6f) << "angle " << angle;
    }
}

// custom0.z carries the ground's own normal at the blade's foot, which is what the blade's grounded
// end shades on. FLAT terrain must decode to EXACTLY (0, 1, 0): a settle target a fraction off
// vertical is the defect this lane exists to remove, and it costs the most under a low sun.
TEST(GrassClumpModel, TheTerrainNormalLaneIsExactlyVerticalOnFlatGround)
{
    const uint32 flat = GrassPackTerrainNormalBits(0.0f, 0.0f);
    EXPECT_EQ(GrassUnpackTerrainNormalXBits(flat), 0.0f);
    EXPECT_EQ(GrassUnpackTerrainNormalZBits(flat), 0.0f);
    EXPECT_TRUE(std::isnormal(GrassPackedCustomAsFloat(flat)));

    // Endpoints are exact too, so a wall-steep normal is not quantized inward.
    EXPECT_EQ(GrassUnpackTerrainNormalXBits(GrassPackTerrainNormalBits(1.0f, -1.0f)), 1.0f);
    EXPECT_EQ(GrassUnpackTerrainNormalZBits(GrassPackTerrainNormalBits(1.0f, -1.0f)), -1.0f);

    // Angular error of the round trip. Y is REBUILT from X and Z, so the error grows as the
    // surface approaches vertical and Y approaches zero: two bars, one over the slopes grass
    // actually stands on and a looser one that pins the steep tail rather than leaving it unstated.
    // Both are measured maxima (0.054 and 0.259 degrees) with margin, not guesses.
    constexpr float32 kPi = 3.14159265358979323846f;
    constexpr float32 kMaxAngleErrorDegrees = 0.08f;      // slopes to 45 degrees
    constexpr float32 kMaxSteepAngleErrorDegrees = 0.35f; // out to 82 degrees
    constexpr float32 kGentleSlopeXZ = 0.7071f;
    constexpr float32 kSteepestSampledXZ = 0.99f;
    for (int ix = -99; ix <= 99; ++ix)
    {
        for (int iz = -99; iz <= 99; ++iz)
        {
            const float32 nx = static_cast<float32>(ix) / 100.0f;
            const float32 nz = static_cast<float32>(iz) / 100.0f;
            const float32 lenXZ = std::sqrt(nx * nx + nz * nz);
            if (lenXZ > kSteepestSampledXZ)
                continue;
            const float32 ny = std::sqrt(std::max(1.0f - nx * nx - nz * nz, 0.0f));
            const uint32 bits = GrassPackTerrainNormalBits(nx, nz);
            const float32 dx = GrassUnpackTerrainNormalXBits(bits);
            const float32 dz = GrassUnpackTerrainNormalZBits(bits);
            const float32 dy = std::sqrt(std::max(1.0f - dx * dx - dz * dz, 0.0f));
            const float32 len = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float32 cosine = std::clamp((nx * dx + ny * dy + nz * dz) / len, -1.0f, 1.0f);
            const float32 degrees = std::acos(cosine) * (180.0f / kPi);
            const float32 bar = lenXZ <= kGentleSlopeXZ ? kMaxAngleErrorDegrees
                                                        : kMaxSteepAngleErrorDegrees;
            ASSERT_LT(degrees, bar) << "nx=" << nx << " nz=" << nz;
            ASSERT_TRUE(std::isnormal(GrassPackedCustomAsFloat(bits)));
        }
    }

    // Neither component reaches the other or the exponent.
    EXPECT_EQ(GrassUnpackTerrainNormalZBits(GrassPackTerrainNormalBits(1.0f, 0.0f)), 0.0f);
    EXPECT_EQ(GrassUnpackTerrainNormalXBits(GrassPackTerrainNormalBits(0.0f, 1.0f)), 0.0f);
    EXPECT_TRUE(std::isnormal(GrassPackedCustomAsFloat(GrassPackTerrainNormalBits(1.0f, 1.0f))));
}

// The wind dispatch covers exactly the slots of the two draw ranges, each once: LOD 0 fills the pool up from
// slot 0 and LOD 1 down from the top (terrain_grass_plan.comp). An empty view dispatches no workgroup.
TEST(GrassWindDispatch, TheWindRunsOncePerSlotOfTheTwoDrawRangesAndOnNoOtherSlot)
{
    using namespace GrassWindDispatchShader;
    constexpr uint32 kCapacity = 300u;
    struct Ranges
    {
        uint32 Count0;
        uint32 Count1;
    };
    for (const Ranges ranges : {Ranges{0u, 0u}, Ranges{37u, 0u}, Ranges{0u, 64u}, Ranges{100u, 129u},
                                Ranges{kCapacity - 1u, 1u}})
    {
        const uint32 first1 = kCapacity - ranges.Count1;
        const uint32 covered = ranges.Count0 + ranges.Count1;
        const uint32 groups = GrassWindGroupCount(covered);
        const uint32 invocations = groups * kGrassWindWorkgroupSize;
        EXPECT_GE(invocations, covered);
        EXPECT_LT(invocations, covered + kGrassWindWorkgroupSize) << "the dispatch has a workgroup with no covered slot";

        std::vector<uint32> visits(kCapacity, 0u);
        for (uint32 index = 0; index < invocations; ++index)
        {
            const uint32 slot = GrassWindCoveredSlot(index, 0u, ranges.Count0, first1, ranges.Count1);
            if (index >= covered)
            {
                EXPECT_EQ(slot, kGrassWindNoSlot) << "invocation " << index << " past the ranges has a slot";
                continue;
            }
            ASSERT_LT(slot, kCapacity) << "invocation " << index;
            ++visits[slot];
        }
        for (uint32 slot = 0; slot < kCapacity; ++slot)
        {
            const bool inRange = slot < ranges.Count0 || slot >= first1;
            EXPECT_EQ(visits[slot], inRange ? 1u : 0u)
                << "slot " << slot << " of ranges " << ranges.Count0 << " + " << ranges.Count1;
        }
    }
}

} // namespace GameEngine::TerrainGrass
