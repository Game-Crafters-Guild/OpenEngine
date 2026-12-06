// The surface draws in the frame of its view's sector: FillViewParams writes the ring eye, the ring snap phase,
// the FFT pattern offset, each Gerstner wave's phase and the pattern frame for that sector, at the camera's exact
// eye. Near the origin these fields hold their origin values; in any sector each pattern reads the world point.

#include <gtest/gtest.h>

#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanSplineRaster.h"
#include "Ocean/OceanUnderwater.h"
#include "Ocean/OceanWaterMaterial.h"
#include "Mathematics/MatrixOps.h"
#include "OceanRingMesh.h"
#include "OceanPatternFrame.h"
#include "OceanUnderwaterParams.h"
#include "OceanWaveSample.h"
#include "Rendering/Camera/CameraTypes.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <span>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Ocean;

namespace
{

constexpr Rendering::ViewId kView = 1;
constexpr double kTwoPi = 2.0 * std::numbers::pi;

// The poses near the origin (design 7.7): P1, P1b, P1-600 and P1-3000, the last two in sectors (0,1,0) and (0,3,0).
const std::vector<Mathematics::WorldPosition> kNearOriginEyes{
    {12.0, 6.0, -20.0}, {12.37, 6.21, -19.83}, {12.0, 600.0, -20.0}, {12.0, 3000.0, -20.0}};
constexpr float kSeaLevels[] = {0.0f, 37.3f};

// The anchor 300 km out, and the sector next to it on X.
constexpr OceanAnchor kFarAnchor{293, -294};
constexpr OceanAnchor kNextSector{294, -294};

uint32_t Bits(float value)
{
    return std::bit_cast<uint32_t>(value);
}

// A camera at `eye` that looks along +Z, 10 degrees down, with its eye set by SetCameraEye.
Rendering::CameraData CameraAt(const Mathematics::WorldPosition& eye)
{
    const Mathematics::Vector3 eye32(static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z));
    Rendering::CameraData camera{};
    camera.view = Mathematics::Matrix4x4::LookAt(eye32, eye32 + Mathematics::Vector3(0.0f, -0.17365f, 0.98481f),
                                                 Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 16.0f / 9.0f, 0.5f, 3000.0f);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

// Three Gerstner waves of free wavelengths; the second points into -X and -Z.
OceanParamsGPU GerstnerParams(float seaLevel)
{
    OceanParamsGPU params{};
    params.Time = 3.7f;
    params.SeaLevel = seaLevel;
    params.FFTCascadeCount = 0u;
    params.GerstnerWaveCount = 3u;
    params.Waves[0] = GerstnerWave{0.6f, 0.8f, 0.4f, 23.7f, 0.25f, 1.0f};
    params.Waves[1] = GerstnerWave{-0.8f, -0.6f, 0.25f, 61.3f, 0.25f, 1.0f};
    params.Waves[2] = GerstnerWave{1.0f, 0.0f, 0.1f, 7.9f, 0.25f, 1.0f};
    return params;
}

OceanParamsGPU FillView(OceanRenderFeature& feature, const Rendering::CameraData& camera, const OceanAnchor& frame)
{
    OceanParamsGPU out{};
    feature.FillViewParams(out, camera, frame, kView, 0u, false, false, false, false, false, false, false, false,
                           false, false, false);
    return out;
}

// The block that FillViewParams wrote before the view frame: the view's parameters and the flags of the call.
OceanParamsGPU BaseBlock(const OceanRenderFeature& feature)
{
    OceanParamsGPU params = feature.GetParamsForView(kView);
    params.RefractionAvailable = 0u;
    params.SeabedDepthAvailable = 0u;
    params.CausticsAvailable = 0u;
    params.FlowAvailable = 0u;
    params.DynamicWavesAvailable = 0u;
    params.ClipAvailable = 0u;
    params.AlbedoAvailable = 0u;
    params.FoamTextureAvailable = 0u;
    params.CausticsTextureAvailable = 0u;
    params.PlanarReflectionAvailable = 0u;
    params.CombineWavesAvailable = feature.IsCombineReadyForFrame(0u) ? 1u : 0u;
    params.WaveMaskAvailable = 0u;
    params.LocalFFTAvailable = feature.GetLocalFFTReadyMaskForFrame(0u);
    return params;
}

// A point of the world relative to a frame's origin, rounded once, as the vertex stage holds it.
Mathematics::Vector3 InFrame(const Mathematics::WorldPosition& point, const OceanAnchor& frame)
{
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(frame);
    return Mathematics::Vector3(static_cast<float>(point.X - origin.X), static_cast<float>(point.Y),
                                static_cast<float>(point.Z - origin.Z));
}

// The shader's UV of FFT tile `worldSize` at `point` with `offset` (OceanFFTPatternUV), in 32 bits.
float PatternUV(float point, float offset, float worldSize)
{
    const float scaled = offset / worldSize;
    return point / worldSize + (scaled - std::floor(scaled));
}

// The distance of a - b from the nearest integer.
double OffInteger(double a, double b)
{
    const double d = a - b;
    return std::abs(d - std::round(d));
}

// One unit in the last place of a float of magnitude |value|.
double Ulp(float value)
{
    const float magnitude = std::abs(value);
    return static_cast<double>(std::nextafter(magnitude, INFINITY) - magnitude);
}

// A sector line that a view crosses: the frames on its two sides and the line's world X or Z.
struct SectorLine
{
    OceanAnchor Before;
    OceanAnchor After;
    bool AlongX = true;
    double Line = 0.0;
};

// The line next to the origin on X and on Z (sectors -1 and 0, 512 m from the origin), and a line far out whose
// sector index is a multiple of 16 (sectors 303 and 304 at x = 304 * 1024 - 512 = 310,784 m).
const SectorLine kSectorLines[] = {
    {{-1, 0}, {0, 0}, true, -512.0}, {{0, -1}, {0, 0}, false, -512.0}, {{303, 0}, {304, 0}, true, 310784.0}};

// The pattern frame's parameters: a normals scale whose sector origin is not a whole number of detail tiles.
OceanParamsGPU PatternParams()
{
    OceanParamsGPU params = GerstnerParams(0.0f);
    params.NormalsScale = 1.37f;
    params.FoamScale = 0.3f;
    return params;
}

// The upload of each view on the two sides of `line`, with the eye 0.3 m from the line, and the world points
// 0.3 m before and after the line.
struct SectorLineViews
{
    OceanAnchor Frame[2];
    OceanParamsGPU Upload[2];
    Mathematics::WorldPosition Point[2];
};

SectorLineViews ViewsAcross(OceanRenderFeature& feature, const SectorLine& line)
{
    SectorLineViews views;
    views.Frame[0] = line.Before;
    views.Frame[1] = line.After;
    for (uint32 side = 0; side < 2; ++side)
    {
        const double offset = side == 0 ? -0.3 : 0.3;
        const double along = line.Line + offset;
        views.Point[side] = line.AlongX ? Mathematics::WorldPosition{along, 0.0, 37.91}
                                        : Mathematics::WorldPosition{37.91, 0.0, along};
        const Rendering::CameraData camera =
            CameraAt(line.AlongX ? Mathematics::WorldPosition{along, 6.21, 37.91}
                                 : Mathematics::WorldPosition{37.91, 6.21, along});
        EXPECT_EQ(OceanCameraSector(camera), views.Frame[side]);
        views.Upload[side] = FillView(feature, camera, views.Frame[side]);
    }
    return views;
}

// Expects the shader's value at a point to equal the world value modulo `period`, within eight units in the last
// place of the shader's value: the rounding of the relative point and of the value.
void ExpectSameWorldPattern(float shaderValue, double worldValue, double period, const char* pattern)
{
    const double off = std::remainder(static_cast<double>(shaderValue) - worldValue, period);
    EXPECT_LE(std::abs(off), 8.0 * Ulp(shaderValue) + 1e-9) << pattern;
}

} // namespace

// Guard (a): near the origin, at P1, P1b, P1-600 and P1-3000 with the sea at 0 and at 37.3 m, the upload is the
// base's block byte for byte, with the ring eye at cameraPos and the snap phase, the pattern offset and every wave
// phase at +0.
TEST(OceanViewFrame, NearTheOriginTheUploadIsTheBaseBlock)
{
    for (const float seaLevel : kSeaLevels)
    {
        for (const Mathematics::WorldPosition& eye : kNearOriginEyes)
        {
            const Mathematics::WorldPosition seaEye{eye.X, eye.Y + seaLevel, eye.Z};
            SCOPED_TRACE(::testing::Message() << "sea " << seaLevel << ", eye y " << seaEye.Y);
            OceanRenderFeature feature;
            feature.SetHasOcean(true);
            feature.SetParams(GerstnerParams(seaLevel));
            const Rendering::CameraData camera = CameraAt(seaEye);
            const OceanAnchor frame = OceanCameraSector(camera);
            ASSERT_EQ(frame, OceanAnchor{});

            const OceanParamsGPU uploaded = FillView(feature, camera, frame);
            EXPECT_EQ(Bits(uploaded.RingEyeX), Bits(camera.cameraPos.x));
            EXPECT_EQ(Bits(uploaded.RingEyeY), Bits(camera.cameraPos.y));
            EXPECT_EQ(Bits(uploaded.RingEyeZ), Bits(camera.cameraPos.z));
            EXPECT_EQ(Bits(uploaded.RingSnapPhaseX), 0u);
            EXPECT_EQ(Bits(uploaded.RingSnapPhaseZ), 0u);
            EXPECT_EQ(Bits(uploaded.PatternOffsetX), 0u);
            EXPECT_EQ(Bits(uploaded.PatternOffsetZ), 0u);
            for (uint32 i = 0; i < kMaxGerstnerWaves; ++i)
                EXPECT_EQ(Bits(uploaded.Waves[i].SectorPhase), 0u) << "wave " << i;

            OceanParamsGPU expected = BaseBlock(feature);
            expected.RingEyeX = camera.cameraPos.x;
            expected.RingEyeY = camera.cameraPos.y;
            expected.RingEyeZ = camera.cameraPos.z;
            EXPECT_EQ(std::memcmp(&uploaded, &expected, sizeof(OceanParamsGPU)), 0);
        }
    }
}

