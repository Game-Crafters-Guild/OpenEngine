#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanTypes.h"
#include "Ocean/OceanUnderwater.h"

#include <cstddef>
#include <cstdint>

namespace GameEngine::Rendering
{
struct CameraData;
} // namespace GameEngine::Rendering

namespace GameEngine::Ocean
{

// The uniform blocks of the two passes that read the water from a view: the light shafts above the water
// (ocean_lightshafts.frag) and the underwater composite (ocean_underwater.frag). Each pass fills its block once a
// view at declare time; the builders take the view's camera and parameters. Both passes read positions in the
// view's ocean frame (OceanCameraSector: X and Z relative to the view's sector, world Y) and add each term of that
// sector last, so in the frame of sector (0,0) every term is +0 and the block is the 32-bit world block.

/// std140 mirror of OceanReflectedCausticsParams in ocean_lightshafts.frag.
struct alignas(16) OceanReflectedCausticsParamsGPU
{
    Mathematics::Matrix4x4 InvViewProj;
    Mathematics::Vector4 CameraPos;
    Mathematics::Vector4 Time;      // x time
    Mathematics::Vector4 SunDirection; // xyz toward sun
    Mathematics::Vector4 Ocean;        // x seaLevel, y causticsAvailable, z surface displacement bound, w minimum reflected rise
    Mathematics::Vector4 Caustics;     // x scale, y average, z strength, w pad
    Mathematics::Vector4 ReflectedCaustics; // x strength, y height, z falloff, w pad
    Mathematics::Vector4 FFTParams;    // x waveMode, y fftCascadeCount, z shapeWeight, w maxVertical
    Mathematics::Vector4 LocalFFT;     // x = ready local FFT stream bit mask, yzw pad
    Mathematics::Vector4 LocalFFTMaskCascadeOriginScale[kMaxOceanLodCascades];
    Mathematics::Vector4 LocalFFTMaskCascadeMeta; // x lod count
    Mathematics::Vector4 Gerstner;     // x wave count, y choppy scale
    float Waves[128]{};                // 8 floats a wave: direction xz, amplitude, wavelength, steepness, speed, pad
    Mathematics::Vector4 PatternOffset;  // xy FFT pattern offset of the view's sector; zw pad
    Mathematics::Vector4 WavePhases[kMaxGerstnerWaves / 4]; // wave i's phase at the sector origin in [i / 4][i % 4]
    Mathematics::Vector4 CausticsOffset; // the sector origin in the first caustics layer (xy) and the 1.37 layer (zw)
};
static_assert(sizeof(OceanReflectedCausticsParamsGPU) == 944,
              "OceanReflectedCausticsParamsGPU must match the std140 UBO in ocean_lightshafts.frag");
static_assert(offsetof(OceanReflectedCausticsParamsGPU, CameraPos) == 64);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, Time) == 80);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, SunDirection) == 96);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, Ocean) == 112);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, Caustics) == 128);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, ReflectedCaustics) == 144);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, FFTParams) == 160);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, LocalFFT) == 176);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, LocalFFTMaskCascadeOriginScale) == 192);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, LocalFFTMaskCascadeMeta) == 304);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, Gerstner) == 320);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, Waves) == 336);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, PatternOffset) == 848);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, WavePhases) == 864);
static_assert(offsetof(OceanReflectedCausticsParamsGPU, CausticsOffset) == 928);

