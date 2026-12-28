// Analytic GI water plane trace and buffer packing tests (GIWaterPlaneList, gi_water_trace.glsl):
// Exercises GIWaterTraceExtracted.h on unbounded planes, confined boxes, concave 8-vertex polygons,
// coplanar priority tie-breaking, nearest-t competition, fallback planes, and capacity capping.

#include <gtest/gtest.h>

#include "CBTTerrain/GIWaterPlaneList.h"
#include "GlslShim.h"
#include "LogCapture.h"
#include "Logger/Logger.h"

#include <cmath>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine::CBTTerrain;
using GameEngine::ColorLinear;

const GIWaterPlaneBufferGPU* gWaterBuf = nullptr;

namespace WaterShader
{
using GameEngine::GlslShim::abs;
using GameEngine::GlslShim::min;
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;
using GameEngine::GlslShim::vec4;

uint GE_GIWaterPlaneCount()
{
    return gWaterBuf->Header.PlaneCount;
}

vec4 GE_GIWaterReadPlaneMeta(uint index)
{
    const auto& v = gWaterBuf->Planes[index].PlaneMeta;
    return {v.x, v.y, v.z, v.w};
}

vec4 GE_GIWaterReadPlaneBounds(uint index)
{
    const auto& v = gWaterBuf->Planes[index].BoundsXZ;
    return {v.x, v.y, v.z, v.w};
}

vec4 GE_GIWaterReadPlaneColorPriority(uint index)
{
    const auto& v = gWaterBuf->Planes[index].BaseColorPriority;
    return {v.x, v.y, v.z, v.w};
}

vec2 GE_GIWaterReadPolyVert(uint vertIndex)
{
    const auto& pair = gWaterBuf->PolygonVertPairs[vertIndex >> 1u];
    return (vertIndex & 1u) == 0u ? vec2(pair.x, pair.y) : vec2(pair.z, pair.w);
}

#include "GIWaterTraceExtracted.h"
} // namespace WaterShader

WaterShader::vec3 UnitDir(float x, float y, float z)
{
    const float len = std::sqrt(x * x + y * y + z * z);
    return {x / len, y / len, z / len};
}
} // namespace