// Guard (b): 300 km out, a view in the anchor's sector and a view one sector away read every FFT tile at the
// coordinate (modulo one tile) that the combine simulation wrote for the same world point at the anchor. The
// bound is the rounding of each relative point and each UV: two units in the last place of the larger UV.
TEST(OceanViewFrame, FarOutEveryViewReadsThePatternOfTheWorldPointTheSimulationWrote)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetAnchor(kFarAnchor);
    feature.SetParams(GerstnerParams(0.0f));
    const Mathematics::WorldPosition anchorOrigin = OceanAnchorOrigin(kFarAnchor);
    const float simulationOffsetX = OceanFFTPatternOffset(anchorOrigin.X);
    const float simulationOffsetZ = OceanFFTPatternOffset(anchorOrigin.Z);
    const Mathematics::WorldPosition points[] = {{anchorOrigin.X + 300.37, 0.0, anchorOrigin.Z - 211.61},
                                                 {anchorOrigin.X + 1011.83, 0.0, anchorOrigin.Z + 47.29},
                                                 {anchorOrigin.X + 1700.05, 0.0, anchorOrigin.Z + 400.5}};
    for (const OceanAnchor frame : {kFarAnchor, kNextSector})
    {
        const Mathematics::WorldPosition origin = OceanAnchorOrigin(frame);
        const Rendering::CameraData camera = CameraAt({origin.X + 412.4, 6.21, origin.Z + 300.7});
        ASSERT_EQ(OceanCameraSector(camera), frame);
        const OceanParamsGPU uploaded = FillView(feature, camera, frame);
        for (const Mathematics::WorldPosition& point : points)
        {
            const Mathematics::Vector3 view = InFrame(point, frame);
            const Mathematics::Vector3 simulation = InFrame(point, kFarAnchor);
            for (uint32 cascade = 0; cascade < kOceanFFTCascades; ++cascade)
            {
                SCOPED_TRACE(::testing::Message() << "frame (" << frame.SectorX << ", " << frame.SectorZ
                                                  << "), point x " << point.X << ", cascade " << cascade);
                const float worldSize = 0.5f * static_cast<float>(1u << cascade);
                const float viewU = PatternUV(view.x, uploaded.PatternOffsetX, worldSize);
                const float viewV = PatternUV(view.z, uploaded.PatternOffsetZ, worldSize);
                const float simU = PatternUV(simulation.x, simulationOffsetX, worldSize);
                const float simV = PatternUV(simulation.z, simulationOffsetZ, worldSize);
                EXPECT_LE(OffInteger(viewU, simU), 2.0 * std::max(Ulp(viewU), Ulp(simU)));
                EXPECT_LE(OffInteger(viewV, simV), 2.0 * std::max(Ulp(viewV), Ulp(simV)));
            }
        }
    }
}

// Guard (b): 300 km out, each view's Gerstner phase at a world point (the shader's 32-bit phase of the relative
// point plus the uploaded sector phase) is the phase of the world point within 2e-4 rad, in the anchor's sector
// and one sector away; and the CPU query's height there is the height of the view's uploaded inputs: bit for bit
// in the point's own sector, within 0.1 mm one sector away.
TEST(OceanViewFrame, FarOutEveryViewTakesTheWavePhaseOfTheWorldPointThatTheQueryReads)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetAnchor(kFarAnchor);
    const OceanParamsGPU params = GerstnerParams(0.0f);
    feature.SetParams(params);
    const Mathematics::WorldPosition anchorOrigin = OceanAnchorOrigin(kFarAnchor);
    const Mathematics::WorldPosition point{anchorOrigin.X + 300.37, 0.0, anchorOrigin.Z - 211.61};
    const float queryHeight = feature.SampleSurface(point).Height;
    for (const OceanAnchor frame : {kFarAnchor, kNextSector})
    {
        SCOPED_TRACE(::testing::Message() << "frame (" << frame.SectorX << ", " << frame.SectorZ << ")");
        const Mathematics::WorldPosition origin = OceanAnchorOrigin(frame);
        const OceanParamsGPU uploaded = FillView(feature, CameraAt({origin.X + 412.4, 6.21, origin.Z + 300.7}), frame);
        const Mathematics::Vector3 view = InFrame(point, frame);
        OceanGerstnerSectorPhases phases{};
        for (uint32 i = 0; i < params.GerstnerWaveCount; ++i)
        {
            OceanGerstnerWaveTerms terms;
            ASSERT_TRUE(ResolveOceanGerstnerWave(uploaded.Waves[i], terms));
            const float shaderPhase =
                (terms.WaveNumber * (terms.DirectionX * view.x + terms.DirectionZ * view.z) +
                 uploaded.Time * terms.AngularFrequency) +
                uploaded.Waves[i].SectorPhase;
            const double worldPhase =
                static_cast<double>(terms.WaveNumber) * (static_cast<double>(terms.DirectionX) * point.X +
                                                         static_cast<double>(terms.DirectionZ) * point.Z) +
                static_cast<double>(uploaded.Time * terms.AngularFrequency);
            const double off = std::remainder(static_cast<double>(shaderPhase) - worldPhase, kTwoPi);
            EXPECT_LE(std::abs(off), 2e-4) << "wave " << i;
            phases.Phase[i] = uploaded.Waves[i].SectorPhase;
        }
        const float surfaceHeight = SampleOceanHeight(uploaded, phases, view.x, view.z);
        if (frame == kFarAnchor)
            EXPECT_EQ(Bits(surfaceHeight), Bits(queryHeight));
        else
            EXPECT_NEAR(surfaceHeight, queryHeight, 1e-4);
    }
}

// The ring snap phase puts the snap grid of a view on the world grid: 300 km out the view's sector origin less the
// phase is a whole number of snap periods, and the phase lies in [0, period). At sector (0,0) it is +0 (guard (a)).
TEST(OceanViewFrame, FarOutTheRingSnapPhaseIsTheSectorOriginModuloTheSnapPeriod)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(GerstnerParams(37.3f));
    for (const double eyeHeight : {6.21, 600.0, 3000.0})
    {
        for (const OceanAnchor frame : {kFarAnchor, kNextSector})
        {
            SCOPED_TRACE(::testing::Message() << "eye height " << eyeHeight << ", frame x " << frame.SectorX);
            const Mathematics::WorldPosition origin = OceanAnchorOrigin(frame);
            const Rendering::CameraData camera = CameraAt({origin.X + 12.37, 37.3 + eyeHeight, origin.Z - 19.83});
            const OceanParamsGPU uploaded = FillView(feature, camera, frame);
            const float period = OceanRingSnapPeriod(uploaded.PatchExtent, uploaded.RingCellsPerTile,
                                                     camera.cameraPos.y - uploaded.SeaLevel);
            for (const auto& [originAxis, phase] :
                 {std::pair{origin.X, uploaded.RingSnapPhaseX}, std::pair{origin.Z, uploaded.RingSnapPhaseZ}})
            {
                EXPECT_GE(phase, 0.0f);
                EXPECT_LT(phase, period);
                const double periods = (originAxis - static_cast<double>(phase)) / static_cast<double>(period);
                EXPECT_NEAR(periods, std::round(periods), 1e-6);
            }
        }
    }
}

// The ring eye of a view far out is the camera's exact eye relative to the view's sector, not the 32-bit world
// position (31.25 mm steps at 300 km): X and Z subtract in double and round once; Y is cameraPos.y.
TEST(OceanViewFrame, FarOutTheRingEyeIsTheExactEyeInTheViewsSector)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(GerstnerParams(0.0f));
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(kFarAnchor);
    const Mathematics::WorldPosition eye{origin.X + 12.37, 6.21, origin.Z - 19.83};
    const Rendering::CameraData camera = CameraAt(eye);
    const OceanParamsGPU uploaded = FillView(feature, camera, kFarAnchor);
    EXPECT_EQ(Bits(uploaded.RingEyeX), Bits(static_cast<float>(eye.X - origin.X)));
    EXPECT_EQ(Bits(uploaded.RingEyeZ), Bits(static_cast<float>(eye.Z - origin.Z)));
    EXPECT_EQ(Bits(uploaded.RingEyeY), Bits(camera.cameraPos.y));
    EXPECT_NEAR(uploaded.RingEyeX, 12.37, 1e-5);
    EXPECT_NEAR(uploaded.RingEyeZ, -19.83, 1e-5);
}

// Far out the camera's submersion reads the volumes and the exclusions in the frame's anchor, their frame: an eye
// inside a bounded volume of a far anchor is under the water, and an eye inside a far exclusion box is not.
TEST(OceanViewFrame, FarOutTheSubmersionReadsTheVolumesAndExclusionsInTheAnchorFrame)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(GerstnerParams(0.0f));
    feature.SetAnchor(kFarAnchor);
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(kFarAnchor);
    const Rendering::CameraData camera = CameraAt({origin.X + 12.37, -3.0, origin.Z - 19.83});
    const OceanRenderFeature::UnderwaterVolumeBox box{Mathematics::Vector3(12.0f, -5.0f, -20.0f),
                                                      Mathematics::Vector3(4.0f, 4.0f, 4.0f)};

    feature.SetUnderwaterVolumes({box});
    EXPECT_TRUE(feature.SampleViewSubmersion(camera).Submerged) << "the eye is inside the far volume";

    feature.SetUnderwaterVolumes({});
    feature.SetUnderwaterExclusionVolumes({box});
    EXPECT_FALSE(feature.SampleViewSubmersion(camera).Submerged) << "the eye is inside the far exclusion box";
}

