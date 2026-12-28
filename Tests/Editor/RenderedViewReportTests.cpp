// The JSON pieces of get_camera (projection, camera, exposure) and of get_render_stats (environment source, buffer
// residency, indirect slots).
//
// The trap this locks: every projection in this engine is built from the
// VERTICAL field of view (MakePerspectiveLH_ZO_ReverseZ takes fovYRadians), and
// a measurement harness that reads one unqualified "fov" as horizontal converts
// pixels to metres aspect-ratio wide of the truth — silently, with plausible
// numbers. So the report names both angles, and these tests assert they are
// DIFFERENT and each matches its own axis. A regression that reported one angle
// twice, or swapped them, would still produce a well-formed response.
//
// The second trap: aspect is read out of the matrix, with the viewport pixels
// carried alongside as its provenance rather than used as its source. On the
// perspective path the two agree today — ResolveEditorSceneViewCameraAspect
// (SceneViewController.cpp:663) returns nullopt unless the view is orthographic
// — so the perspective case pins the SOURCE, guarding a future "just divide the
// pixels" simplification. The orthographic case pins the divergence itself:
// ortho is the one path where an aspect preset can override the viewport ratio,
// and it is also the path that reports no angles.

#include <gtest/gtest.h>

#include "DebugServer/RenderedViewReport.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/WorldPosition.h"

#include "Mathematics/MatrixOps.h"
#include "Engine/Rendering/Exposure.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Rendering/Core/IndirectSlotStats.h"
#include <limits>

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace GameEngine::Rendering
{
// Each IndirectSlotStats::Add call takes the lock once and adds one row to the frame it records,
// so the rows of that frame count the times the passes took the lock.
struct IndirectSlotStatsTestAccess
{
    static size_t RecordedRows(const IndirectSlotStats& stats)
    {
        std::lock_guard lock(stats.m_Mutex);
        return stats.m_Recording.passes.size();
    }
    static constexpr uint32_t kFramesPerAsk = IndirectSlotStats::kFramesPerAsk;
};
} // namespace GameEngine::Rendering

