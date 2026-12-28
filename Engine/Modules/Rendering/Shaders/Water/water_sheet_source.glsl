// The water inputs of a mesh at its own still level (a Fit To Banks fill, a pond), with no waves and no flow, and the
// hooks of Water/water_shading.glsl. Include it once, after Water/water_shading.glsl, and return
// WaterShade(sIn, WaterSheetInputs(...)) from EvaluateSurface. Fragment stage only. GE_SurfaceOriginSector() must
// give the sector that sIn.positionRelWS is relative to.

#ifndef GE_WATER_SHEET_SOURCE_GLSL
#define GE_WATER_SHEET_SOURCE_GLSL

#include "Includes/specular_aa.glsl"
#include "Includes/world_pattern.glsl"

// The scene grab exists in the transmissive pass of an IBL-enabled StandardPBR program only: Includes/ibl.glsl
// declares ge_sceneColor under the same condition.
#if defined(GE_SCENECOLOR_GRAB) && defined(GE_IBL_ENABLED) && defined(LIGHTING_MODEL_STANDARD_PBR)
#define GE_WATER_SHEET_GRAB
#endif

// The still depth of a sheet without depth data: deep water, the BedDepth of WaterInputs for "no bed".
const float kWaterSheetNoDepth = 1.0e6;

// The look and the shading shape of a sheet, from its material.
struct WaterSheetSettings
{
    WaterLook Look;           // Surface.x is the ripple strength; Surface.y is 1 / RippleSize
    float RippleSize;         // m, the wavelength of the longest ripples
    float GustAmount;         // 0..1, how much the gust patches change the ripple strength
    vec4 DepthFogFalloff;     // as WaterInputs.DepthFogFalloff
    vec2 ShallowClarity;      // as WaterInputs.ShallowClarity
    vec2 ShorelineFoam;       // x depth (m) under which shore foam forms where the gusts are average, y strength
    vec2 SubsurfaceDepth;     // as WaterInputs.SubsurfaceDepth
    vec3 SubsurfaceLobe;      // as WaterInputs.SubsurfaceLobe
    vec2 IntersectionFoam;    // as WaterInputs.IntersectionFoam
    bool DepthFromMesh;       // true: uv0.y is the still depth in meters (a Fit To Banks fill writes it)
};

// The light and the clocks of the frame.
struct WaterSheetLight
{
    vec3 SunDirection; // unit, toward the sun
    vec3 SunColor;     // the sun's color times its intensity
    vec3 Ambient;      // the ambient light where no environment source has content
    float Time;        // s, the shader clock: the foam drifts by it
    float RippleTime;  // s, the scroll clock, which wraps every 1000 s: the ripples and the gust patches move by it
    vec2 Wind;         // m/s along world X and Z, the steady scene wind at the world's main camera: the ripples follow it
};

// The still depth (m) under the fragment. With `depthFromMesh` it is uv0.y: a fill writes the depth there, and its
// rim, sunk under the waterline, reads below 0 and clamps to the waterline. Else the sheet is deep water.
float WaterSheetBedDepth(vec2 uv0, bool depthFromMesh)
{
    return depthFromMesh ? max(uv0.y, 0.0) : kWaterSheetNoDepth;
}

// --- The pattern frame ---
// The sheet reads every pattern at sIn.positionRelWS, which is exact at any distance from the world's origin. Each
// pattern adds the coordinate of the origin's sector in its own period (Includes/world_pattern.glsl), as the sea adds
// the one that OceanPatternFrame.h computes. In sector (0, 0, 0) that coordinate is 0.

// The position in a square pattern of `tileSize` m: 0..1 on each axis, at the world point of `relativeXZ`.
vec2 WaterSheetTilePosition(vec2 relativeXZ, float tileSize)
{
    vec2 tile = relativeXZ / tileSize;
    ivec3 sector = GE_SurfaceOriginSector();
    if (sector.x != 0 || sector.z != 0)
    {
        tile += vec2(GE_SectorOriginPatternCoordinate(sector.x, 1.0 / tileSize),
                     GE_SectorOriginPatternCoordinate(sector.z, 1.0 / tileSize));
    }
    return fract(tile);
}

