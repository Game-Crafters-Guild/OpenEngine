#pragma once

#include "Mathematics/Geometry.h"
#include "Types/Types.h"

#include <cstddef>

namespace GameEngine::Mathematics
{
struct Vector3Int;
} // namespace GameEngine::Mathematics

namespace GameEngine::Rendering
{
struct SkySettings;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer {

// The octaves of the height fog's density noise (GE_HeightFogFbm, height_fog_term.glsl: the loop count).
inline constexpr int32 kHeightFogNoiseOctaves = 3;

// std140 layout of the HeightFogParams UBO: filled by HeightFogParamsUploadNode, mirrored field for
// field by height_fog_params_fields.glsl.
struct HeightFogParamsUBO
{
    float intensity = 0.0f;
    float density = 0.0f;
    float minDistance = 0.0f;
    float smoothLength = 1.0f;
    float baseHeight = 0.0f;
    float transitionLength = 120.0f;
    float maxDistance = 1000.0f;
    float gradientStrength = 0.0f;
    float emissiveR = 0.48f;
    float emissiveG = 0.54f;
    float emissiveB = 0.60f;
    float sunIntensity = 1.0f;
    float sunDirX = 0.35f;
    float sunDirY = -0.65f;
    float sunDirZ = 0.68f;
    float phase = -0.5f;
    float sunColorR = 1.0f;
    float sunColorG = 0.82f;
    float sunColorB = 0.58f;
    float phaseWeight0 = 1.0f;
    float phaseWeight1 = 0.0f;
    float skyPower = 1.0f;
    float skyFillStart = 0.0f;
    float skyFillEnd = 1.0f;
    float axisX = 0.0f;
    float axisY = 1.0f;
    float axisZ = 0.0f;
    float noiseScale = 80.0f;
    float gradientLowR = 0.48f;
    float gradientLowG = 0.54f;
    float gradientLowB = 0.60f;
    float noiseStrength = 0.0f;
    float gradientHighR = 0.72f;
    float gradientHighG = 0.78f;
    float gradientHighB = 0.85f;
    float noiseContrast = 1.25f;
    float noiseVelX = 0.0f;
    float noiseVelY = 0.0f;
    float noiseVelZ = 0.0f;
    float noiseTime = 0.0f;
    int32 flags = 0;
    int32 axisMode = 0;
    int32 gradientMode = 0;
    float maxOpacity = 0.85f;
    int32 layerMode = 0;
    float horizonHeightOffset = 0.0f;
    float horizonHeightBlendStart = 0.0f;
    float horizonHeightBlendEnd = 0.0f;
    float noiseMin = 0.0f;
    float noiseMax = 1.0f;
    float noiseFadeStart = 0.0f;
    float noiseFadeEnd = 0.0f;
    float skyHorizonOffset = 0.0f;
    float skyBottomStrength = 0.0f;
    // HeightFogColorSource: where the fog colour comes from this frame.
    int32 colorSource = 0;
    // The sky's exposure trim (2^exposureEV), times the HDRI intensity for an HDRI backdrop.
    float skyHorizonScale = 1.0f;
    // The sky's night blend, for the night composite at the horizon (backdrop source only).
    float skyNightAmount = 0.0f;
    // Added to the view azimuth before the backdrop tap, in radians: the HDRI's rotation.
    float skyAzimuthOffset = 0.0f;
    // Backdrop source: the night sky's horizon colour. Constant source: the horizon radiance before
    // skyHorizonScale.
    float skyHorizonColorR = 0.0f;
    float skyHorizonColorG = 0.0f;
    float skyHorizonColorB = 0.0f;
    // Precomputed azimuthal mean of the sky backdrop's horizon row (v = 0.5), before night glow and exposure.
    // SkyRenderNode patches these three floats on the GPU from Sky_Horizon_Mean.
    float skyHorizonMeanR = 0.0f;
    float skyHorizonMeanG = 0.0f;
    float skyHorizonMeanB = 0.0f;
    // The noise coordinate of the view's render origin in each octave, split into a whole lattice cell
    // (xyz) and a fraction in [0, 1) (xyz); w unused. SetHeightFogRenderOrigin writes them.
    float noiseOriginCell[kHeightFogNoiseOctaves][4] = {};
    float noiseOriginFraction[kHeightFogNoiseOctaves][4] = {};
    // The forward fog counts only the part of the camera ray where dot(normal, p) + d >= 0, p relative to the
    // view's render origin (a vec4 in std140). All zero: the whole ray. SetHeightFogStartPlane writes it.
    Mathematics::Plane startPlane{Mathematics::Vector3{0.0f, 0.0f, 0.0f}, 0.0f};
    // The optical depth of the sky fill at the horizon. FillHeightFogParamsUBO writes it with
    // HeightFogSkyHorizonOpticalDepth.
    float skyHorizonOpticalDepth = 0.0f;
    // Rounds the block up to std140's 16-byte block size. The shader declares no field here.
    Mathematics::Vector3 tailPadding{};
};

static_assert(sizeof(Mathematics::Plane) == 4 * sizeof(float), "startPlane is one std140 vec4");
static_assert(sizeof(HeightFogParamsUBO) == 384, "HeightFogParamsUBO must be 384 bytes");
static_assert(offsetof(HeightFogParamsUBO, skyHorizonMeanR) == 244,
              "skyHorizonMeanR must stay 4-byte aligned at byte 244 for GPU CopyBuffer");
static_assert(offsetof(HeightFogParamsUBO, skyHorizonMeanB) == 252,
              "skyHorizonMeanRGB must stay 12 contiguous bytes before noiseOriginCell");

// Values of HeightFogParamsUBO::colorSource. The sky values are sky_composite.glsl's
// GE_SKY_HORIZON_SOURCE_* values, which the fog term (height_fog_term.glsl) hands to
// GE_SkyHorizonColor.
enum class HeightFogColorSource : int32
{
    // Emissive, the gradient and the sun in-scatter term.
    Fixed = 0,
    // The sky-view LUT's horizon row at the view azimuth, under the night composite.
    SkyViewLut = 1,
    // skyHorizonColor, already the sky's horizon radiance (gradient sky, stylized ground rim).
    SkyConstant = 2,
    // The HDRI's horizon row at the view azimuth, averaged over a 64th of a turn.
    SkyHdri = 3,
};

enum HeightFogFlags : int32
{
    HeightFogFlagDistanceEnabled = 1 << 0,
    HeightFogFlagHeightEnabled = 1 << 1,
    HeightFogFlagNoiseEnabled = 1 << 2,
    HeightFogFlagSkyEnabled = 1 << 3,
};

void FillHeightFogParamsUBO(const struct PostProcessSettings& settings, HeightFogParamsUBO& out);

/// The optical depth of the sky fill at the horizon (GE_HeightFogSkyAmount). With distance fog only, it is the
/// depth of a surface at or past maxDistance (GE_HeightFogSurface). Otherwise it is 4 density^2.
float HeightFogSkyHorizonOpticalDepth(const HeightFogParamsUBO& params);

// Moves the fog's world-space terms, in double, into the frame of the render origin of `sector`: the base
// height along the fog axis, and per octave the origin's noise coordinate as a lattice cell and a fraction.
// Call it after FillHeightFogParamsUBO. In sector (0,0,0) it changes no bit.
void SetHeightFogRenderOrigin(const Mathematics::Vector3Int& sector, HeightFogParamsUBO& out);

// Starts the forward fog where the camera ray rises through the horizontal plane at world height `height`
// (meters), for an eye under that plane: a planar mirror's camera, whose ray to a reflected point crosses the
// water there. `sector` is the view's render origin.
void SetHeightFogStartPlane(float64 height, const Mathematics::Vector3Int& sector, HeightFogParamsUBO& out);

// Fills colorSource and the sky colour fields: in the sky horizon colour mode, the source the sky
// draws its horizon from and the terms it draws it with, so the fog's colour is the sky's at the
// horizon. activeSky is the frame's sky, null without one; then, and in the fixed colour mode, the
// fog keeps its fixed colour.
void FillHeightFogSkyColor(const struct PostProcessSettings& settings,
                           const Rendering::SkySettings* activeSky, HeightFogParamsUBO& out);

} // namespace GameEngine::Engine::Renderer