namespace
{
using GameEngine::Editor::DescribeCameraProjection;
using GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ;
using GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ;
using GameEngine::Mathematics::Matrix4x4;
using json = nlohmann::json;

constexpr float kDegToRad = 0.01745329251994329577f;
constexpr float kNear = 0.1f;
constexpr float kFar = 1000.0f;

json Perspective(float fovVerticalDeg, float aspect, unsigned w = 1920, unsigned h = 1080)
{
    const auto proj = MakePerspectiveLH_ZO_ReverseZ(fovVerticalDeg * kDegToRad, aspect, kNear, kFar);
    return DescribeCameraProjection(proj, w, h);
}

// tan(fovH/2) = tan(fovV/2) * aspect — the engine's own derivation
// (SceneViewController's screen-ray build).
float ExpectedHorizontalDeg(float fovVerticalDeg, float aspect)
{
    const float tanHalfY = std::tan(fovVerticalDeg * kDegToRad * 0.5f);
    return 2.0f * std::atan(tanHalfY * aspect) / kDegToRad;
}

TEST(RenderedViewReport, PerspectiveReportsTheVerticalAngleItWasBuiltFrom)
{
    const json out = Perspective(60.0f, 16.0f / 9.0f);

    EXPECT_EQ(out["type"], "perspective");
    EXPECT_NEAR(out["fovVerticalDeg"].get<float>(), 60.0f, 1e-3f);
    EXPECT_NEAR(out["aspect"].get<float>(), 16.0f / 9.0f, 1e-4f);
}

TEST(RenderedViewReport, HorizontalIsDerivedAtTheMatrixAspectAndDiffersFromVertical)
{
    const json out = Perspective(60.0f, 16.0f / 9.0f);

    const float vertical = out["fovVerticalDeg"].get<float>();
    const float horizontal = out["fovHorizontalDeg"].get<float>();

    EXPECT_NEAR(horizontal, ExpectedHorizontalDeg(60.0f, 16.0f / 9.0f), 1e-3f);
    // ~91.5 vs 60: the gap is the whole reason both are reported. A report that
    // echoed one angle into both fields would pass every equality check above.
    EXPECT_GT(horizontal, vertical + 25.0f);
}

TEST(RenderedViewReport, SameVerticalAtADifferentAspectGivesADifferentHorizontal)
{
    const float wide = Perspective(60.0f, 16.0f / 9.0f)["fovHorizontalDeg"].get<float>();
    const float classic = Perspective(60.0f, 4.0f / 3.0f)["fovHorizontalDeg"].get<float>();
    const float square = Perspective(60.0f, 1.0f)["fovHorizontalDeg"].get<float>();

    EXPECT_GT(wide, classic);
    EXPECT_GT(classic, square);
    // Square is the one aspect where the two angles coincide — the case that
    // makes a swapped-axis bug invisible, hence the non-square cases above.
    EXPECT_NEAR(square, 60.0f, 1e-3f);
}

TEST(RenderedViewReport, AspectIsReadFromTheMatrixAndPixelsAreOnlyItsProvenance)
{
    // A 4:3 matrix handed a 1920x1080 viewport. The Scene View cannot produce
    // this pairing on the perspective path today (the aspect override is
    // ortho-only), so what this pins is the SOURCE: the report divides the
    // matrix, never the pixels, and the pixels ride along unmodified.
    const json out = Perspective(50.0f, 4.0f / 3.0f, 1920, 1080);

    EXPECT_NEAR(out["aspect"].get<float>(), 4.0f / 3.0f, 1e-4f);
    EXPECT_EQ(out["viewportWidthPx"].get<unsigned>(), 1920u);
    EXPECT_EQ(out["viewportHeightPx"].get<unsigned>(), 1080u);
    EXPECT_NEAR(out["fovHorizontalDeg"].get<float>(), ExpectedHorizontalDeg(50.0f, 4.0f / 3.0f), 1e-3f);
}

TEST(RenderedViewReport, ClampedFovRangeEndsRoundTrip)
{
    // SceneViewSettings clamps the setting to [20, 120]; both ends must survive
    // the matrix round-trip, since a wide-angle pose is where a misread FOV
    // costs the most.
    EXPECT_NEAR(Perspective(20.0f, 16.0f / 9.0f)["fovVerticalDeg"].get<float>(), 20.0f, 1e-3f);
    EXPECT_NEAR(Perspective(120.0f, 16.0f / 9.0f)["fovVerticalDeg"].get<float>(), 120.0f, 1e-3f);
}

TEST(RenderedViewReport, OrthographicReportsHeightAndNoAngles)
{
    // 2D mode: halfH = distance * 0.5, halfW = halfH * aspect.
    constexpr float kDistance = 12.0f;
    constexpr float kAspect = 16.0f / 9.0f;
    const float halfH = kDistance * 0.5f;
    const float halfW = halfH * kAspect;
    const auto proj = MakeOrthographicLH_ZO_ReverseZ(-halfW, halfW, -halfH, halfH, kNear, kFar);

    const json out = DescribeCameraProjection(proj, 1920, 1080);

    EXPECT_EQ(out["type"], "orthographic");
    EXPECT_NEAR(out["orthoHeight"].get<float>(), kDistance, 1e-3f);
    EXPECT_NEAR(out["aspect"].get<float>(), kAspect, 1e-4f);
    // Absence, not zero: a 0-degree FOV would read as data and convert every
    // pixel measurement to nonsense.
    EXPECT_FALSE(out.contains("fovVerticalDeg"));
    EXPECT_FALSE(out.contains("fovHorizontalDeg"));
}

TEST(RenderedViewReport, OrthographicAspectPresetDivergesFromTheViewportRatio)
{
    // The reachable divergence: an ortho view under a 4:3 aspect preset on a
    // 16:9 viewport. ResolveEditorSceneViewCameraAspect fires only for
    // orthographic views, so this is the one shape where reporting the pixel
    // ratio as `aspect` would be a wrong answer rather than a coincidence.
    constexpr float kDistance = 10.0f;
    constexpr float kPresetAspect = 4.0f / 3.0f;
    const float halfH = kDistance * 0.5f;
    const float halfW = halfH * kPresetAspect;
    const auto proj = MakeOrthographicLH_ZO_ReverseZ(-halfW, halfW, -halfH, halfH, kNear, kFar);

    const json out = DescribeCameraProjection(proj, 1920, 1080);

    EXPECT_NEAR(out["aspect"].get<float>(), kPresetAspect, 1e-4f);
    const float pixelRatio = 1920.0f / 1080.0f;
    EXPECT_GT(std::abs(out["aspect"].get<float>() - pixelRatio), 0.4f);
    EXPECT_EQ(out["viewportWidthPx"].get<unsigned>(), 1920u);
    EXPECT_EQ(out["viewportHeightPx"].get<unsigned>(), 1080u);
}

TEST(RenderedViewReport, DegenerateMatrixReportsNothingRatherThanAGuess)
{
    const Matrix4x4 zeroed{glm::mat4(0.0f)};
    EXPECT_TRUE(DescribeCameraProjection(zeroed, 1920, 1080).is_null());
}

TEST(RenderedViewReport, NegativeDiagonalScalesReportNothingRatherThanANegativeAngle)
{
    // A mirrored or otherwise inverted projection is not one this code can
    // describe. atan(1/-x) is a perfectly well-formed negative angle, which is
    // the worst possible answer: it reads as data.
    auto proj = MakePerspectiveLH_ZO_ReverseZ(60.0f * kDegToRad, 16.0f / 9.0f, kNear, kFar);
    Matrix4x4 flippedY = proj;
    flippedY[1][1] = -flippedY[1][1];
    EXPECT_TRUE(DescribeCameraProjection(flippedY, 1920, 1080).is_null());

    Matrix4x4 flippedX = proj;
    flippedX[0][0] = -flippedX[0][0];
    EXPECT_TRUE(DescribeCameraProjection(flippedX, 1920, 1080).is_null());
}

TEST(RenderedViewReport, GameCameraReportsDeclaredTranslationRollProjectionAndExposureMode)
{
    using namespace GameEngine;
    Rendering::CameraData camera{};
    // A 90-degree roll and translation; inversion must preserve both.
    const auto world = Mathematics::Matrix4x4::FromBasis(
        Mathematics::Matrix3x3::FromRows({0.0f, -1.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}), {12.0f, 3.0f, -4.0f});
    const auto view = Mathematics::Inverse(world);
    const auto projection = MakePerspectiveLH_ZO_ReverseZ(48.0f * kDegToRad, 16.0f / 9.0f, kNear, kFar);
    camera.view = view;
    camera.proj = projection;
    camera.viewProj = projection * view;
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition{12.0, 3.0, -4.0});
    auto out = Editor::DescribeGameViewCamera(camera, Components::ExposureMode::Auto,
                                              Components::ExposureMeter::Lights, 160, 90);
    EXPECT_EQ(out["position"], (json{12.0f, 3.0f, -4.0f}));
    ASSERT_EQ(out["worldTransform"].size(), 16u);
    for (int index = 0; index < 16; ++index)
        EXPECT_NEAR(out["worldTransform"][index].get<float>(), world.Data()[index], 1e-5f);
    EXPECT_NEAR(out["projection"]["fovVerticalDeg"].get<float>(), 48.0f, 1e-3f);
    EXPECT_EQ(out["projection"]["viewportWidthPx"], 160);
    EXPECT_EQ(out["projection"]["viewportHeightPx"], 90);
    EXPECT_EQ(out["exposure"]["mode"], "auto");
    EXPECT_EQ(out["exposure"]["meter"], "lights");
    EXPECT_EQ(Editor::DescribeGameViewCamera(camera, Components::ExposureMode::Auto,
                                             Components::ExposureMeter::Picture, 160, 90)["exposure"]["meter"],
              "picture");
    EXPECT_TRUE(out["exposure"]["metered"].is_null()) << "settings are not a meter sample";
    for (const auto& [mode, name] : {std::pair{Components::ExposureMode::Fixed, "fixed"},
                                  std::pair{Components::ExposureMode::Manual, "manual"},
                                  std::pair{Components::ExposureMode::Physical, "physical"}})
    {
        out = Editor::DescribeGameViewCamera(camera, mode, Components::ExposureMeter::Lights, 160, 90);
        EXPECT_EQ(out["exposure"]["mode"], name);
        EXPECT_TRUE(out["exposure"]["meter"].is_null()) << "a meter only reads under Auto";
        EXPECT_TRUE(out["exposure"]["metered"].is_null());
    }
}