// --- The ripples ---
// Fifteen waves in five octaves of three. Each wave vector is a whole number of cycles over a square of
// kWaterSheetRippleTile ripple sizes, so the pattern repeats exactly with the square and reads the fractional position
// in it. Octave 0 holds the longest wave, one Ripple Size long, and two waves 9 and 11 percent shorter. Each next
// octave is about 2.24 times shorter and turned about 27 degrees, down to a 25th of the Ripple Size, and in each octave
// the three waves lie about 60 degrees apart. Each wave's length is up to 14 percent off its octave's, so that no group of
// frequencies stands in small whole ratios: the ripples do not come back together after a few seconds.
const float kWaterSheetRippleTile = 32.0;
// The mean square slope (both axes) of the longest octave at strength 1, shared by its three waves. Each shorter
// octave has 1.8 times the mean square slope of the one before: the long ripples are the gentle ones.
const float kWaterSheetLongestOctaveSlopeVariance = 0.00087;
const float kWaterSheetOctaveSlopeVarianceGrowth = 1.8;
// A wave fades out while it changes from 1/6 to 1/3 of a cycle per pixel (6 to 3 pixels per wavelength), along the
// screen axis on which it changes fastest. A wave whose crests run away from the camera keeps its detail.
const float kWaterSheetRippleFadeStart = 1.0 / 6.0;
const float kWaterSheetRippleFadeEnd = 1.0 / 3.0;
// The roughness takes the faded waves' mean square slope as GGX alpha^2 (the Beckmann match), up to this cap: about
// the slopes of water in a 3 m/s wind, so that a far calm lake's glint stays narrower than a windy sea's.
const float kWaterSheetFadedSlopeVarianceCap = 0.02;
// Deep water with surface tension: omega^2 = g k + (sigma / rho) k^3.
const float kWaterSheetGravity = 9.81;               // m/s^2
const float kWaterSheetSurfaceTension = 7.4e-5;      // sigma / rho, m^3/s^2
const float kWaterSheetTwoPi = 6.2831853;

// The frequency (Hz) of a ripple of `cyclesPerMeter`, rounded to whole millihertz: each ripple then makes whole turns
// in the scroll clock's 1000 s, so the wrap of RippleTime does not move it.
float WaterSheetRippleFrequency(float cyclesPerMeter)
{
    float k = kWaterSheetTwoPi * cyclesPerMeter;
    float omega = sqrt(k * (kWaterSheetGravity + kWaterSheetSurfaceTension * k * k));
    return round(omega * (1000.0 / kWaterSheetTwoPi)) * 0.001;
}

// The ripples follow the wind. Their mean square slope is the share 1 - (1 - U / 6 m/s)^2 of the material's in a
// wind of U m/s, all of it from 6 m/s (a moderate breeze) up; still air leaves a mirror.
const float kWaterSheetFullRippleWind = 6.0; // m/s

// The factor of the ripples' slope in a wind of `windSpeed` m/s: 0 in still air, 1 from kWaterSheetFullRippleWind up.
float WaterSheetRippleWindScale(float windSpeed)
{
    float still = 1.0 - min(windSpeed / kWaterSheetFullRippleWind, 1.0);
    return sqrt(1.0 - still * still);
}

// The slope (d height / d x, d height / d z) of one wave of `cycles` over the tile, with the slope amplitude
// `slope`, at `tile`. `tileStepX` and `tileStepY` are the tile position's change per pixel. The wave fades by its
// own change per pixel; `fadedVariance` gains the mean square slope that the fade removes. The wave runs both ways
// along `cycles`: downwind (unit `windDirection`) with the share (1 + cos a) / 2 of its mean square slope and
// upwind with the rest, for the angle a between the two. So it travels with the wind, stands still across it, and
// a turn of the wind changes its shares smoothly.
vec2 WaterSheetRippleWave(vec2 cycles, float slope, vec2 windDirection, vec2 tile, vec2 tileStepX, vec2 tileStepY,
                          float tileSize, float time, inout float fadedVariance)
{
    float cyclesPerPixel = max(abs(dot(cycles, tileStepX)), abs(dot(cycles, tileStepY)));
    float fade = 1.0 - smoothstep(kWaterSheetRippleFadeStart, kWaterSheetRippleFadeEnd, cyclesPerPixel);
    fadedVariance += (1.0 - fade * fade) * 0.5 * slope * slope;
    if (fade <= 0.0)
        return vec2(0.0);
    float cyclesPerTile = sqrt(dot(cycles, cycles));
    float turns = fract(WaterSheetRippleFrequency(cyclesPerTile / tileSize) * time);
    float along = dot(cycles, windDirection) / cyclesPerTile;
    float downwind = sqrt(max(0.5 + 0.5 * along, 0.0));
    float upwind = sqrt(max(0.5 - 0.5 * along, 0.0));
    // A height of (slope / k) sin(2 pi phase) has the gradient slope cos(2 pi phase) along the wave.
    float position = fract(dot(cycles, tile));
    float wave = downwind * cos(kWaterSheetTwoPi * (position - turns)) +
                 upwind * cos(kWaterSheetTwoPi * (position + turns));
    return cycles * (slope * fade * wave / cyclesPerTile);
}