// At each sector line (the line next to the origin and one far out whose sector index is a multiple of 16) the
// analytic detail ripples of both views read the phase of the world point: the shader's 32-bit phase of the
// relative point plus the uploaded ripple phase equals the world phase modulo 2 pi.
TEST(OceanViewFrame, AtEverySectorLineTheDetailRipplesReadTheWorldPoint)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(PatternParams());
    for (const SectorLine& line : kSectorLines)
    {
        const SectorLineViews views = ViewsAcross(feature, line);
        for (uint32 side = 0; side < 2; ++side)
        {
            const OceanParamsGPU& upload = views.Upload[side];
            const std::array<float, 3> phases = {upload.DetailRipplePhase.x, upload.DetailRipplePhase.y,
                                     upload.DetailRipplePhase.z};
            for (const Mathematics::WorldPosition& point : views.Point)
            {
                SCOPED_TRACE(::testing::Message() << "line " << line.Line << ", view " << side << ", x " << point.X);
                const Mathematics::Vector3 relative = InFrame(point, views.Frame[side]);
                const float scaledX = relative.x * upload.NormalsScale;
                const float scaledZ = relative.z * upload.NormalsScale;
                for (uint32 i = 0; i < 3; ++i)
                {
                    const float along = kOceanRipples[i].Direction.x * scaledX + kOceanRipples[i].Direction.y * scaledZ;
                    const float shaderPhase = along * kOceanRipples[i].WaveNumber + phases[i];
                    const double worldPhase = static_cast<double>(kOceanRipples[i].WaveNumber) * upload.NormalsScale *
                                              (static_cast<double>(kOceanRipples[i].Direction.x) * point.X +
                                               static_cast<double>(kOceanRipples[i].Direction.y) * point.Z);
                    ExpectSameWorldPattern(shaderPhase, worldPhase, kTwoPi, "ripple");
                }
            }
        }
    }
}

// At each sector line both views read every detail normal tile level at the UV of the world point, modulo 1.
TEST(OceanViewFrame, AtEverySectorLineTheDetailNormalTilesReadTheWorldPoint)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(PatternParams());
    for (const SectorLine& line : kSectorLines)
    {
        const SectorLineViews views = ViewsAcross(feature, line);
        for (uint32 side = 0; side < 2; ++side)
        {
            const OceanParamsGPU& upload = views.Upload[side];
            for (const Mathematics::WorldPosition& point : views.Point)
            {
                const Mathematics::Vector3 relative = InFrame(point, views.Frame[side]);
                for (uint32 level = 0; level < kOceanDetailNormalLevels; ++level)
                {
                    SCOPED_TRACE(::testing::Message() << "line " << line.Line << ", view " << side << ", level "
                                                      << level);
                    const float tile = std::ldexp(8.0f, static_cast<int>(level));
                    const float u = (relative.x * upload.NormalsScale) / tile + upload.DetailNormalOffset[level].x;
                    const float v = (relative.z * upload.NormalsScale) / tile + upload.DetailNormalOffset[level].y;
                    ExpectSameWorldPattern(u, point.X * upload.NormalsScale / tile, 1.0, "detail u");
                    ExpectSameWorldPattern(v, point.Z * upload.NormalsScale / tile, 1.0, "detail v");
                }
            }
        }
    }
}

// At each sector line both views displace a water-material footprint edge by the warp of the world point: each
// sine term's 32-bit phase of the relative point plus its uploaded phase is the world phase modulo 2 pi.
TEST(OceanViewFrame, AtEverySectorLineTheMaterialEdgeWarpReadsTheWorldPoint)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(PatternParams());
    const double broadPerMeter = static_cast<double>(kOceanEdgeWarpTau) / kOceanEdgeWarpBroadWavelength;
    const double finePerMeter = static_cast<double>(kOceanEdgeWarpTau) / kOceanEdgeWarpFineWavelength;
    for (const SectorLine& line : kSectorLines)
    {
        const SectorLineViews views = ViewsAcross(feature, line);
        for (uint32 side = 0; side < 2; ++side)
        {
            const Mathematics::Vector4& phase = views.Upload[side].MaterialEdgePhase;
            for (const Mathematics::WorldPosition& point : views.Point)
            {
                SCOPED_TRACE(::testing::Message() << "line " << line.Line << ", view " << side << ", x " << point.X);
                const Mathematics::Vector3 relative = InFrame(point, views.Frame[side]);
                const float broadX = kOceanEdgeWarpTau * relative.x / kOceanEdgeWarpBroadWavelength;
                const float broadZ = kOceanEdgeWarpTau * relative.z / kOceanEdgeWarpBroadWavelength;
                const float fineX = kOceanEdgeWarpTau * relative.x / kOceanEdgeWarpFineWavelength;
                const float fineZ = kOceanEdgeWarpTau * relative.z / kOceanEdgeWarpFineWavelength;
                ExpectSameWorldPattern(broadX + phase.x, broadPerMeter * point.X, kTwoPi, "broad x");
                ExpectSameWorldPattern(broadZ * kOceanEdgeWarpBroadYFactor + phase.y,
                                       broadPerMeter * point.Z * kOceanEdgeWarpBroadYFactor, kTwoPi, "broad z");
                ExpectSameWorldPattern(fineZ * kOceanEdgeWarpFineYFactor + phase.z,
                                       finePerMeter * point.Z * kOceanEdgeWarpFineYFactor, kTwoPi, "fine z");
                ExpectSameWorldPattern(fineX + phase.w, finePerMeter * point.X, kTwoPi, "fine x");
            }
        }
    }
}

// At each sector line both views read the two caustics layers and the caustics distortion at the UV of the world
// point, modulo 1.
TEST(OceanViewFrame, AtEverySectorLineTheCausticsReadTheWorldPoint)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(PatternParams());
    for (const SectorLine& line : kSectorLines)
    {
        const SectorLineViews views = ViewsAcross(feature, line);
        for (uint32 side = 0; side < 2; ++side)
        {
            const OceanParamsGPU& upload = views.Upload[side];
            const float invScale = 1.0f / std::max(upload.CausticsScale, 1e-3f);
            const float distortionScale = std::max(upload.CausticsDistortionScale, 1e-3f);
            const double second = static_cast<double>(kOceanCausticsSecondLayerScale) * invScale;
            for (const Mathematics::WorldPosition& point : views.Point)
            {
                SCOPED_TRACE(::testing::Message() << "line " << line.Line << ", view " << side << ", x " << point.X);
                const Mathematics::Vector3 relative = InFrame(point, views.Frame[side]);
                ExpectSameWorldPattern(relative.x * invScale + upload.CausticsOffset.x, point.X * invScale, 1.0,
                                       "first layer u");
                ExpectSameWorldPattern(relative.z * invScale + upload.CausticsOffset.y, point.Z * invScale, 1.0,
                                       "first layer v");
                ExpectSameWorldPattern(kOceanCausticsSecondLayerScale * relative.x * invScale +
                                           upload.CausticsOffset.z,
                                       point.X * second, 1.0, "second layer u");
                ExpectSameWorldPattern(kOceanCausticsSecondLayerScale * relative.z * invScale +
                                           upload.CausticsOffset.w,
                                       point.Z * second, 1.0, "second layer v");
                ExpectSameWorldPattern(relative.x / distortionScale + upload.CausticsDistortionOffset.x,
                                       point.X / distortionScale, 1.0, "distortion u");
                ExpectSameWorldPattern(relative.z / distortionScale + upload.CausticsDistortionOffset.y,
                                       point.Z / distortionScale, 1.0, "distortion v");
            }
        }
    }
}

// At each sector line both views read every foam read at the world point: a foam texture at the UV of the world
// point modulo 1, and each cell layer of the procedural foam at the world point's cell coordinate with its whole
// cells, because a hashed lattice has no period.
TEST(OceanViewFrame, AtEverySectorLineTheFoamReadsTheWorldPoint)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(PatternParams());
    const OceanFoamReadScales scales = ComputeOceanFoamReadScales(PatternParams().FoamScale);
    for (const SectorLine& line : kSectorLines)
    {
        const SectorLineViews views = ViewsAcross(feature, line);
        for (uint32 side = 0; side < 2; ++side)
        {
            const OceanParamsGPU& upload = views.Upload[side];
            for (const Mathematics::WorldPosition& point : views.Point)
            {
                const Mathematics::Vector3 relative = InFrame(point, views.Frame[side]);
                for (uint32 read = 0; read < kOceanFoamReads; ++read)
                {
                    SCOPED_TRACE(::testing::Message() << "line " << line.Line << ", view " << side << ", read "
                                                      << read);
                    const double perMeter = scales.TilesPerMeter[read];
                    const float u = static_cast<float>(relative.x * perMeter) + upload.FoamTextureOffset[read].x;
                    const float v = static_cast<float>(relative.z * perMeter) + upload.FoamTextureOffset[read].y;
                    ExpectSameWorldPattern(u, point.X * perMeter, 1.0, "texture u");
                    ExpectSameWorldPattern(v, point.Z * perMeter, 1.0, "texture v");
                    if (read >= kOceanFoamCellReads)
                        continue;
                    for (const float factor : {kOceanFoamMacroCellFactor, kOceanFoamMicroCellFactor})
                    {
                        const double cellsPerMeter = perMeter * factor;
                        const Mathematics::Vector4& cells =
                            upload.FoamCellOffset[2 * read + (factor == kOceanFoamMacroCellFactor ? 0 : 1)];
                        const float cellX = static_cast<float>(relative.x * cellsPerMeter) + cells.z;
                        const float cellZ = static_cast<float>(relative.z * cellsPerMeter) + cells.w;
                        EXPECT_EQ(cells.x, std::floor(cells.x)) << "whole cells";
                        EXPECT_EQ(cells.y, std::floor(cells.y)) << "whole cells";
                        const double bound = 8.0 * std::max(Ulp(cellX), Ulp(cellZ)) + 1e-9;
                        EXPECT_NEAR(static_cast<double>(cells.x) + cellX, point.X * cellsPerMeter, bound) << "cells x";
                        EXPECT_NEAR(static_cast<double>(cells.y) + cellZ, point.Z * cellsPerMeter, bound) << "cells z";
                    }
                }
            }
        }
    }
}