/// std140 mirror of OceanUnderwaterParams in ocean_underwater.frag (set 0 binding 2).
struct alignas(16) OceanUnderwaterParamsGPU
{
    Mathematics::Matrix4x4 InvViewProj;
    Mathematics::Matrix4x4 View;        // world -> view (shadow cascade selection)
    Mathematics::Vector4 CameraPos;    // xyz world camera; w unused
    Mathematics::Vector4 FogDensity;   // rgb extinction; w = max fog distance (m)
    Mathematics::Vector4 FogFalloff;   // x start, y end, z power, w mode
    Mathematics::Vector4 DeepTint;     // rgb deep body colour; a unused
    Mathematics::Vector4 ShallowTint;  // rgb shallow scatter; a = meniscus brightness
    Mathematics::Vector4 Misc;         // x seaLevel, y meniscusWidth, z submergedDepth, w time
    Mathematics::Vector4 SunDirection; // xyz toward the sun
    Mathematics::Vector4 SunColor;     // rgb light colour * intensity
    Mathematics::Vector4 FFTParams;    // x waveMode, y fftCascadeCount, z shapeWeight, w maxVertical
    Mathematics::Vector4 LocalFFT; // x = ready local FFT stream bit mask, yzw pad
    Mathematics::Vector4 LocalFFTMaskCascadeOriginScale[kMaxOceanLodCascades];
    Mathematics::Vector4 LocalFFTMaskCascadeMeta; // x lod count
    Mathematics::Vector4 Shape;        // x maxHorizontal, y iorWater, z probeReach, w waterlineEdge
    Mathematics::Vector4 Inscatter;    // x enable, y strength, z HG phase g, w camera-depth falloff
    Mathematics::Vector4 Distortion;   // x enable, y lensK1, z lensK2, w intersection strength
    Mathematics::Vector4 GodRays;      // x mode, y strength, z density, w secondary density
    Mathematics::Vector4 ReflectedCaustics; // x strength, y height, z falloff, w pad
    Mathematics::Vector4 Caustics;     // scale, average, strength, focal depth
    Mathematics::Vector4 CausticsFocus; // depth of field, distortion strength/scale, pad
    Mathematics::Vector4 Gerstner;     // x wave count, y choppy scale
    Mathematics::Vector4 Portal;       // x enabled, y volume count, z exclusion count, w polygon count
    Mathematics::Vector4 PortalExtra;  // x occluder count, y ribbon count, z 1 = dry camera (portal-only), w pad
    float PortalVolumeBoxes[kMaxOceanUnderwaterPortalVolumes * 8]{};       // min/max vec4 pairs
    float PortalExclusionBoxes[kMaxOceanUnderwaterPortalExclusions * 8]{}; // min/max vec4 pairs
    float PortalOccluderBoxes[kMaxOceanUnderwaterPortalOccluders * 8]{};   // min/max vec4 pairs
    float PortalPolygons[kMaxOceanUnderwaterPortalPolygons *
                         (1u + kMaxOceanUnderwaterPortalPolygonPoints) * 4u]{}; // meta + point vec4s
    float Waves[128]{};                // 8 floats a wave: direction xz, amplitude, wavelength, steepness, speed, pad
    Mathematics::Vector4 PatternOffset;  // xy FFT pattern offset of the view's sector; zw pad
    Mathematics::Vector4 WavePhases[kMaxGerstnerWaves / 4]; // wave i's phase at the sector origin in [i / 4][i % 4]
    Mathematics::Vector4 CausticsOffset; // the sector origin in the first caustics layer (xy) and the 1.37 layer (zw)
    Mathematics::Vector4 CausticsDistortionPhase; // the sector origin's distortion phase: x of Z (sin), y of X (cos)
    Mathematics::Vector4 GodRayCells[3]; // per god-ray noise octave: the sector origin's whole cells xy, fraction zw
    Mathematics::Vector4 GodRayBandPhase; // x the god-ray band's phase at the sector origin
};
static_assert(sizeof(OceanUnderwaterParamsGPU) == 2480,
              "OceanUnderwaterParamsGPU must match the std140 UBO in ocean_underwater.frag");
static_assert(offsetof(OceanUnderwaterParamsGPU, View) == 64);
static_assert(offsetof(OceanUnderwaterParamsGPU, CameraPos) == 128);
static_assert(offsetof(OceanUnderwaterParamsGPU, FogDensity) == 144);
static_assert(offsetof(OceanUnderwaterParamsGPU, FogFalloff) == 160);
static_assert(offsetof(OceanUnderwaterParamsGPU, DeepTint) == 176);
static_assert(offsetof(OceanUnderwaterParamsGPU, ShallowTint) == 192);
static_assert(offsetof(OceanUnderwaterParamsGPU, Misc) == 208);
static_assert(offsetof(OceanUnderwaterParamsGPU, SunDirection) == 224);
static_assert(offsetof(OceanUnderwaterParamsGPU, SunColor) == 240);
static_assert(offsetof(OceanUnderwaterParamsGPU, FFTParams) == 256);
static_assert(offsetof(OceanUnderwaterParamsGPU, LocalFFT) == 272);
static_assert(offsetof(OceanUnderwaterParamsGPU, LocalFFTMaskCascadeOriginScale) == 288);
static_assert(offsetof(OceanUnderwaterParamsGPU, LocalFFTMaskCascadeMeta) == 400);
static_assert(offsetof(OceanUnderwaterParamsGPU, Shape) == 416);
static_assert(offsetof(OceanUnderwaterParamsGPU, Inscatter) == 432);
static_assert(offsetof(OceanUnderwaterParamsGPU, Distortion) == 448);
static_assert(offsetof(OceanUnderwaterParamsGPU, GodRays) == 464);
static_assert(offsetof(OceanUnderwaterParamsGPU, ReflectedCaustics) == 480);
static_assert(offsetof(OceanUnderwaterParamsGPU, Caustics) == 496);
static_assert(offsetof(OceanUnderwaterParamsGPU, CausticsFocus) == 512);
static_assert(offsetof(OceanUnderwaterParamsGPU, Gerstner) == 528);
static_assert(offsetof(OceanUnderwaterParamsGPU, Portal) == 544);
static_assert(offsetof(OceanUnderwaterParamsGPU, PortalExtra) == 560);
static_assert(offsetof(OceanUnderwaterParamsGPU, PortalVolumeBoxes) == 576);
static_assert(offsetof(OceanUnderwaterParamsGPU, PortalExclusionBoxes) == 832);
static_assert(offsetof(OceanUnderwaterParamsGPU, PortalOccluderBoxes) == 960);
static_assert(offsetof(OceanUnderwaterParamsGPU, PortalPolygons) == 1216);
static_assert(offsetof(OceanUnderwaterParamsGPU, Waves) == 1792);
static_assert(offsetof(OceanUnderwaterParamsGPU, PatternOffset) == 2304);
static_assert(offsetof(OceanUnderwaterParamsGPU, WavePhases) == 2320);
static_assert(offsetof(OceanUnderwaterParamsGPU, CausticsOffset) == 2384);
static_assert(offsetof(OceanUnderwaterParamsGPU, CausticsDistortionPhase) == 2400);
static_assert(offsetof(OceanUnderwaterParamsGPU, GodRayCells) == 2416);
static_assert(offsetof(OceanUnderwaterParamsGPU, GodRayBandPhase) == 2464);