// The slope of the three waves `a`, `b` and `c` of one octave, each with the slope amplitude `slope`.
vec2 WaterSheetRippleOctave(vec2 a, vec2 b, vec2 c, float slope, vec2 windDirection, vec2 tile, vec2 tileStepX,
                            vec2 tileStepY, float tileSize, float time, inout float fadedVariance)
{
    return WaterSheetRippleWave(a, slope, windDirection, tile, tileStepX, tileStepY, tileSize, time, fadedVariance) +
           WaterSheetRippleWave(b, slope, windDirection, tile, tileStepX, tileStepY, tileSize, time, fadedVariance) +
           WaterSheetRippleWave(c, slope, windDirection, tile, tileStepX, tileStepY, tileSize, time, fadedVariance);
}

// The slope of the ripples at strength 1 at `relativeXZ` in a wind along the unit `windDirection`, and in
// `fadedVariance` the mean square slope at strength 1 of the waves that the footprint faded out. The wave vectors
// are literals, not an indexed table: a constant array indexed in a loop is copied for each invocation.
vec2 WaterSheetRippleSlope(vec2 relativeXZ, float rippleSize, vec2 windDirection, float time,
                           out float fadedVariance)
{
    float tileSize = kWaterSheetRippleTile * rippleSize;
    vec2 tileStepX = dFdx(relativeXZ) / tileSize;
    vec2 tileStepY = dFdy(relativeXZ) / tileSize;
    vec2 tile = WaterSheetTilePosition(relativeXZ, tileSize);
    float slope = sqrt(2.0 / 3.0 * kWaterSheetLongestOctaveSlopeVariance);
    float slopeGrowth = sqrt(kWaterSheetOctaveSlopeVarianceGrowth);
    fadedVariance = 0.0;
    vec2 sum = WaterSheetRippleOctave(vec2(32.0, 0.0), vec2(20.0, 30.0), vec2(18.0, -30.0), slope, windDirection,
                                      tile, tileStepX, tileStepY, tileSize, time, fadedVariance);
    slope *= slopeGrowth;
    sum += WaterSheetRippleOctave(vec2(-60.0, -27.0), vec2(-6.0, -77.0), vec2(53.0, -34.0), slope, windDirection, tile,
                                  tileStepX, tileStepY, tileSize, time, fadedVariance);
    slope *= slopeGrowth;
    sum += WaterSheetRippleOctave(vec2(89.0, 144.0), vec2(-91.0, 157.0), vec2(-146.0, 35.0), slope, windDirection,
                                  tile, tileStepX, tileStepY, tileSize, time, fadedVariance);
    slope *= slopeGrowth;
    sum += WaterSheetRippleOctave(vec2(-70.0, -300.0), vec2(-296.0, 271.0), vec2(377.0, 100.0), slope, windDirection,
                                  tile, tileStepX, tileStepY, tileSize, time, fadedVariance);
    slope *= slopeGrowth;
    sum += WaterSheetRippleOctave(vec2(179.0, -793.0), vec2(865.0, -271.0), vec2(-478.0, -639.0), slope,
                                  windDirection, tile, tileStepX, tileStepY, tileSize, time, fadedVariance);
    return sum;
}

// --- The gust patches ---
// Three slow waves of 48, 30 and 18 m over a square of 256 m; together they repeat only with the square. They travel
// at about 0.8 m/s in whole millihertz and scale the ripple strength by 1 + amount x their mean, so calmer and rougher
// patches drift across a far lake.
const float kWaterSheetGustTile = 256.0;