namespace
{

// A water material whose normals scale and foam scale are its own: not the ocean's (PatternParams), and no tile of
// either divides a sector.
constexpr float kMaterialNormalsScale = 0.83f;
constexpr float kMaterialFoamScale = 0.47f;

// The patterns of one pattern frame as the surface reads them: the frame's offsets and the scales it reads at.
struct ScaleFrame
{
    OceanScalePatternFrameGPU Offsets;
    float NormalsScale = 1.0f;
    float FoamScale = 1.0f;
    const char* Name = "";
};

// The view's own frame, at the ocean's scales, from the view's upload.
ScaleFrame ViewScaleFrame(const OceanParamsGPU& upload)
{
    ScaleFrame view{{}, upload.NormalsScale, upload.FoamScale, "view frame"};
    view.Offsets.RipplePhase = Mathematics::Vector4(upload.DetailRipplePhase.x, upload.DetailRipplePhase.y,
                                                    upload.DetailRipplePhase.z, 0.0f);
    std::memcpy(view.Offsets.DetailNormalOffset, upload.DetailNormalOffset, sizeof(upload.DetailNormalOffset));
    std::memcpy(view.Offsets.FoamTextureOffset, upload.FoamTextureOffset, sizeof(upload.FoamTextureOffset));
    std::memcpy(view.Offsets.FoamCellOffset, upload.FoamCellOffset, sizeof(upload.FoamCellOffset));
    return view;
}

// The material's own frame in a view in `frame`, as UploadWaterMaterials writes it into the material's record.
ScaleFrame MaterialScaleFrame(const OceanAnchor& frame)
{
    return {ComputeOceanScalePatternFrame(frame, kMaterialNormalsScale, kMaterialFoamScale), kMaterialNormalsScale,
            kMaterialFoamScale, "material frame"};
}

// The frames a fragment of the material reads: inside it its own; in its blend band its own and the view's, whose
// reads the band blends.
std::vector<ScaleFrame> MaterialFragmentFrames(const OceanParamsGPU& upload, const OceanAnchor& frame, bool band)
{
    std::vector<ScaleFrame> frames{MaterialScaleFrame(frame)};
    if (band)
        frames.push_back(ViewScaleFrame(upload));
    return frames;
}

void ExpectRipplesReadTheWorldPoint(const ScaleFrame& f, const Mathematics::Vector3& relative,
                                    const Mathematics::WorldPosition& point)
{
    const float phases[] = {f.Offsets.RipplePhase.x, f.Offsets.RipplePhase.y, f.Offsets.RipplePhase.z};
    const float scaledX = relative.x * f.NormalsScale;
    const float scaledZ = relative.z * f.NormalsScale;
    for (uint32 i = 0; i < 3; ++i)
    {
        const float along = kOceanRipples[i].Direction.x * scaledX + kOceanRipples[i].Direction.y * scaledZ;
        const float shaderPhase = along * kOceanRipples[i].WaveNumber + phases[i];
        const double worldPhase = static_cast<double>(kOceanRipples[i].WaveNumber) * f.NormalsScale *
                                  (static_cast<double>(kOceanRipples[i].Direction.x) * point.X +
                                   static_cast<double>(kOceanRipples[i].Direction.y) * point.Z);
        ExpectSameWorldPattern(shaderPhase, worldPhase, kTwoPi, f.Name);
    }
}

void ExpectDetailTilesReadTheWorldPoint(const ScaleFrame& f, const Mathematics::Vector3& relative,
                                        const Mathematics::WorldPosition& point)
{
    for (uint32 level = 0; level < kOceanDetailNormalLevels; ++level)
    {
        SCOPED_TRACE(::testing::Message() << "level " << level);
        const float tile = std::ldexp(8.0f, static_cast<int>(level));
        const float u = (relative.x * f.NormalsScale) / tile + f.Offsets.DetailNormalOffset[level].x;
        const float v = (relative.z * f.NormalsScale) / tile + f.Offsets.DetailNormalOffset[level].y;
        ExpectSameWorldPattern(u, point.X * f.NormalsScale / tile, 1.0, f.Name);
        ExpectSameWorldPattern(v, point.Z * f.NormalsScale / tile, 1.0, f.Name);
    }
}

void ExpectFoamReadsTheWorldPoint(const ScaleFrame& f, const Mathematics::Vector3& relative,
                                  const Mathematics::WorldPosition& point)
{
    const OceanFoamReadScales scales = ComputeOceanFoamReadScales(f.FoamScale);
    for (uint32 read = 0; read < kOceanFoamReads; ++read)
    {
        SCOPED_TRACE(::testing::Message() << "read " << read);
        const double perMeter = scales.TilesPerMeter[read];
        const float u = static_cast<float>(relative.x * perMeter) + f.Offsets.FoamTextureOffset[read].x;
        const float v = static_cast<float>(relative.z * perMeter) + f.Offsets.FoamTextureOffset[read].y;
        ExpectSameWorldPattern(u, point.X * perMeter, 1.0, f.Name);
        ExpectSameWorldPattern(v, point.Z * perMeter, 1.0, f.Name);
        if (read >= kOceanFoamCellReads)
            continue;
        for (const float factor : {kOceanFoamMacroCellFactor, kOceanFoamMicroCellFactor})
        {
            const double cellsPerMeter = perMeter * factor;
            const Mathematics::Vector4& cells =
                f.Offsets.FoamCellOffset[2 * read + (factor == kOceanFoamMacroCellFactor ? 0 : 1)];
            const float cellX = static_cast<float>(relative.x * cellsPerMeter) + cells.z;
            const float cellZ = static_cast<float>(relative.z * cellsPerMeter) + cells.w;
            EXPECT_EQ(cells.x, std::floor(cells.x)) << f.Name;
            EXPECT_EQ(cells.y, std::floor(cells.y)) << f.Name;
            const double bound = 8.0 * std::max(Ulp(cellX), Ulp(cellZ)) + 1e-9;
            EXPECT_NEAR(static_cast<double>(cells.x) + cellX, point.X * cellsPerMeter, bound) << f.Name;
            EXPECT_NEAR(static_cast<double>(cells.y) + cellZ, point.Z * cellsPerMeter, bound) << f.Name;
        }
    }
}

using PatternCheck = void (*)(const ScaleFrame&, const Mathematics::Vector3&, const Mathematics::WorldPosition&);

// At each sector line, both views read the pattern of `check` for a material with scales of its own at the world
// point: inside the material in its own frame, and in its blend band in both frames that the band blends.
void ExpectTheMaterialsPatternReadsTheWorldPoint(PatternCheck check)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(PatternParams());
    for (const SectorLine& line : kSectorLines)
    {
        const SectorLineViews views = ViewsAcross(feature, line);
        for (uint32 side = 0; side < 2; ++side)
        {
            for (const bool band : {false, true})
            {
                for (const ScaleFrame& f : MaterialFragmentFrames(views.Upload[side], views.Frame[side], band))
                {
                    for (const Mathematics::WorldPosition& point : views.Point)
                    {
                        SCOPED_TRACE(::testing::Message() << "line " << line.Line << ", view " << side
                                                          << (band ? ", band, " : ", inside, ") << f.Name << ", x "
                                                          << point.X << ", z " << point.Z);
                        check(f, InFrame(point, views.Frame[side]), point);
                    }
                }
            }
        }
    }
}

// True when `box` of the underwater pass holds `point`.
bool PortalBoxHolds(const OceanUnderwaterPortalBox& box, const Mathematics::Vector3& point)
{
    return std::abs(point.x - box.CenterX) <= box.HalfX && std::abs(point.y - box.CenterY) <= box.HalfY &&
           std::abs(point.z - box.CenterZ) <= box.HalfZ;
}

} // namespace

// At each sector line the analytic ripples of a water material with its own normals scale read the world point,
// inside the material and in its blend band.
TEST(OceanViewFrame, AtEverySectorLineAMaterialsOwnRipplesReadTheWorldPoint)
{
    ExpectTheMaterialsPatternReadsTheWorldPoint(ExpectRipplesReadTheWorldPoint);
}

// At each sector line every detail normal tile level of a water material with its own normals scale reads the
// world point, inside the material and in its blend band.
TEST(OceanViewFrame, AtEverySectorLineAMaterialsOwnDetailNormalTilesReadTheWorldPoint)
{
    ExpectTheMaterialsPatternReadsTheWorldPoint(ExpectDetailTilesReadTheWorldPoint);
}

// At each sector line every foam read of a water material with its own foam scale (texture and procedural cells)
// reads the world point, inside the material and in its blend band.
TEST(OceanViewFrame, AtEverySectorLineAMaterialsOwnFoamReadsTheWorldPoint)
{
    ExpectTheMaterialsPatternReadsTheWorldPoint(ExpectFoamReadsTheWorldPoint);
}