// At 300 km the fp32 step is 31.25 mm. The game camera's position and the translation of its world
// transform are the exact eye; the rotation is the camera's own.
TEST(RenderedViewReport, GameCameraReportsItsExactEyeFarFromTheOrigin)
{
    using namespace GameEngine;
    const Mathematics::WorldPosition eye{300012.37, 6.21, 299980.83};
    const Mathematics::Vector3 eyeAt(static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z));
    Rendering::CameraData camera{};
    camera.view = Mathematics::Matrix4x4::LookAt(eyeAt, eyeAt + Mathematics::Vector3(0.5f, -0.17f, 0.85f),
                                                 Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = MakePerspectiveLH_ZO_ReverseZ(48.0f * kDegToRad, 16.0f / 9.0f, kNear, kFar);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, eye);

    const json out = Editor::DescribeGameViewCamera(camera, Components::ExposureMode::Auto,
                                                    Components::ExposureMeter::Lights, 160, 90);
    ASSERT_EQ(out["position"].size(), 3u);
    EXPECT_NEAR(out["position"][0].get<double>(), eye.X, 1.0e-6);
    EXPECT_NEAR(out["position"][1].get<double>(), eye.Y, 1.0e-6);
    EXPECT_NEAR(out["position"][2].get<double>(), eye.Z, 1.0e-6);
    ASSERT_EQ(out["worldTransform"].size(), 16u);
    EXPECT_NEAR(out["worldTransform"][12].get<double>(), eye.X, 1.0e-6);
    EXPECT_NEAR(out["worldTransform"][13].get<double>(), eye.Y, 1.0e-6);
    EXPECT_NEAR(out["worldTransform"][14].get<double>(), eye.Z, 1.0e-6);
    const Mathematics::Matrix4x4 rotation = Mathematics::Inverse(camera.viewRel);
    for (int column = 0; column < 3; ++column)
        for (int row = 0; row < 3; ++row)
            EXPECT_NEAR(out["worldTransform"][column * 4 + row].get<double>(), rotation[column][row], 1.0e-6)
                << "column " << column << ", row " << row;
}