/// The terms of the view's sector that both passes add last, +0 in the frame of sector (0,0): the FFT pattern
/// offset, each Gerstner wave's phase, and the offsets of the two caustics layers at `causticsPerMeter` (the
/// reciprocal of the caustics scale with the pass shader's own clamp).
struct OceanPassFrameTerms
{
    Mathematics::Vector4 PatternOffset;
    Mathematics::Vector4 WavePhases[kMaxGerstnerWaves / 4];
    Mathematics::Vector4 CausticsOffset;
};
OceanPassFrameTerms ComputeOceanPassFrameTerms(const OceanParamsGPU& params, const OceanAnchor& viewFrame,
                                               float causticsPerMeter);

/// The light shafts' block from explicit view operands: the inverse view-projection and the eye of the frame the
/// shader reads its positions in. Builds locally, then one copy into `out` (often a write-combined upload slot).
void FillReflectedCausticsParams(OceanReflectedCausticsParamsGPU& out, const Mathematics::Matrix4x4& invViewProj,
                                 const Mathematics::Vector3& cameraPos, const OceanParamsGPU& params,
                                 const OceanUnderwaterSettings& settings, bool causticsAvailable,
                                 float surfaceDisplacementBound, uint32_t localFFTReadyMask,
                                 const OceanCascadeLayoutGPU* localFFTMaskLayout);

/// The light shafts' block for a view of `camera` with the view's parameters `params`, in the view's ocean frame.
void BuildReflectedCausticsParams(OceanReflectedCausticsParamsGPU& out, const Rendering::CameraData& camera,
                                  const OceanParamsGPU& params, const OceanUnderwaterSettings& settings,
                                  bool causticsAvailable, float surfaceDisplacementBound, uint32_t localFFTReadyMask,
                                  const OceanCascadeLayoutGPU* localFFTMaskLayout);

/// The underwater block from explicit view operands: the inverse view-projection, the view matrix and the eye of
/// the frame the shader reads its positions in. Builds locally, then one copy into `out`.
void FillUnderwaterParams(OceanUnderwaterParamsGPU& out, const OceanParamsGPU& params, float submergedDepth,
                          const Mathematics::Matrix4x4& invViewProj, const Mathematics::Matrix4x4& view,
                          const Mathematics::Vector3& cameraPos,
                          bool causticsAvailable, const OceanUnderwaterSettings& settings,
                          uint32_t localFFTReadyMask, const OceanCascadeLayoutGPU* localFFTMaskLayout,
                          const OceanUnderwaterPortalData* portalData);

/// The underwater block for a view of `camera` with the view's parameters `params`, in the view's ocean frame.
void BuildUnderwaterParams(OceanUnderwaterParamsGPU& out, const Rendering::CameraData& camera,
                           const OceanParamsGPU& params, float submergedDepth, bool causticsAvailable,
                           const OceanUnderwaterSettings& settings, uint32_t localFFTReadyMask,
                           const OceanCascadeLayoutGPU* localFFTMaskLayout,
                           const OceanUnderwaterPortalData* portalData);

} // namespace GameEngine::Ocean