// Far out the underwater pass reads the portal data in the frame it compares them in, the view's ocean frame:
// with the anchor 300 km out and the camera in the next sector, a pixel inside a bounded volume is inside the
// volume the pass gets, a pixel inside an exclusion box is inside its exclusion, and the water material and the
// volume polygon over it hold the pixel. The checks of the exclusion's center hold the rounding: one rounding of
// the exact value in the view's frame, off by at most half an ulp.
TEST(OceanViewFrame, FarOutTheUnderwaterPassReadsThePortalDataInTheViewsFrame)
{
    OceanRenderFeature feature;
    OceanParamsGPU params = GerstnerParams(0.0f);
    params.Underwater = 1u;
    feature.SetParams(params);
    feature.SetAnchor(kFarAnchor);
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(kFarAnchor);
    const Mathematics::WorldPosition viewOrigin = OceanAnchorOrigin(kNextSector);
    const Rendering::CameraData camera = CameraAt({viewOrigin.X + 5.0, 6.21, viewOrigin.Z - 19.83});
    ASSERT_EQ(OceanCameraSector(camera), kNextSector);
    // A pixel 6 m under the sea in the anchor's sector, in the view's frame of the pass.
    const Mathematics::WorldPosition pixel{origin.X + 12.37, -6.0, origin.Z - 19.83};
    const Mathematics::Vector3 pixelInPass = InFrame(pixel, kNextSector);
    // The extraction writes each record relative to the anchor's origin.
    const OceanRenderFeature::UnderwaterVolumeBox volume{Mathematics::Vector3(12.0f, -5.0f, -20.0f),
                                                          Mathematics::Vector3(4.0f, 4.0f, 4.0f)};
    // A center with a fraction: its exact world value falls between two 32-bit values 300 km out.
    const OceanRenderFeature::UnderwaterVolumeBox exclusion{Mathematics::Vector3(12.3456f, -6.0f, -19.8765f),
                                                             Mathematics::Vector3(1.0f, 1.0f, 1.0f)};
    feature.SetUnderwaterVolumes({volume});
    feature.SetUnderwaterExclusionVolumes({exclusion});
    OceanWaterMaterialGPU material{};
    material.Bounds = Mathematics::Vector4(2.0f, -30.0f, 22.0f, -10.0f);
    material.Points[0] = Mathematics::Vector4(2.0f, -30.0f, 0.0f, 0.0f);
    material.Points[1] = Mathematics::Vector4(22.0f, -30.0f, 0.0f, 0.0f);
    material.Points[2] = Mathematics::Vector4(12.0f, -10.0f, 0.0f, 0.0f);
    material.PointCount = 3.0f;
    feature.SetWaterMaterials({material});
    OceanRenderFeature::UnderwaterVolumePolygon polygon{};
    polygon.SurfaceY = -2.0f;
    polygon.Depth = 8.0f;
    polygon.PointCount = 3u;
    for (uint32 point = 0; point < 3u; ++point)
        polygon.PointsXZ[point] = Mathematics::Vector2(material.Points[point][0], material.Points[point][1]);
    feature.SetUnderwaterVolumePolygons({polygon});
    OceanRibbonStyle ribbonStyle{};
    ribbonStyle.Width = 2.0f;
    ribbonStyle.UnderwaterDepth = 10.0f;
    ribbonStyle.Flags = 16u | 32u;
    std::vector<OceanRibbonPoint> ribbonPoints;
    for (uint32 i = 0; i <= 4; ++i)
        ribbonPoints.push_back({static_cast<float>(i * 10), 0.0f, -20.0f, 1.0f, 0.0f});
    feature.GetSplineRaster().SetTriangles(BuildOceanRibbon(ribbonPoints, ribbonStyle));

    OceanUnderwaterPortalData data;
    feature.FillUnderwaterPortalData(data, camera, kMaxOceanUnderwaterPortalVolumes,
                                     kMaxOceanUnderwaterPortalExclusions, kMaxOceanUnderwaterPortalPolygons);
    ASSERT_EQ(data.Volumes.size(), 1u);
    EXPECT_TRUE(PortalBoxHolds(data.Volumes[0], pixelInPass)) << "the pixel is inside the bounded volume";
    ASSERT_EQ(data.Exclusions.size(), 1u);
    EXPECT_TRUE(PortalBoxHolds(data.Exclusions[0], pixelInPass)) << "the pixel is inside the exclusion box";
    const double exactX = origin.X + static_cast<double>(exclusion.Center.x) - viewOrigin.X;
    const double exactZ = origin.Z + static_cast<double>(exclusion.Center.z) - viewOrigin.Z;
    EXPECT_EQ(data.Exclusions[0].CenterX, static_cast<float>(exactX)) << "rounded once";
    EXPECT_EQ(data.Exclusions[0].CenterZ, static_cast<float>(exactZ)) << "rounded once";
    EXPECT_LE(std::abs(data.Exclusions[0].CenterX - exactX), 0.5 * Ulp(data.Exclusions[0].CenterX));
    EXPECT_LE(std::abs(data.Exclusions[0].CenterZ - exactZ), 0.5 * Ulp(data.Exclusions[0].CenterZ));
    ASSERT_EQ(data.Materials.size(), 1u);
    const Mathematics::Vector4& bounds = data.Materials[0].Bounds;
    EXPECT_TRUE(pixelInPass.x >= bounds[0] && pixelInPass.x <= bounds[2] && pixelInPass.z >= bounds[1] &&
                pixelInPass.z <= bounds[3])
        << "the water material's footprint holds the pixel";
    ASSERT_EQ(data.Polygons.size(), 1u);
    for (uint32 point = 0; point < 3u; ++point)
    {
        EXPECT_EQ(data.Polygons[0].X[point], data.Materials[0].Points[point][0]) << "polygon point " << point;
        EXPECT_EQ(data.Polygons[0].Z[point], data.Materials[0].Points[point][1]) << "polygon point " << point;
    }
    ASSERT_FALSE(data.Ribbons.empty());
    const OceanRibbonTriangleGPU& root = data.Ribbons.front();
    EXPECT_TRUE(pixelInPass.x >= root.A[0] && pixelInPass.x <= root.B[0] && pixelInPass.z >= root.A[2] &&
                pixelInPass.z <= root.B[2])
        << "the ribbon tree's bounds hold the pixel";
    bool onRibbon = false;
    for (const OceanRibbonTriangleGPU& record : data.Ribbons)
    {
        Mathematics::Vector3 bary;
        if ((record.Meta[0] & 0x80000000u) == 0u && SampleOceanRibbonTriangle(record, pixelInPass.x, pixelInPass.z, bary))
            onRibbon = true;
    }
    EXPECT_TRUE(onRibbon) << "a ribbon triangle holds the pixel";
}

// With the view in sector (0,0) the pattern frame of a material with scales of its own is +0 in every lane, so the
// material's upload keeps the bits of its record.
TEST(OceanViewFrame, NearTheOriginAMaterialsOwnPatternFrameIsZero)
{
    const OceanScalePatternFrameGPU frame = MaterialScaleFrame(OceanAnchor{}).Offsets;
    const OceanScalePatternFrameGPU zero{};
    EXPECT_EQ(std::memcmp(&frame, &zero, sizeof(frame)), 0);
}

namespace
{

// The ocean's normals and foam scales, and the own scales of three water materials: no two are equal.
const Mathematics::Vector2 kOceanScales(1.0f, 1.0f);
const Mathematics::Vector2 kScalesA(0.83f, 0.47f);
const Mathematics::Vector2 kScalesB(1.37f, 0.61f);
const Mathematics::Vector2 kScalesC(0.55f, 1.9f);

// One water material at a fragment, in the order of priority: its normals and foam scales and its weight there.
struct MaterialAtFragment
{
    Mathematics::Vector2 Scales;
    float Weight = 0.0f;
};

// The two pattern slots of a fragment: slot 1 has Share, slot 0 the rest. A slot is known by its scales.
struct PatternSlots
{
    Mathematics::Vector2 Scales[2];
    float Share = 0.0f;
};

bool SameScales(const Mathematics::Vector2& a, const Mathematics::Vector2& b)
{
    return a.x == b.x && a.y == b.y;
}

// CPU port of OceanBlendPatternFrame (ocean_surface_material.glsl), in float and in the order of the shader.
void BlendPatternFrame(PatternSlots& slots, const Mathematics::Vector2& scales, float weight)
{
    if (SameScales(scales, slots.Scales[0]))
    {
        slots.Share *= 1.0f - weight;
        return;
    }
    if (slots.Share <= 0.0f || SameScales(scales, slots.Scales[1]))
    {
        slots.Scales[1] = scales;
        slots.Share = slots.Share * (1.0f - weight) + weight; // mix(share, 1, weight)
        return;
    }
    float first = (1.0f - slots.Share) * (1.0f - weight);
    const float second = slots.Share * (1.0f - weight);
    if (first <= second)
    {
        slots.Scales[0] = slots.Scales[1];
        first = second;
    }
    slots.Scales[1] = scales;
    slots.Share = weight / (first + weight);
}

// The fragments of a 2x2 quad.
constexpr std::size_t kQuadFragments = 4;

// One water material over a quad, in the order of priority: its scales and its weight at each fragment.
struct MaterialOverQuad
{
    Mathematics::Vector2 Scales;
    std::array<float, kQuadFragments> Weights{};
};

bool AnyWeight(const std::array<float, kQuadFragments>& weights)
{
    for (const float weight : weights)
        if (weight > 0.0f)
            return true;
    return false;
}

// CPU port of the slot part of OceanResolveSurfaceMaterial over a quad: both slots start at the view's frame,
// share 0. A material enters the slots of every fragment where one fragment of the quad has weight (GE_QuadAny).
std::array<PatternSlots, kQuadFragments> ResolveQuadPatternSlots(std::span<const MaterialOverQuad> materials)
{
    std::array<PatternSlots, kQuadFragments> quad;
    quad.fill(PatternSlots{{kOceanScales, kOceanScales}, 0.0f});
    for (const MaterialOverQuad& material : materials)
    {
        if (!AnyWeight(material.Weights))
            continue;
        for (std::size_t fragment = 0; fragment < kQuadFragments; ++fragment)
            BlendPatternFrame(quad[fragment], material.Scales, material.Weights[fragment]);
    }
    return quad;
}

// The slots of a fragment whose quad has its weights in all four fragments.
PatternSlots ResolvePatternSlots(std::span<const MaterialAtFragment> materials)
{
    std::vector<MaterialOverQuad> quad;
    for (const MaterialAtFragment& material : materials)
        quad.push_back({material.Scales, {material.Weight, material.Weight, material.Weight, material.Weight}});
    return ResolveQuadPatternSlots(quad)[0];
}

// The share of the patterns that the fragment reads in the frame of `scales`.
float FrameShare(const PatternSlots& slots, const Mathematics::Vector2& scales)
{
    float share = 0.0f;
    if (SameScales(slots.Scales[0], scales))
        share += 1.0f - slots.Share;
    if (SameScales(slots.Scales[1], scales))
        share += slots.Share;
    return share;
}

} // namespace

// A water material B with scales of its own inside the solid part of another one, A: across B's band each frame
// reads by its weight, A by 1 - w and B by w, so the detail normals and the foam make no line at w = 0.5.
TEST(OceanPatternSlots, AWaterMaterialInsideAnotherBlendsBothFramesByItsWeight)
{
    std::vector<float> weights;
    for (uint32 step = 1; step <= 64; ++step)
        weights.push_back(static_cast<float>(step) / 64.0f);
    weights.insert(weights.end(), {0.4999f, 0.5001f});
    for (const float w : weights)
    {
        SCOPED_TRACE(::testing::Message() << "weight of B " << w);
        const MaterialAtFragment materials[] = {{kScalesA, 1.0f}, {kScalesB, w}};
        const PatternSlots slots = ResolvePatternSlots(materials);
        EXPECT_NEAR(FrameShare(slots, kScalesB), w, 1e-6f);
        EXPECT_NEAR(FrameShare(slots, kScalesA), 1.0f - w, 1e-6f);
        EXPECT_EQ(FrameShare(slots, kOceanScales), 0.0f);
    }
}