// The factor of the ripple strength at `relativeXZ`: 1 at amount 0.
float WaterSheetGust(vec2 relativeXZ, float amount, float time)
{
    vec2 tile = WaterSheetTilePosition(relativeXZ, kWaterSheetGustTile);
    float a = sin(kWaterSheetTwoPi * (fract(dot(vec2(5.0, 2.0), tile)) - fract(0.017 * time)));
    float b = sin(kWaterSheetTwoPi * (fract(dot(vec2(7.0, -5.0), tile)) - fract(0.027 * time)));
    float c = sin(kWaterSheetTwoPi * (fract(dot(vec2(7.0, 12.0), tile)) - fract(0.042 * time)));
    return 1.0 + amount * (a + b + c) / 3.0;
}

// The share of the shore foam's depth that the gusts give: the band is wider where the ripples are stronger.
const float kWaterSheetShoreBandNarrowest = 0.5;
const float kWaterSheetShoreBandWidest = 1.5;

// The foam scale of the sheet that WaterSheetInputs shades, for WaterFoamPatternOffset.
float waterSheetFoamScale = 1.0;

// The water inputs of a sheet at this fragment: the still level is the surface itself, the depth comes from the mesh,
// the current is zero, and the ripples tilt the wave normal.
WaterInputs WaterSheetInputs(SurfaceInput sIn, WaterSheetSettings settings, WaterSheetLight light)
{
    vec2 relativeXZ = sIn.positionRelWS.xz;
    float windSpeed = length(light.Wind);
    vec2 windDirection = windSpeed > 0.0 ? light.Wind / windSpeed : vec2(1.0, 0.0);
    float fadedVariance;
    vec2 slope = WaterSheetRippleSlope(relativeXZ, max(settings.RippleSize, 0.001), windDirection, light.RippleTime,
                                       fadedVariance);
    float gust = WaterSheetGust(relativeXZ, settings.GustAmount, light.RippleTime);
    float strength = settings.Look.Surface.x * max(gust, 0.0) * WaterSheetRippleWindScale(windSpeed);
    waterSheetFoamScale = settings.Look.FoamDetail.y;

    WaterInputs inputs;
    inputs.Look = settings.Look;
    inputs.WorldXZ = relativeXZ;
    inputs.SurfaceFootprint = WaterSurfaceFootprint(sIn);
    inputs.MacroNormal = normalize(normalize(sIn.normalWS) - vec3(slope.x, 0.0, slope.y) * strength);
    inputs.Look.Surface.z =
        GE_SpecularAAFloor(settings.Look.Surface.z,
                           min(fadedVariance * strength * strength, kWaterSheetFadedSlopeVarianceCap));
    inputs.WaveHeight = 0.0;
    inputs.WaveFoam = 0.0;
    inputs.SimShoreFoam = 0.0;
    inputs.FoamFreshness = 1.0;
    inputs.FoamDeposit = 0.0;
    inputs.BedDepth = WaterSheetBedDepth(sIn.uv0, settings.DepthFromMesh);
    inputs.BedDepthAvailable = settings.DepthFromMesh;
    inputs.Flow = vec2(0.0);
    inputs.FlowAvailable = false;
    inputs.Paint = vec4(0.0);
    inputs.SunDirection = light.SunDirection;
    inputs.SunColor = light.SunColor;
    // The procedural sky shows only where no environment source has content (WaterEnvironmentReflectionShare):
    // there the sheet reflects the ambient light.
    inputs.SkyBase = light.Ambient;
    inputs.SkyTowardsSun = light.Ambient;
    inputs.SkyAwayFromSun = light.Ambient;
    inputs.SkyDirectionality = 1.0;
    inputs.FallbackAmbient = light.Ambient;
    inputs.Underwater = false;
    // The shading's own detail ripples shade the underside only, which a sheet does not show.
    inputs.RipplePhase = vec3(0.0);
    inputs.PatternFrames = uvec2(kWaterViewPatternFrame);
    inputs.PatternShare = 0.0;
    inputs.PatternScales = vec4(settings.Look.Surface.y, settings.Look.FoamDetail.y, settings.Look.Surface.y,
                                settings.Look.FoamDetail.y);
    inputs.Time = light.Time;
    inputs.DetailedSurface = false;
    inputs.FoamTextureAssigned = false;
#ifdef GE_WATER_SHEET_GRAB
    inputs.RefractionAvailable = true;
#else
    inputs.RefractionAvailable = false;
#endif
    inputs.AccumulatedShadowAvailable = false;
    inputs.UndersideMirror = 0.0;
    inputs.DepthFogFalloff = settings.DepthFogFalloff;
    inputs.ShallowClarity = settings.ShallowClarity;
    inputs.ShorelineFoam = vec2(settings.ShorelineFoam.x *
                                    clamp(gust, kWaterSheetShoreBandNarrowest, kWaterSheetShoreBandWidest),
                                settings.ShorelineFoam.y);
    inputs.SubsurfaceDepth = settings.SubsurfaceDepth;
    inputs.SubsurfaceLobe = settings.SubsurfaceLobe;
    inputs.IntersectionFoam = settings.IntersectionFoam;
    inputs.FlowDetailScale = 0.0;
    inputs.ShallowReflectionSuppression = 0.0;
    inputs.FoamDebugMode = 0u;
    return inputs;
}