TEST(RenderedViewReport, MeteredExposureReportsItsOwnCompletedFrameAndRejectsInvalidSamples)
{
    using namespace GameEngine;
    const auto sample = Editor::DescribeMeteredExposure(0.25f, 37);
    EXPECT_FLOAT_EQ(sample["linearScale"].get<float>(), 0.25f);
    EXPECT_NEAR(sample["ev100"].get<float>(), Rendering::kNeutralExposureEV + 2.0f, 1e-5f);
    EXPECT_EQ(sample["frameIndex"], 37);
    for (float invalid : {0.0f, -1.0f, std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN()})
        EXPECT_TRUE(Editor::DescribeMeteredExposure(invalid, 38).is_null());
}

// A probe source names its entity and its world; the sky and none carry no probe keys.
TEST(RenderedViewReport, EnvironmentSourceNamesTheSourceAndAProbeByEntityAndWorld)
{
    using namespace GameEngine;
    using Engine::Renderer::EnvironmentSourceKind;
    const ECS::EntityHandle probe(7u, 2u);
    EXPECT_EQ(Editor::DescribeEnvironmentSource({EnvironmentSourceKind::ReflectionProbe, probe, 3u}),
              json({{"source", "probe"}, {"probeEntity", probe.ToString()}, {"probeWorld", 3u}}));
    EXPECT_EQ(Editor::DescribeEnvironmentSource({EnvironmentSourceKind::Sky}), json({{"source", "sky"}}));
    EXPECT_EQ(Editor::DescribeEnvironmentSource({}), json({{"source", "none"}}));
}

// A heap carries its index and budget; a group names its landing and how the CPU writes it.
TEST(RenderedViewReport, BufferResidencyNamesEachHeapAndEachGroupWithItsLanding)
{
    using namespace GameEngine;
    Rendering::IDevice::MemoryResidencyReport report;
    report.heaps.push_back({.sizeBytes = 8192u, .deviceLocal = true, .usageBytes = 1024u, .budgetBytes = 6144u});
    Rendering::IDevice::BufferResidencyGroup group;
    group.name = "MeshPool";
    group.count = 3u;
    group.totalBytes = 768u;
    group.residency.reported = true;
    group.residency.deviceLocal = true;
    group.residency.heapIndex = 0u;
    group.residency.memoryTypeIndex = 2u;
    group.residency.writesStaged = true;
    report.buffers.push_back(group);
    report.bufferSpillCount = 2u;

    EXPECT_EQ(Editor::DescribeBufferResidency(report),
              json({{"bufferSpillCount", 2u},
                    {"heaps", json::array({json({{"index", 0u},
                                                 {"sizeBytes", 8192u},
                                                 {"deviceLocal", true},
                                                 {"usageBytes", 1024u},
                                                 {"budgetBytes", 6144u}})})},
                    {"buffers", json::array({json({{"name", "MeshPool"},
                                                   {"count", 3u},
                                                   {"bytes", 768u},
                                                   {"memoryType", 2u},
                                                   {"properties", "DEVICE_LOCAL"},
                                                   {"heapIndex", 0u},
                                                   {"writes", "staged"}})})}}));
}

constexpr uint32_t kSlotPassViewId       = 3u;
constexpr uint8_t  kSlotPassCascadeIndex = 2u;
constexpr uint8_t  kSlotPassPhase        = 1u;
constexpr uint32_t kSlotPassMaxDrawCount = 4u;