// Without a material of scales of its own, slot 0 holds the view's frame and the share is +0, so the shading reads
// the view's frame at the look's scales: the expressions of the surface without water materials.
TEST(OceanPatternSlots, NearTheOriginWithoutOwnScalesTheFragmentReadsTheViewAtShareZero)
{
    const std::vector<std::vector<MaterialAtFragment>> cases = {
        {}, {{kOceanScales, 0.3f}}, {{kOceanScales, 1.0f}, {kOceanScales, 0.5f}}, {{kScalesA, 0.0f}}};
    for (const std::vector<MaterialAtFragment>& materials : cases)
    {
        const PatternSlots slots = ResolvePatternSlots(materials);
        EXPECT_TRUE(SameScales(slots.Scales[0], kOceanScales));
        EXPECT_EQ(Bits(slots.Share), 0u) << materials.size() << " materials";
    }
}

// A material with the ocean's scales inside a material with scales of its own gives the view's frame its weight.
TEST(OceanPatternSlots, AMaterialWithTheOceansScalesInsideAnotherGivesTheViewItsWeight)
{
    for (const float w : {0.25f, 0.5f, 0.75f, 1.0f})
    {
        const MaterialAtFragment materials[] = {{kScalesA, 1.0f}, {kOceanScales, w}};
        const PatternSlots slots = ResolvePatternSlots(materials);
        EXPECT_NEAR(FrameShare(slots, kOceanScales), w, 1e-6f) << w;
        EXPECT_NEAR(FrameShare(slots, kScalesA), 1.0f - w, 1e-6f) << w;
    }
}

// Two materials with the same scales have the same frame: their shares add up in one slot.
TEST(OceanPatternSlots, TwoMaterialsWithTheSameScalesReadOneFrame)
{
    const MaterialAtFragment materials[] = {{kScalesA, 0.6f}, {kScalesA, 0.5f}};
    const PatternSlots slots = ResolvePatternSlots(materials);
    EXPECT_NEAR(FrameShare(slots, kScalesA), 0.8f, 1e-6f);
    EXPECT_NEAR(FrameShare(slots, kOceanScales), 0.2f, 1e-6f);
}

// Where three frames overlap, the last frame in priority order keeps a slot even when its share is the smallest,
// and of the two frames before it the one with the larger share (at a tie, the later one) keeps the other; the two
// keep their ratio and sum to 1. The dropped share falls to 0 in each quad where the last frame's weight is above 0:
// a line along the quad edges at the outer edge of the third band.
TEST(OceanPatternSlots, WhereThreeFramesOverlapTheLastFrameAndTheEarlierFrameWithTheLargerShareTakeTheFragment)
{
    // Over the open sea: the bands of A (0.5) and B (0.3) overlap. Shares before the scaling: view 0.35, A 0.35, B 0.3.
    const MaterialAtFragment overSea[] = {{kScalesA, 0.5f}, {kScalesB, 0.3f}};
    PatternSlots slots = ResolvePatternSlots(overSea);
    EXPECT_EQ(FrameShare(slots, kOceanScales), 0.0f);
    EXPECT_NEAR(FrameShare(slots, kScalesA) + FrameShare(slots, kScalesB), 1.0f, 1e-6f);
    EXPECT_NEAR(FrameShare(slots, kScalesA) / FrameShare(slots, kScalesB), 0.35f / 0.3f, 1e-5f);
    // Three materials: A solid, B 0.6, then C 0.2. Shares before the scaling: A 0.32, B 0.48, C 0.2.
    const MaterialAtFragment three[] = {{kScalesA, 1.0f}, {kScalesB, 0.6f}, {kScalesC, 0.2f}};
    slots = ResolvePatternSlots(three);
    EXPECT_EQ(FrameShare(slots, kScalesA), 0.0f);
    EXPECT_NEAR(FrameShare(slots, kScalesB), 0.48f / 0.68f, 1e-6f);
    EXPECT_NEAR(FrameShare(slots, kScalesC), 0.2f / 0.68f, 1e-6f);
    // At the outer edge of C's band: A reads 0.4 without C and 0 with C at a weight just above 0.
    const MaterialAtFragment beforeEdge[] = {{kScalesA, 1.0f}, {kScalesB, 0.6f}};
    EXPECT_NEAR(FrameShare(ResolvePatternSlots(beforeEdge), kScalesA), 0.4f, 1e-6f);
    const MaterialAtFragment pastEdge[] = {{kScalesA, 1.0f}, {kScalesB, 0.6f}, {kScalesC, 1e-4f}};
    EXPECT_EQ(FrameShare(ResolvePatternSlots(pastEdge), kScalesA), 0.0f);
    // A fragment of that quad outside C's band drops A too.
    const MaterialOverQuad quadAtEdge[] = {
        {kScalesA, {1.0f, 1.0f, 1.0f, 1.0f}}, {kScalesB, {0.6f, 0.6f, 0.6f, 0.6f}}, {kScalesC, {0.0f, 0.0f, 1e-4f, 0.0f}}};
    EXPECT_EQ(FrameShare(ResolveQuadPatternSlots(quadAtEdge)[0], kScalesA), 0.0f);
}

// A quad across the outer edge of a band holds fragments outside it (weight 0) and inside it. The reads of a slot
// take their derivatives from the four fragments, so each slot holds the same frame in all four; and each fragment
// reads each frame by its weight. Over the sea (one band) and inside another band (B inside A).
TEST(OceanPatternSlots, AtTheOuterEdgeOfABandEachSlotHoldsOneFrameInTheQuad)
{
    const std::array<std::array<float, kQuadFragments>, 3> edgeWeights = {
        {{0.0f, 0.0f, 1e-4f, 0.01f}, {0.0f, 1e-6f, 0.0f, 0.0f}, {0.0f, 0.002f, 0.0f, 0.003f}}};
    for (const std::array<float, kQuadFragments>& weights : edgeWeights)
    {
        SCOPED_TRACE(::testing::Message() << "weights " << weights[0] << " " << weights[1] << " " << weights[2] << " "
                                          << weights[3]);
        const MaterialOverQuad overSea[] = {{kScalesA, weights}};
        const MaterialOverQuad nested[] = {{kScalesA, {1.0f, 1.0f, 1.0f, 1.0f}}, {kScalesB, weights}};
        const std::array<PatternSlots, kQuadFragments> seaQuad = ResolveQuadPatternSlots(overSea);
        const std::array<PatternSlots, kQuadFragments> nestedQuad = ResolveQuadPatternSlots(nested);
        for (std::size_t fragment = 0; fragment < kQuadFragments; ++fragment)
        {
            for (std::size_t slot = 0; slot < 2; ++slot)
            {
                EXPECT_TRUE(SameScales(seaQuad[fragment].Scales[slot], seaQuad[0].Scales[slot]))
                    << "over the sea, fragment " << fragment << ", slot " << slot;
                EXPECT_TRUE(SameScales(nestedQuad[fragment].Scales[slot], nestedQuad[0].Scales[slot]))
                    << "inside A, fragment " << fragment << ", slot " << slot;
            }
            const float w = weights[fragment];
            EXPECT_NEAR(FrameShare(seaQuad[fragment], kScalesA), w, 1e-6f);
            EXPECT_NEAR(FrameShare(seaQuad[fragment], kOceanScales), 1.0f - w, 1e-6f);
            EXPECT_NEAR(FrameShare(nestedQuad[fragment], kScalesB), w, 1e-6f);
            EXPECT_NEAR(FrameShare(nestedQuad[fragment], kScalesA), 1.0f - w, 1e-6f);
        }
    }
}

namespace
{

// The inputs of the two passes' blocks in these tests: caustics on, light shafts on, no local FFT and no portal.
constexpr float kSubmergedDepth = 1.5f;

OceanUnderwaterSettings PassSettings()
{
    OceanUnderwaterSettings settings{};
    settings.ReflectedCaustics_Strength = 0.6f;
    return settings;
}

OceanUnderwaterParamsGPU BuildUnderwater(const Rendering::CameraData& camera, const OceanParamsGPU& params)
{
    OceanUnderwaterParamsGPU block{};
    BuildUnderwaterParams(block, camera, params, kSubmergedDepth, true, PassSettings(), 0u, nullptr, nullptr);
    return block;
}

OceanReflectedCausticsParamsGPU BuildLightShafts(const Rendering::CameraData& camera, const OceanParamsGPU& params)
{
    OceanReflectedCausticsParamsGPU block{};
    BuildReflectedCausticsParams(block, camera, params, PassSettings(), true, 0.4f, 0u, nullptr);
    return block;
}

Mathematics::Vector3 CameraPos(const Rendering::CameraData& camera)
{
    return Mathematics::Vector3(camera.cameraPos.x, camera.cameraPos.y, camera.cameraPos.z);
}

} // namespace

// Near the origin, at P1, P1b, P1-600 and P1-3000 with the sea at 0 and at 37.3 m, each pass uploads the block of
// the 32-bit world frame byte for byte: the inverse of viewProj, view and cameraPos.
TEST(OceanUnderwaterViewFrame, NearTheOriginEachPassUploadsTheBaseBlock)
{
    for (const float seaLevel : kSeaLevels)
    {
        for (const Mathematics::WorldPosition& eye : kNearOriginEyes)
        {
            const Mathematics::WorldPosition seaEye{eye.X, eye.Y + seaLevel, eye.Z};
            SCOPED_TRACE(::testing::Message() << "sea " << seaLevel << ", eye y " << seaEye.Y);
            OceanRenderFeature feature;
            feature.SetHasOcean(true);
            feature.SetParams(GerstnerParams(seaLevel));
            const Rendering::CameraData camera = CameraAt(seaEye);
            ASSERT_EQ(OceanCameraSector(camera), OceanAnchor{});
            const OceanParamsGPU params = FillView(feature, camera, OceanAnchor{});
            const Mathematics::Matrix4x4 invViewProj = Mathematics::Inverse(camera.viewProj);

            OceanUnderwaterParamsGPU underwater{};
            FillUnderwaterParams(underwater, params, kSubmergedDepth, invViewProj, camera.view, CameraPos(camera), true,
                                 PassSettings(), 0u, nullptr, nullptr);
            const OceanUnderwaterParamsGPU uploadedUnderwater = BuildUnderwater(camera, params);
            EXPECT_EQ(std::memcmp(&uploadedUnderwater, &underwater, sizeof(underwater)), 0) << "underwater";

            OceanReflectedCausticsParamsGPU lightShafts{};
            FillReflectedCausticsParams(lightShafts, invViewProj, CameraPos(camera), params, PassSettings(), true,
                                        0.4f, 0u, nullptr);
            const OceanReflectedCausticsParamsGPU uploadedLightShafts = BuildLightShafts(camera, params);
            EXPECT_EQ(std::memcmp(&uploadedLightShafts, &lightShafts, sizeof(lightShafts)), 0) << "light shafts";
        }
    }
}