// --- The sheet's hooks of the water shading ---

vec3 WaterSampleRefraction(vec2 screenUV, float referenceDepth)
{
#ifdef GE_WATER_SHEET_GRAB
    return textureLod(ge_sceneColor, screenUV, 0.0).rgb;
#else
    return vec3(0.0);
#endif
}

float WaterFoamPattern(vec2 p, WaterFoamOffset offset, float time)
{
    return WaterProceduralFoam(p, offset, time);
}

// The origin of `sector` in a cell lattice of `cellsPerMeter` cells per meter: the whole cells in xy (X, Z), the
// fraction of a cell in zw, as OceanFrameCellOffset writes it for the sea. Whole cells are exact below 2^22.
vec4 WaterSheetSectorCellOffset(ivec3 sector, float cellsPerMeter)
{
    vec2 fraction = vec2(GE_SectorOriginPatternCoordinate(sector.x, cellsPerMeter),
                         GE_SectorOriginPatternCoordinate(sector.z, cellsPerMeter));
    return vec4(round(vec2(sector.xz) * (GE_SECTOR_SIZE * cellsPerMeter) - fraction), fraction);
}

// The offsets of the sector's origin for the untextured foam read `read`: the read's tiles per meter are those of
// WaterReadPatterns, and WaterProceduralFoam scales them by 0.6 and 2.3 for its two cell layers. The sheet has no
// foam texture, so it makes no textured read.
WaterFoamOffset WaterFoamPatternOffset(uint read)
{
    WaterFoamOffset offset = WaterFoamOffset(vec2(0.0), vec4(0.0), vec4(0.0));
    ivec3 sector = GE_SurfaceOriginSector();
    if ((sector.x == 0 && sector.z == 0) || read > kWaterFoamBubbles)
        return offset;
    float perScale = 1.0 / max(waterSheetFoamScale, 0.01);
    float tilesPerMeter = read == kWaterFoamContactClumps    ? 0.85 * perScale
                          : read == kWaterFoamContactBubbles ? 2.6 * perScale
                          : read == kWaterFoamCoverage       ? 1.25 * perScale
                                                             : 0.74 * perScale;
    offset.Macro = WaterSheetSectorCellOffset(sector, tilesPerMeter * 0.6);
    offset.Micro = WaterSheetSectorCellOffset(sector, tilesPerMeter * 2.3);
    return offset;
}

vec2 WaterDetailNormalOffset(int level)
{
    return vec2(0.0);
}

vec3 WaterRipplePatternPhase(vec3 viewPhase)
{
    return viewPhase;
}

// No detail normal texture: DetailedSurface is false, so the shading does not read it.
vec2 WaterDetailNormalSample(vec2 uv, vec2 dx, vec2 dy)
{
    return vec2(0.5);
}

// No planar mirror: the reflection is the environment's and the sky's.
vec3 WaterPlanarReflection(vec2 screenUV, vec3 macroNormal, float waterHeightOverEye, out float weight)
{
    weight = 0.0;
    return vec3(0.0);
}

vec3 WaterCaustics(vec2 worldXZ, float pathLength, vec3 sunDirection)
{
    return vec3(1.0);
}

float WaterAccumulatedShadow(vec2 worldXZ, float engineShadow)
{
    return engineShadow;
}

#endif // GE_WATER_SHEET_SOURCE_GLSL