// The times one pass with one indirect-count draw takes the lock in IndirectSlotStats::Add.
size_t LockTakesOfOnePass(GameEngine::Rendering::IndirectSlotStats& stats)
{
    using GameEngine::Rendering::IndirectSlotStats;
    using GameEngine::Rendering::IndirectSlotStatsTestAccess;
    const size_t rowsBefore = IndirectSlotStatsTestAccess::RecordedRows(stats);
    {
        IndirectSlotStats::Tally pass(&stats, "color", kSlotPassViewId, kSlotPassCascadeIndex, kSlotPassPhase);
        pass.Add(kSlotPassMaxDrawCount);
    }
    return IndirectSlotStatsTestAccess::RecordedRows(stats) - rowsBefore;
}

// A stats read without indirectSlots asks for nothing: the next frame takes the lock zero times. A read
// with indirectSlots: true asks: its first reply has no rows, and a counted pass takes the lock once.
// kFramesPerAsk frame ends after the last ask, the tally stops: zero again, and the reading is empty.
TEST(RenderedViewReport, IndirectSlotsCountOnlyWhileARequestAsksForThem)
{
    using namespace GameEngine;
    using Rendering::IndirectSlotStats;
    using Rendering::IndirectSlotStatsTestAccess;
    const json askFor = {{"indirectSlots", true}};
    IndirectSlotStats stats;

    EXPECT_TRUE(Editor::AskForIndirectSlots(stats, json::object()).is_null());
    EXPECT_TRUE(Editor::AskForIndirectSlots(stats, {{"indirectSlots", false}}).is_null());
    stats.EndFrame();
    EXPECT_EQ(LockTakesOfOnePass(stats), 0u) << "a stats read that did not ask started the tally";

    EXPECT_EQ(Editor::AskForIndirectSlots(stats, askFor),
              json({{"passes", json::array()}, {"draws", 0u}, {"reservedSlots", 0u}}));
    stats.EndFrame();
    EXPECT_EQ(LockTakesOfOnePass(stats), 1u) << "the frame after the ask counts its pass";
    stats.EndFrame();
    EXPECT_EQ(Editor::AskForIndirectSlots(stats, askFor),
              json({{"passes", json::array({json({{"pass", "color"},
                                                  {"viewId", kSlotPassViewId},
                                                  {"cascadeIndex", kSlotPassCascadeIndex},
                                                  {"phase", kSlotPassPhase},
                                                  {"draws", 1u},
                                                  {"reservedSlots", kSlotPassMaxDrawCount}})})},
                    {"draws", 1u},
                    {"reservedSlots", kSlotPassMaxDrawCount}}));

    for (uint32_t frameEnd = 1; frameEnd < IndirectSlotStatsTestAccess::kFramesPerAsk; ++frameEnd)
        stats.EndFrame();
    EXPECT_EQ(LockTakesOfOnePass(stats), 1u) << "the tally stopped before the last frame of the ask";
    stats.EndFrame();
    EXPECT_EQ(LockTakesOfOnePass(stats), 0u) << "the tally runs on with no request that asks for it";
    EXPECT_TRUE(stats.Read().passes.empty()) << "a stopped tally still shows a counted frame";
}
} // namespace

TEST(RenderedViewReport, EachFieldOfThePipelineReadinessHoldsItsCount)
{
    using GameEngine::Rendering::FramePipelineWork;
    const FramePipelineWork::Counts counts{
        .Compiles = 3,
        .LastCompile = "Smoke",
        .Builds = 2,
        .LongestBuildMs = 41.5,
        .RecentBuilds = {{"Ocean", "Water", 41.5, FramePipelineWork::BuildKind::Waited},
                         {"Fog", "Sky", 2.0, FramePipelineWork::BuildKind::RanItself}}};
    const nlohmann::json expected = {{"frameThreadCompiles", 3},
                                     {"lastFrameThreadCompile", "Smoke"},
                                     {"frameBuilds", 2},
                                     {"longestFrameBuildMs", 41.5},
                                     {"recentFrameBuilds",
                                      {{{"pass", "Ocean"}, {"pipeline", "Water"}, {"ms", 41.5}, {"waited", true}},
                                       {{"pass", "Fog"}, {"pipeline", "Sky"}, {"ms", 2.0}, {"waited", false}}}}};
    EXPECT_EQ(GameEngine::Editor::BuildPipelineReadinessReport(counts), expected);
}