namespace
{

// A camera 300 km out in the far anchor's sector, and three pixels in front of it: 8 m, 40 m and 190 m away.
const Mathematics::WorldPosition kFarEye{OceanAnchorOrigin(kFarAnchor).X + 12.37, 6.21,
                                         OceanAnchorOrigin(kFarAnchor).Z - 19.83};
const Mathematics::WorldPosition kFarPixels[] = {{kFarEye.X + 0.7, kFarEye.Y - 1.2, kFarEye.Z + 8.3},
                                                 {kFarEye.X - 3.1, kFarEye.Y - 6.0, kFarEye.Z + 40.2},
                                                 {kFarEye.X + 11.9, kFarEye.Y - 25.0, kFarEye.Z + 190.4}};

// `matrix` times (x, y, z, w) in double, with the matrix's 32-bit elements.
std::array<double, 4> Transform(const Mathematics::Matrix4x4& matrix, const std::array<double, 4>& v)
{
    std::array<double, 4> result{};
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
            result[row] += static_cast<double>(matrix[column][row]) * v[column];
    return result;
}

// `point` relative to the camera's render origin, rounded once, as the scene's vertex stage holds it.
std::array<double, 4> RenderRelative(const Rendering::CameraData& camera, const Mathematics::WorldPosition& point)
{
    const Mathematics::Vector3Int sector = Engine::Renderer::CameraRenderOriginSector(camera);
    const double size = Mathematics::kWorldSectorSize;
    return {static_cast<float>(point.X - sector.x * size), static_cast<float>(point.Y - sector.y * size),
            static_cast<float>(point.Z - sector.z * size), 1.0};
}

// The point that a pass rebuilds from the depth of `pixel` with its inverse view-projection, in the view's frame,
// moved to the world in double.
Mathematics::WorldPosition RebuiltPixel(const Mathematics::Matrix4x4& invViewProj, const Rendering::CameraData& camera,
                                        const Mathematics::WorldPosition& pixel)
{
    const std::array<double, 4> clip = Transform(camera.viewProjRel, RenderRelative(camera, pixel));
    const std::array<double, 4> ndc{clip[0] / clip[3], clip[1] / clip[3], clip[2] / clip[3], 1.0};
    const std::array<double, 4> rebuilt = Transform(invViewProj, ndc);
    const double w = std::max(std::abs(rebuilt[3]), 1e-5);
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(OceanCameraSector(camera));
    return {origin.X + rebuilt[0] / w, rebuilt[1] / w, origin.Z + rebuilt[2] / w};
}

double Distance(const Mathematics::WorldPosition& a, const Mathematics::WorldPosition& b)
{
    return std::sqrt((a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) + (a.Z - b.Z) * (a.Z - b.Z));
}

// The bound of a rebuilt pixel: 0.1 mm, and two parts in a million of its distance for the 32-bit depth.
double RebuiltBound(const Mathematics::WorldPosition& pixel)
{
    return std::max(1e-4, 2e-6 * Distance(pixel, kFarEye));
}

// Expects the eye of a block, in the view's frame, to be the camera's exact eye within 0.1 mm.
void ExpectTheEye(const Mathematics::Vector4& cameraPos, const Rendering::CameraData& camera, const char* pass)
{
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(OceanCameraSector(camera));
    const Mathematics::WorldPosition got{origin.X + cameraPos.x, cameraPos.y, origin.Z + cameraPos.z};
    const Mathematics::WorldPosition eye = Engine::Renderer::CameraEye(camera);
    EXPECT_LE(Distance(got, eye), 1e-4) << pass << ": eye got (" << got.X << ", " << got.Y << ", " << got.Z
                                        << ") want (" << eye.X << ", " << eye.Y << ", " << eye.Z << ")";
}

} // namespace

// 300 km out, each pass rebuilds the pixel's world point from its depth: the inverse view-projection of the block
// maps the clip of the pixel to the pixel in the view's frame.
TEST(OceanUnderwaterViewFrame, FarOutEachPassRebuildsThePixelsWorldPoint)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(GerstnerParams(0.0f));
    const Rendering::CameraData camera = CameraAt(kFarEye);
    ASSERT_EQ(OceanCameraSector(camera), kFarAnchor);
    const OceanParamsGPU params = FillView(feature, camera, kFarAnchor);
    const OceanUnderwaterParamsGPU underwater = BuildUnderwater(camera, params);
    const OceanReflectedCausticsParamsGPU lightShafts = BuildLightShafts(camera, params);
    for (const Mathematics::WorldPosition& pixel : kFarPixels)
    {
        const Mathematics::WorldPosition fromUnderwater = RebuiltPixel(underwater.InvViewProj, camera, pixel);
        EXPECT_LE(Distance(fromUnderwater, pixel), RebuiltBound(pixel))
            << "underwater: got (" << fromUnderwater.X << ", " << fromUnderwater.Y << ", " << fromUnderwater.Z
            << ") want (" << pixel.X << ", " << pixel.Y << ", " << pixel.Z << ")";
        const Mathematics::WorldPosition fromLightShafts = RebuiltPixel(lightShafts.InvViewProj, camera, pixel);
        EXPECT_LE(Distance(fromLightShafts, pixel), RebuiltBound(pixel))
            << "light shafts: got (" << fromLightShafts.X << ", " << fromLightShafts.Y << ", " << fromLightShafts.Z
            << ") want (" << pixel.X << ", " << pixel.Y << ", " << pixel.Z << ")";
    }
}

// 300 km out, each pass marches from the camera's exact eye, in the view's frame.
TEST(OceanUnderwaterViewFrame, FarOutEachPassHasTheExactEye)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(GerstnerParams(0.0f));
    const Rendering::CameraData camera = CameraAt(kFarEye);
    const OceanParamsGPU params = FillView(feature, camera, kFarAnchor);
    ExpectTheEye(BuildUnderwater(camera, params).CameraPos, camera, "underwater");
    ExpectTheEye(BuildLightShafts(camera, params).CameraPos, camera, "light shafts");
}

// 300 km out, the underwater pass picks the shadow cascade of a pixel by its view depth: the view matrix of the
// block gives the pixel in the view's frame the view depth of the world pixel.
TEST(OceanUnderwaterViewFrame, FarOutTheUnderwaterViewDepthIsTheWorldPixelsDepth)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(GerstnerParams(0.0f));
    const Rendering::CameraData camera = CameraAt(kFarEye);
    const OceanParamsGPU params = FillView(feature, camera, kFarAnchor);
    const OceanUnderwaterParamsGPU underwater = BuildUnderwater(camera, params);
    for (const Mathematics::WorldPosition& pixel : kFarPixels)
    {
        const Mathematics::Vector3 relative = InFrame(pixel, kFarAnchor);
        const double got = Transform(underwater.View, {relative.x, relative.y, relative.z, 1.0})[2];
        const double want = Transform(camera.viewRel, RenderRelative(camera, pixel))[2];
        EXPECT_LE(std::abs(got - want), 1e-4) << "view depth got " << got << " want " << want;
    }
}

// 300 km out, a dry camera one sector away from the anchor sees a portal volume 30 m ahead of it and not one 30 m
// behind it: the portal data and the camera's view-projection are in one frame.
TEST(OceanUnderwaterViewFrame, FarOutADryCameraSeesThePortalAheadOfIt)
{
    OceanRenderFeature feature;
    OceanParamsGPU params = GerstnerParams(0.0f);
    params.Underwater = 1u;
    feature.SetParams(params);
    feature.SetAnchor(kFarAnchor);
    const Mathematics::WorldPosition viewOrigin = OceanAnchorOrigin(kNextSector);
    const Mathematics::WorldPosition eye{viewOrigin.X + 12.37, 6.21, viewOrigin.Z - 19.83};
    const Rendering::CameraData camera = CameraAt(eye);
    ASSERT_EQ(OceanCameraSector(camera), kNextSector);
    const Mathematics::WorldPosition anchorOrigin = OceanAnchorOrigin(kFarAnchor);
    for (const double ahead : {30.0, -30.0})
    {
        // The extraction writes each record relative to the anchor's origin.
        const Mathematics::Vector3 center(static_cast<float>(eye.X - anchorOrigin.X), -4.0f,
                                          static_cast<float>(eye.Z + ahead - anchorOrigin.Z));
        feature.SetUnderwaterVolumes({{center, Mathematics::Vector3(4.0f, 4.0f, 4.0f)}});
        OceanUnderwaterPortalData data;
        feature.FillUnderwaterPortalData(data, camera, kMaxOceanUnderwaterPortalVolumes,
                                         kMaxOceanUnderwaterPortalExclusions, kMaxOceanUnderwaterPortalPolygons);
        ASSERT_TRUE(data.Enabled);
        EXPECT_EQ(feature.IsUnderwaterPortalOnScreen(data, camera), ahead > 0.0)
            << "a volume " << ahead << " m ahead of the camera";
    }
}

namespace
{

// The blocks of both passes for `camera` from the view's parameters, as the render node builds them.
struct PassBlocks
{
    OceanUnderwaterParamsGPU Underwater;
    OceanReflectedCausticsParamsGPU LightShafts;
};

PassBlocks BuildFarBlocks(const OceanParamsGPU& feed, const Rendering::CameraData& camera)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(feed);
    const OceanParamsGPU params = feature.GetParamsForView(kView);
    return {BuildUnderwater(camera, params), BuildLightShafts(camera, params)};
}