TEST(GIWaterTraceTests, UnboundedOceanPlaneHitsFromAboveAndBelowAndMissesParallel)
{
    GIWaterSceneInput input{};
    input.HasOcean = true;
    input.ConstrainSurface = false;
    input.OceanSeaLevel = 5.0f;
    input.OceanBaseColor = ColorLinear(0.12f, 0.28f, 0.45f, 1.0f);

    GIWaterPlaneBufferGPU buf{};
    BuildGIWaterPlaneBuffer(input, buf);
    ASSERT_EQ(buf.Header.PlaneCount, 1u);
    gWaterBuf = &buf;

    // Ray from above pointing down at 45 degrees: hits y = 5 from y = 15 at t = 10 * sqrt(2).
    const WaterShader::GE_GIWaterHit above =
        WaterShader::GE_GIWaterTrace({0.0f, 15.0f, 0.0f}, UnitDir(1.0f, -1.0f, 0.0f), 0.01f, 100.0f);
    EXPECT_TRUE(above.Hit);
    EXPECT_NEAR(above.HitT, 10.0f * std::sqrt(2.0f), 1e-4f);
    EXPECT_FLOAT_EQ(above.NormalWS.y, 1.0f);
    EXPECT_NEAR(above.BaseColor.x, 0.12f, 1e-5f);
    EXPECT_NEAR(above.BaseColor.y, 0.28f, 1e-5f);
    EXPECT_NEAR(above.BaseColor.z, 0.45f, 1e-5f);

    // Ray from underwater pointing up: hits with -Y face-forward normal.
    const WaterShader::GE_GIWaterHit below =
        WaterShader::GE_GIWaterTrace({100.0f, -5.0f, -50.0f}, {0.0f, 1.0f, 0.0f}, 0.01f, 100.0f);
    EXPECT_TRUE(below.Hit);
    EXPECT_NEAR(below.HitT, 10.0f, 1e-4f);
    EXPECT_FLOAT_EQ(below.NormalWS.y, -1.0f);

    // Parallel ray misses cleanly.
    const WaterShader::GE_GIWaterHit parallel =
        WaterShader::GE_GIWaterTrace({0.0f, 10.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, 0.01f, 100.0f);
    EXPECT_FALSE(parallel.Hit);

    // Terrain hit closer than water (tMax = 5.0 < 10.0) beats water plane.
    const WaterShader::GE_GIWaterHit occludedByTerrain =
        WaterShader::GE_GIWaterTrace({0.0f, 15.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 5.0f);
    EXPECT_FALSE(occludedByTerrain.Hit);
}

TEST(GIWaterTraceTests, ConfinedWaterBodyBoxAndConcaveEightVertexPolygonContainment)
{
    GIWaterSceneInput input{};
    input.HasOcean = true;
    input.ConstrainSurface = true;
    input.OceanSeaLevel = 2.0f;

    // Box centered at (20, 10) with half extents (5, 4) -> X in [15, 25], Z in [6, 14].
    GIWaterBoxInput box{};
    box.CenterXZ = {20.0f, 10.0f};
    box.HalfExtentXZ = {5.0f, 4.0f};
    box.SurfaceY = 2.0f;
    box.BaseColor = ColorLinear(0.2f, 0.5f, 0.7f, 1.0f);
    input.Boxes.push_back(box);

    // Concave U-shaped 8-vertex polygon around X in [-20, 0], Z in [-20, 0] with a notch in X in [-14, -6], Z in [-10, 0].
    GIWaterPolygonInput poly{};
    poly.SurfaceY = 4.0f;
    poly.BaseColor = ColorLinear(0.05f, 0.65f, 0.55f, 1.0f);
    poly.VertexCount = 8u;
    poly.VerticesXZ = {{
        {-20.0f, -20.0f},
        {0.0f, -20.0f},
        {0.0f, 0.0f},
        {-6.0f, 0.0f},
        {-6.0f, -10.0f},
        {-14.0f, -10.0f},
        {-14.0f, 0.0f},
        {-20.0f, 0.0f},
    }};
    input.Polygons.push_back(poly);

    GIWaterPlaneBufferGPU buf{};
    BuildGIWaterPlaneBuffer(input, buf);
    ASSERT_EQ(buf.Header.PlaneCount, 2u);
    ASSERT_EQ(buf.Header.PolygonVertCount, 8u);
    gWaterBuf = &buf;

    // Inside box -> hit at y = 2 (t = 8).
    const WaterShader::GE_GIWaterHit hitBox =
        WaterShader::GE_GIWaterTrace({22.0f, 10.0f, 11.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitBox.Hit);
    EXPECT_NEAR(hitBox.HitT, 8.0f, 1e-4f);
    EXPECT_NEAR(hitBox.BaseColor.y, 0.5f, 1e-5f);

    // Outside box & polygon -> miss (surface is confined!).
    const WaterShader::GE_GIWaterHit missOutside =
        WaterShader::GE_GIWaterTrace({50.0f, 10.0f, 50.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_FALSE(missOutside.Hit);

    // Inside left arm of concave U-polygon (-17, -5) -> hit at y = 4 (t = 6).
    const WaterShader::GE_GIWaterHit hitArm =
        WaterShader::GE_GIWaterTrace({-17.0f, 10.0f, -5.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitArm.Hit);
    EXPECT_NEAR(hitArm.HitT, 6.0f, 1e-4f);
    EXPECT_NEAR(hitArm.BaseColor.y, 0.65f, 1e-5f);

    // Inside concave notch (-10, -5) -> MUST MISS even though inside polygon AABB!
    const WaterShader::GE_GIWaterHit missNotch =
        WaterShader::GE_GIWaterTrace({-10.0f, 10.0f, -5.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_FALSE(missNotch.Hit);

    // Inside bottom bridge of concave U-polygon (-10, -15) -> hit!
    const WaterShader::GE_GIWaterHit hitBridge =
        WaterShader::GE_GIWaterTrace({-10.0f, 10.0f, -15.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitBridge.Hit);
    EXPECT_NEAR(hitBridge.HitT, 6.0f, 1e-4f);

    // Concave U-polygon whose centroid (-10, -9.5) sits in the empty notch still resolves its own MaterialZone!
    GIWaterMaterialZoneInput uZone{};
    uZone.BoundsMinMaxXZ = {-20.0f, -20.0f, 0.0f, 0.0f};
    uZone.VertexCount = poly.VertexCount;
    uZone.VerticesXZ = poly.VerticesXZ;
    uZone.BaseColor = ColorLinear(0.15f, 0.90f, 0.40f, 1.0f);
    uZone.Priority = 3;
    input.MaterialZones.push_back(uZone);
    BuildGIWaterPlaneBuffer(input, buf);
    const WaterShader::GE_GIWaterHit hitConcaveOverride =
        WaterShader::GE_GIWaterTrace({-17.0f, 10.0f, -5.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitConcaveOverride.Hit);
    EXPECT_NEAR(hitConcaveOverride.BaseColor.y, 0.90f, 1e-5f);
}

TEST(GIWaterTraceTests, CoplanarPriorityTieBreakNearestTCompetitionAndFallbackPlane)
{
    // Unbounded ocean at y = 0 + higher-priority lagoon override box at y = 0 + elevated mountain pond at y = 12.
    GIWaterSceneInput input{};
    input.HasOcean = true;
    input.ConstrainSurface = false;
    input.OceanSeaLevel = 0.0f;
    input.OceanBaseColor = ColorLinear(0.05f, 0.10f, 0.25f, 1.0f);

    GIWaterMaterialZoneInput lowZone{};
    lowZone.BoundsMinMaxXZ = {-10.0f, -10.0f, 10.0f, 10.0f};
    lowZone.BaseColor = ColorLinear(0.20f, 0.40f, 0.30f, 1.0f);
    lowZone.Priority = 1;
    input.MaterialZones.push_back(lowZone);

    GIWaterMaterialZoneInput highZone{};
    highZone.BoundsMinMaxXZ = {-4.0f, -4.0f, 4.0f, 4.0f};
    highZone.BaseColor = ColorLinear(0.10f, 0.80f, 0.70f, 1.0f);
    highZone.Priority = 5;
    input.MaterialZones.push_back(highZone);

    // Equal-priority later zone overrides earlier zone at the same Y (matches SortOceanWaterMaterials).
    GIWaterMaterialZoneInput equalPrioLaterZone{};
    equalPrioLaterZone.BoundsMinMaxXZ = {-2.0f, -2.0f, 2.0f, 2.0f};
    equalPrioLaterZone.BaseColor = ColorLinear(0.30f, 0.95f, 0.85f, 1.0f);
    equalPrioLaterZone.Priority = 5;
    input.MaterialZones.push_back(equalPrioLaterZone);

    GIWaterPlaneBufferGPU buf{};
    BuildGIWaterPlaneBuffer(input, buf);
    ASSERT_EQ(buf.Header.PlaneCount, 4u);
    gWaterBuf = &buf;

    // Inside equal-priority later zone: later record wins coplanar tie.
    const WaterShader::GE_GIWaterHit hitEqualLater =
        WaterShader::GE_GIWaterTrace({0.0f, 10.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitEqualLater.Hit);
    EXPECT_NEAR(hitEqualLater.BaseColor.y, 0.95f, 1e-5f);

    // Inside highZone outside equalPrioLaterZone: priority 5 wins over priority 1 and unbounded ocean.
    const WaterShader::GE_GIWaterHit hitHigh =
        WaterShader::GE_GIWaterTrace({3.0f, 10.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitHigh.Hit);
    EXPECT_NEAR(hitHigh.BaseColor.y, 0.80f, 1e-5f);

    // Inside lowZone only: priority 1 wins over unbounded ocean.
    const WaterShader::GE_GIWaterHit hitLow =
        WaterShader::GE_GIWaterTrace({7.0f, 10.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitLow.Hit);
    EXPECT_NEAR(hitLow.BaseColor.y, 0.40f, 1e-5f);

    // Outside both zones: unbounded ocean wins.
    const WaterShader::GE_GIWaterHit hitOcean =
        WaterShader::GE_GIWaterTrace({50.0f, 10.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitOcean.Hit);
    EXPECT_NEAR(hitOcean.BaseColor.z, 0.25f, 1e-5f);

    // Fallback CBTWaterPlane when HasOcean is false.
    GIWaterSceneInput fallbackInput{};
    fallbackInput.HasOcean = false;
    fallbackInput.HasFallbackPlane = true;
    fallbackInput.FallbackSeaLevel = 7.5f;
    fallbackInput.FallbackBaseColor = ColorLinear(0.15f, 0.25f, 0.35f, 1.0f);
    BuildGIWaterPlaneBuffer(fallbackInput, buf);
    ASSERT_EQ(buf.Header.PlaneCount, 1u);
    const WaterShader::GE_GIWaterHit hitFallback =
        WaterShader::GE_GIWaterTrace({0.0f, 17.5f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.01f, 50.0f);
    EXPECT_TRUE(hitFallback.Hit);
    EXPECT_NEAR(hitFallback.HitT, 10.0f, 1e-4f);

    // Capacity cap at kGIMaxWaterPlanes (64) logs one warning naming the limit and dropped count.
    GIWaterSceneInput crowded{};
    crowded.HasOcean = true;
    crowded.ConstrainSurface = true;
    for (uint32_t i = 0u; i < 80u; ++i)
    {
        GIWaterBoxInput b{};
        b.CenterXZ = {static_cast<float>(i) * 10.0f, 0.0f};
        b.HalfExtentXZ = {2.0f, 2.0f};
        b.SurfaceY = 0.0f;
        crowded.Boxes.push_back(b);
    }
    std::vector<std::string> warnings;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        BuildGIWaterPlaneBuffer(crowded, buf);
        Logger::Log::Flush();
    }
    EXPECT_EQ(buf.Header.PlaneCount, kGIMaxWaterPlanes);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("64"), std::string::npos);
    EXPECT_NE(warnings[0].find("16 dropped"), std::string::npos);
}