// Expects each FFT tile of 0.5 m to 16 km to read the UV of the world pixel modulo one tile, with the block's
// pattern offset added last (FFTPatternUV): within eight units in the last place of the UV.
void ExpectTheFFTPattern(const Mathematics::Vector4& patternOffset, const Rendering::CameraData& camera,
                         const char* pass)
{
    const OceanAnchor frame = OceanCameraSector(camera);
    for (const Mathematics::WorldPosition& pixel : kFarPixels)
    {
        const Mathematics::Vector3 relative = InFrame(pixel, frame);
        for (int32 tile = 0; tile < 16; ++tile)
        {
            const float worldSize = 0.5f * static_cast<float>(1 << tile);
            const float u = PatternUV(relative.x, patternOffset.x, worldSize);
            const float v = PatternUV(relative.z, patternOffset.y, worldSize);
            EXPECT_LE(OffInteger(u, pixel.X / worldSize), 8.0 * Ulp(u))
                << pass << ": tile " << worldSize << " m u got " << u << " want " << pixel.X / worldSize << " mod 1";
            EXPECT_LE(OffInteger(v, pixel.Z / worldSize), 8.0 * Ulp(v))
                << pass << ": tile " << worldSize << " m v got " << v << " want " << pixel.Z / worldSize << " mod 1";
        }
    }
}

// Expects each Gerstner wave to take the phase of the world pixel modulo 2 pi, with the block's phase of wave i in
// phases[i / 4][i % 4] added last.
void ExpectTheWavePhases(const Mathematics::Vector4 (&phases)[kMaxGerstnerWaves / 4], const OceanParamsGPU& params,
                         const Rendering::CameraData& camera, const char* pass)
{
    const OceanAnchor frame = OceanCameraSector(camera);
    for (uint32 i = 0; i < params.GerstnerWaveCount; ++i)
    {
        OceanGerstnerWaveTerms terms;
        ASSERT_TRUE(ResolveOceanGerstnerWave(params.Waves[i], terms));
        for (const Mathematics::WorldPosition& pixel : kFarPixels)
        {
            const Mathematics::Vector3 relative = InFrame(pixel, frame);
            const float local = terms.WaveNumber * (terms.DirectionX * relative.x + terms.DirectionZ * relative.z) +
                                params.Time * terms.AngularFrequency;
            const float phase = local + phases[i / 4u][i % 4u];
            const double world = static_cast<double>(terms.WaveNumber) *
                                     (terms.DirectionX * pixel.X + terms.DirectionZ * pixel.Z) +
                                 static_cast<double>(params.Time * terms.AngularFrequency);
            const double off = std::remainder(static_cast<double>(phase) - world, kTwoPi);
            EXPECT_LE(std::abs(off), 8.0 * Ulp(phase) + 1e-6)
                << pass << ": wave " << i << " phase got " << phase << " off the world phase by " << off;
        }
    }
}

// Expects both caustics layers (scale 1 and 1.37 of `perMeter` tiles a meter) to read the world pixel's UV modulo
// one tile, with the block's offset added last: xy for the first layer, zw for the second.
void ExpectTheCausticsLayers(const Mathematics::Vector4& offset, float perMeter, const Rendering::CameraData& camera,
                             const char* pass)
{
    const OceanAnchor frame = OceanCameraSector(camera);
    const double first = perMeter;
    const double second = static_cast<double>(kOceanCausticsSecondLayerScale) * first;
    for (const Mathematics::WorldPosition& pixel : kFarPixels)
    {
        const Mathematics::Vector3 relative = InFrame(pixel, frame);
        const float localU[2] = {relative.x * perMeter, kOceanCausticsSecondLayerScale * relative.x * perMeter};
        const float localV[2] = {relative.z * perMeter, kOceanCausticsSecondLayerScale * relative.z * perMeter};
        const double worldU[2] = {pixel.X * first, pixel.X * second};
        const double worldV[2] = {pixel.Z * first, pixel.Z * second};
        for (std::size_t layer = 0; layer < 2; ++layer)
        {
            const float u = localU[layer] + offset[2 * layer];
            const float v = localV[layer] + offset[2 * layer + 1];
            EXPECT_LE(OffInteger(u, worldU[layer]), 8.0 * Ulp(localU[layer]) + 1e-6)
                << pass << ": " << perMeter << " tiles a meter, layer " << layer << " u got " << u << " want "
                << worldU[layer] << " mod 1";
            EXPECT_LE(OffInteger(v, worldV[layer]), 8.0 * Ulp(localV[layer]) + 1e-6)
                << pass << ": " << perMeter << " tiles a meter, layer " << layer << " v got " << v << " want "
                << worldV[layer] << " mod 1";
        }
    }
}

// Expects `phase` in the view's frame plus the block's sector term to be the world phase modulo 2 pi.
void ExpectThePhase(float local, float sectorTerm, double world, const char* what)
{
    const float phase = local + sectorTerm;
    const double off = std::remainder(static_cast<double>(phase) - world, kTwoPi);
    EXPECT_LE(std::abs(off), 8.0 * Ulp(local) + 1e-6) << what << " got " << phase << " off the world by " << off;
}

} // namespace

// 300 km out, each pass reads every FFT tile at the world pixel's UV and each Gerstner wave at the world pixel's
// phase: the pattern offset and the wave phases of the view's sector are in both blocks.
TEST(OceanUnderwaterViewFrame, FarOutEachPassReadsTheWavesOfTheWorldPixel)
{
    const OceanParamsGPU params = GerstnerParams(0.0f);
    const Rendering::CameraData camera = CameraAt(kFarEye);
    const PassBlocks blocks = BuildFarBlocks(params, camera);
    ExpectTheFFTPattern(blocks.Underwater.PatternOffset, camera, "underwater");
    ExpectTheFFTPattern(blocks.LightShafts.PatternOffset, camera, "light shafts");
    ExpectTheWavePhases(blocks.Underwater.WavePhases, params, camera, "underwater");
    ExpectTheWavePhases(blocks.LightShafts.WavePhases, params, camera, "light shafts");
}

// 300 km out, each pass reads both caustics layers at the world pixel's UV with its own shader's clamp of the
// caustics scale (light shafts 1e-3, underwater 0.01): at 7.3 m, at 0.005 m where the two clamps differ, and at
// 0.0005 m where both clamps hold.
TEST(OceanUnderwaterViewFrame, FarOutEachPassReadsTheCausticsOfTheWorldPixelAtItsOwnClamp)
{
    const Rendering::CameraData camera = CameraAt(kFarEye);
    for (const float causticsScale : {7.3f, 0.005f, 0.0005f})
    {
        SCOPED_TRACE(::testing::Message() << "caustics scale " << causticsScale);
        OceanParamsGPU params = GerstnerParams(0.0f);
        params.CausticsScale = causticsScale;
        const PassBlocks blocks = BuildFarBlocks(params, camera);
        ExpectTheCausticsLayers(blocks.Underwater.CausticsOffset, 1.0f / std::max(blocks.Underwater.Caustics.x, 0.01f),
                                camera, "underwater");
        ExpectTheCausticsLayers(blocks.LightShafts.CausticsOffset,
                                1.0f / std::max(blocks.LightShafts.Caustics.x, 1.0e-3f), camera, "light shafts");
    }
}

// 300 km out, the underwater pass reads the caustics distortion, each god-ray noise octave's lattice cell and the
// god-ray bands at the world pixel: the distortion phases, the cells and the band phase of the view's sector.
TEST(OceanUnderwaterViewFrame, FarOutTheUnderwaterDistortionAndGodRaysReadTheWorldPixel)
{
    OceanParamsGPU params = GerstnerParams(0.0f);
    params.CausticsScale = 7.3f;
    params.CausticsDistortionScale = 3.3f;
    const Rendering::CameraData camera = CameraAt(kFarEye);
    const OceanUnderwaterParamsGPU block = BuildFarBlocks(params, camera).Underwater;
    const OceanAnchor frame = OceanCameraSector(camera);
    const float distortionScale = block.CausticsFocus.z;
    const float cellsPerMeter = std::max(block.GodRays.z, 1.0f) * 0.0125f;
    const float octaveScales[3] = {1.0f, 2.13f, 4.31f};
    const float bandLength = std::sqrt(0.62f * 0.62f + 0.78f * 0.78f);
    const float bandX = 0.62f / bandLength;
    const float bandZ = -0.78f / bandLength;
    for (const Mathematics::WorldPosition& pixel : kFarPixels)
    {
        const Mathematics::Vector3 relative = InFrame(pixel, frame);
        ExpectThePhase(relative.z / distortionScale, block.CausticsDistortionPhase.x, pixel.Z / distortionScale,
                       "distortion of Z");
        ExpectThePhase(relative.x / distortionScale, block.CausticsDistortionPhase.y, pixel.X / distortionScale,
                       "distortion of X");
        for (int octave = 0; octave < 3; ++octave)
        {
            const Mathematics::Vector4& cells = block.GodRayCells[octave];
            const float octaveScale = octaveScales[octave];
            const float localX = relative.x * cellsPerMeter * octaveScale;
            const float localZ = relative.z * cellsPerMeter * octaveScale;
            const double perMeter = static_cast<double>(cellsPerMeter) * static_cast<double>(octaveScale);
            const double gotX = static_cast<double>(localX + cells.z) + cells.x;
            const double gotZ = static_cast<double>(localZ + cells.w) + cells.y;
            EXPECT_LE(std::abs(gotX - pixel.X * perMeter), 8.0 * Ulp(localX) + 1e-6)
                << "god-ray octave " << octave << " cell x got " << gotX << " want " << pixel.X * perMeter;
            EXPECT_LE(std::abs(gotZ - pixel.Z * perMeter), 8.0 * Ulp(localZ) + 1e-6)
                << "god-ray octave " << octave << " cell z got " << gotZ << " want " << pixel.Z * perMeter;
        }
        const float bandScale = cellsPerMeter * 9.0f;
        ExpectThePhase((bandX * relative.x + bandZ * relative.z) * bandScale, block.GodRayBandPhase.x,
                       (bandX * pixel.X + bandZ * pixel.Z) * static_cast<double>(cellsPerMeter) * 9.0,
                       "god-ray band");
    }
}
