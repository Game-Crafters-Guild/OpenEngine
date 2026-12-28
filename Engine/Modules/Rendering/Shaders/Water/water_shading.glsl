// The water shading of the sea and of every water mesh. A source fills WaterInputs, defines the hooks
// below after it includes this file, and returns WaterShade from its EvaluateSurface.
// Fragment stage only. Requires Includes/surface_io.glsl and Includes/view_params.glsl.

#ifndef GE_WATER_SHADING_GLSL
#define GE_WATER_SHADING_GLSL

// The face of a water is the top of it: no water lies above a wave trough, so the light on it crossed none
// (Includes/water_light.glsl).
#define GE_SURFACE_IS_WATER

#include "Includes/quad_any.glsl"
#include "Includes/reverse_z.glsl"
#include "Includes/screen_space.glsl"
#include "Water/water_intersection_gap.glsl"
#include "Water/water_optics.glsl"
#include "Includes/environment_horizon.glsl"

// The look of a body of water. The lanes match the look of OceanWaterMaterial (Ocean/ocean_material_profiles.glsl).
struct WaterLook
{
    vec4 Deep;       // rgb: the deep-water body
    vec4 Diffuse;    // rgb: the diffuse scatter seen from above
    vec4 Grazing;    // rgb: the diffuse scatter seen at a grazing angle
    vec4 Shadow;     // rgb: the diffuse scatter in shadow
    vec4 Shallow;    // rgb: the shallow-water tint
    vec4 Subsurface; // rgb: the subsurface scatter
    vec4 Foam;       // rgb: the foam
    vec4 Fog;        // rgb: the depth-fog extinction per meter; a: the refraction strength
    vec4 Surface;    // x normals strength, y normals scale, z roughness, w specular
    vec4 FoamDetail; // x foam amount, y foam scale (m), z foam feather, w foam relief strength
    vec4 Bubbles;    // x bubble coverage, y bubble parallax, z foam roughness, w Fresnel power
    vec4 Optics;     // x reflection strength, y IOR of air, z IOR of water, w subsurface strength
};

// Everything the shading reads that is not in SurfaceInput. World space, meters and seconds.
struct WaterInputs
{
    WaterLook Look;
    vec2 WorldXZ;            // the rest point (not displaced) of every lookup, in the frame of the surface's textures
    float SurfaceFootprint;  // m of surface one pixel covers (WaterSurfaceFootprint)
    vec3 MacroNormal;        // unit wave normal: foam, depth tint, screen-space lookups, shadow bias
    float WaveHeight;        // m above the still water level
    float WaveFoam;          // 0..1 foam of breaking waves
    float SimShoreFoam;      // 0..1 shore foam from a foam simulation
    float FoamFreshness;     // 0..1, 1 = fresh
    float FoamDeposit;       // 0..1 latest foam deposit, read by the foam debug view only
    float BedDepth;          // m from the still water level down to the bed; 1e6 = deep water
    bool BedDepthAvailable;  // read by the foam debug view only
    vec2 Flow;               // m/s horizontal current
    bool FlowAvailable;      // true: textured foam advects along Flow in two phases
    vec4 Paint;              // rgb paint reflectance, a coverage
    vec3 SunDirection;       // unit, toward the sun
    vec3 SunColor;           // the sun's color times its intensity: its hue, and its light through the crests
    vec3 SkyBase;            // the procedural sky where no environment source has content
    vec3 SkyTowardsSun;
    vec3 SkyAwayFromSun;
    float SkyDirectionality;
    vec3 FallbackAmbient;    // the ambient light where no environment source has content
    bool Underwater;         // the camera is under the surface: back faces shade the underside
    vec3 RipplePhase;        // rad, added last to each analytic ripple's phase; 0 near the origin
    uvec2 PatternFrames;     // the source's ids of the fragment's two pattern frames (waterPatternFrame)
    float PatternShare;      // 0..1 the share of slot 1; 0 with the view's frame in slot 0 = the look's scales only
    vec4 PatternScales;      // xy the normals and foam scales of slot 0, zw of slot 1
    float Time;              // s
    bool DetailedSurface;    // a detail normal texture is assigned (WaterDetailNormalSample reads it)
    bool FoamTextureAssigned;// a foam texture is assigned (WaterFoamPattern reads it)
    bool RefractionAvailable;// a grab of the scene behind the surface exists (WaterSampleRefraction reads it)
    bool AccumulatedShadowAvailable; // WaterAccumulatedShadow reads a water shadow of its own
    float UndersideMirror;   // 0..1 strength of the planar mirror seen from below; 0 without a capture
    vec4 DepthFogFalloff;    // x start (m), y end (m, 0 = auto), z power, w mode (0 exp, 1 linear, 2 smooth)
    vec2 ShallowClarity;     // x path length of the window (m), y fog scale at the surface
    vec2 ShorelineFoam;      // x bed depth where shore foam starts (m), y strength
    vec2 SubsurfaceDepth;    // x bed depth of full deep scatter (m), y shaping power
    vec3 SubsurfaceLobe;     // x base, y toward the sun, z the sun lobe's falloff power
    vec2 IntersectionFoam;   // x foam depth (m), y strength (0 = no intersection foam)
    float FlowDetailScale;   // the share of Flow that scrolls the analytic detail ripples
    float ShallowReflectionSuppression; // 0..1 how much clear shallow water lowers the reflection
    uint FoamDebugMode;      // 0 = shade; 1..8 = a foam or bed debug view
};

// The foam reads of WaterShade, for WaterFoamPatternOffset. A textured read takes the cells of the
// untextured read of the same layer.
const uint kWaterFoamContactClumps = 0u;
const uint kWaterFoamContactBubbles = 1u;
const uint kWaterFoamCoverage = 2u;
const uint kWaterFoamBubbles = 3u;
const uint kWaterFoamCoverageTextured = 4u;
const uint kWaterFoamBubblesTextured = 5u;

// The pattern frame whose offsets and phases the hooks return: kWaterViewPatternFrame for the view's own, else the
// source's id of a frame with normals and foam scales of its own. Only WaterReadPatterns sets it.
const uint kWaterViewPatternFrame = 0xffffffffu;
uint waterPatternFrame = kWaterViewPatternFrame;

// What one foam read adds to its pre-scaled point to read the pattern of the world point: Texture in UV,
// modulo 1; Macro and Micro for the two cell layers of WaterProceduralFoam, xy whole cells, zw the fraction.
struct WaterFoamOffset
{
    vec2 Texture;
    vec4 Macro;
    vec4 Micro;
};

// Hooks: the source defines each one after it includes this file. Defaults without the feature: refraction
// vec3(0) with RefractionAvailable false; foam WaterProceduralFoam; foam and detail normal offsets 0; detail
// normal vec2(0.5); planar weight 0 and vec3(0); caustics vec3(1); accumulated shadow the engine shadow.

// The grab of the scene behind the surface at `screenUV`, at the pre-exposure; `referenceDepth` is the raw
// scene depth at `screenUV`.
vec3 WaterSampleRefraction(vec2 screenUV, float referenceDepth);
// The foam bubble pattern, 0..1, at the pre-scaled point `p` with the offsets of its read.
float WaterFoamPattern(vec2 p, WaterFoamOffset offset, float time);
// The offsets of the foam read `read` (kWaterFoam*) in the frame waterPatternFrame.
WaterFoamOffset WaterFoamPatternOffset(uint read);
// The UV offset, modulo 1, of the detail normal tile of 8 * 2^level (WaterLayeredNormals) in the frame
// waterPatternFrame.
vec2 WaterDetailNormalOffset(int level);
// The analytic ripple phases of the frame waterPatternFrame; `viewPhase` is the view's (WaterInputs.RipplePhase).
vec3 WaterRipplePatternPhase(vec3 viewPhase);
// The encoded slopes (rg, 0..1) of the detail normal texture at `uv` with its gradients.
vec2 WaterDetailNormalSample(vec2 uv, vec2 dx, vec2 dy);
// The planar mirror's radiance per unit of reflection weight, and in `weight` the share of the reflected
// environment it hides. `waterHeightOverEye` is the surface's height over the camera (m).
vec3 WaterPlanarReflection(vec2 screenUV, vec3 macroNormal, float waterHeightOverEye, out float weight);
// The caustics factor on the refracted scene, centered on 1, for `pathLength` m of view ray through the water.
vec3 WaterCaustics(vec2 worldXZ, float pathLength, vec3 sunDirection);
// The lit share 0..1 of the water at `worldXZ`; `engineShadow` where the source has no shadow of its own.
float WaterAccumulatedShadow(vec2 worldXZ, float engineShadow);

// The m of surface one pixel covers at this fragment, from its distance and the grazing angle.
float WaterSurfaceFootprint(SurfaceInput sIn)
{
    vec3 V = normalize(sIn.viewDirWS);
    float viewDist = max(length(sIn.viewVectorWS), 1.0);
    float pixelAngle = 2.0 / max(ge_screenSize.y, 1.0);
    float grazing = 1.0 / max(abs(V.y), 0.08);
    return viewDist * pixelAngle * grazing;
}

float WaterDepthFogAutoRange(vec3 density)
{
    float maxDensity = max(max(density.r, density.g), max(density.b, 1.0e-3));
    return 8.0 / maxDensity;
}

float WaterDepthFogShapedDistance(float waterDist, vec3 density, vec4 falloff)
{
    float startDist = max(falloff.x, 0.0);
    float clearDist = max(waterDist - startDist, 0.0);
    float power = max(falloff.z, 0.01);
    float mode = falloff.w;

    if (mode < 0.5)
        return pow(clearDist, power);

    float endDist = falloff.y > startDist ? falloff.y : startDist + WaterDepthFogAutoRange(density);
    float range = max(endDist - startDist, 1.0e-3);
    float t = clamp(clearDist / range, 0.0, 1.0);
    if (mode > 1.5)
        t = t * t * (3.0 - 2.0 * t);
    t = pow(t, power);
    return t * range;
}

vec3 WaterDepthFogAlpha(vec3 density, float waterDist, vec4 falloff)
{
    float shapedDist = WaterDepthFogShapedDistance(waterDist, density, falloff);
    return vec3(1.0) - exp(-density * shapedDist);
}

// The share of the reflected sky that the environment term supplies: all of it where an environment source
// has content, else none, and the procedural sky stands in. The term itself scales by Env.iblIntensity.
float WaterEnvironmentReflectionShare()
{
#ifdef GE_IBL_ENABLED
    return Env.iblUp.w;
#else
    return 0.0;
#endif
}

// The ambient of the water at `positionWS` facing `normalDir`: the environment's irradiance with the
// point's own sky light, or `fallbackAmbient` where no environment source has content.
vec3 WaterApplyIblAmbient(vec3 fallbackAmbient, vec3 positionWS, vec3 normalDir)
{
#ifdef GE_IBL_ENABLED
    // The radiometric water body opts out of the standard ambient term; foam and paint use the
    // SurfaceOutput participation flag that WaterShade sets.
    return WaterBlendIblAmbient(fallbackAmbient, GE_SkyLightIrradiance(GE_SkyLightAt(positionWS), normalDir, 0.0),
                                Env.iblUp.w);
#else
    return fallbackAmbient;
#endif
}

vec2 WaterHash2(vec2 p)
{
    p = vec2(dot(p, vec2(127.1, 311.7)), dot(p, vec2(269.5, 183.3)));
    return fract(sin(p) * 43758.5453);
}

// Cellular (Worley) noise: the distance to the nearest feature point. Foam is bubbly and
// cellular, so this is the texture-free foam pattern. About 0 at bubble centers, rising toward
// cell edges; callers invert it for rounded bubbles. `cells` is a whole number of cells added to the
// cell of p; a cell index is exact below 2^24.
float WaterWorley(vec2 p, vec2 cells)
{
    vec2 ip = floor(p) + cells;
    vec2 fp = fract(p);
    float d = 1.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            vec2 g = vec2(float(x), float(y));
            vec2 o = WaterHash2(ip + g);
            vec2 r = g + o - fp;
            d = min(d, dot(r, r));
        }
    }
    return sqrt(d);
}

// Two-scale bubbly foam drifting with time: large foam clumps modulated by fine bubbles. The
// default of the WaterFoamPattern hook.
float WaterProceduralFoam(vec2 p, WaterFoamOffset offset, float time)
{
    float macro = 1.0 - WaterWorley(p * 0.6 + vec2(time * 0.03, time * 0.02) + offset.Macro.zw, offset.Macro.xy);
    float micro = 1.0 - WaterWorley(p * 2.3 - vec2(time * 0.05, time * 0.04) + offset.Micro.zw, offset.Micro.xy);
    return clamp(macro * 0.65 + micro * 0.5, 0.0, 1.0);
}

// Adapted from Crest OceanFoam.hlsl / OceanNormalMapping.hlsl (MIT; see
// Engine/Modules/Ocean/NOTICE). Two overlapping phases keep the flow distortion
// bounded. A phase wraps only while its contribution is zero.
vec3 WaterFlowPhases(float time)
{
    float phase = mod(time, 2.0);
    return vec3(phase, mod(time + 1.0, 2.0), 1.0 - abs(phase - 1.0));
}

// The foam pattern at `worldXZ` advected along `flow` in two phases; without a flow, the pattern in place.
float WaterFlowFoam(vec2 worldXZ, vec2 flow, bool flowAvailable, float scale, vec2 offset, WaterFoamOffset pattern,
                    float time)
{
    vec3 phase = WaterFlowPhases(time);
    vec2 base = worldXZ / max(scale, 0.01) + offset;
    if (!flowAvailable)
        return WaterFoamPattern(base, pattern, time);
    vec2 velocity = flow / max(scale, 0.01);
    float a = WaterFoamPattern(base - velocity * phase.x, pattern, time);
    float b = WaterFoamPattern(base - velocity * phase.y, pattern, time);
    return mix(b, a, phase.z);
}

vec2 WaterNormalLayer(vec2 worldXZ, float tileSize, int level, float time)
{
    vec2 uv = worldXZ / tileSize;
    // The tile's offset is added last, after the drift. At offset 0 each sample point then keeps the
    // operations of the read without an offset, so the drift product cannot fuse in another way.
    vec2 offset = WaterDetailNormalOffset(level);
    // Different pixels can choose adjacent scale bands. Differentiate the world
    // coordinate before dividing by the local tile size, so a band boundary does
    // not create a spurious mip spike from the discontinuous scale selection.
    vec2 dx = dFdx(worldXZ) / tileSize, dy = dFdy(worldXZ) / tileSize;
    vec2 a = WaterDetailNormalSample((uv + time * vec2(0.025, 0.018)) + offset, dx, dy) * 2.0 - 1.0;
    // Rotate the coordinates, offset, gradients and decoded slopes of the second sample.
    vec2 b = WaterDetailNormalSample((vec2(-uv.y, uv.x) + time * vec2(-0.017, 0.023)) + vec2(-offset.y, offset.x),
                                     vec2(-dx.y, dx.x), vec2(-dy.y, dy.x)) *
                 2.0 -
             1.0;
    return 0.5 * (a + vec2(b.y, -b.x));
}

vec2 WaterLayeredNormals(vec2 worldXZ, float footprint, float time)
{
    // Fade between adjacent powers-of-two scales, keeping distant detail
    // resolvable without a visible ring at a cascade boundary.
    float level = max(log2(max(footprint * 32.0, 1.0)), 0.0);
    float tile = 8.0 * exp2(floor(level));
    int tileLevel = int(floor(level));
    return mix(WaterNormalLayer(worldXZ, tile, tileLevel, time),
               WaterNormalLayer(worldXZ, tile * 2.0, tileLevel + 1, time), fract(level));
}

vec3 WaterFlowNormal(vec2 worldXZ, vec2 flow, float footprint, float time)
{
    vec3 phase = WaterFlowPhases(time);
    vec2 a = worldXZ - flow * phase.x;
    vec2 b = worldXZ - flow * phase.y;
    vec2 slope = mix(WaterLayeredNormals(b, footprint, time),
                     WaterLayeredNormals(a, footprint, time), phase.z);
    return normalize(vec3(slope.x, 1.0, slope.y));
}

// Cheap per-pixel high-frequency normal detail (analytic micro-ripples): the fine surface
// sparkle without a texture. `phase` is added last to each ripple. Returns a perturbation normal, Y up.
vec3 WaterDetailNormal(vec2 pointXZ, vec3 phase, float time)
{
    const vec2 kRippleDirection1 = vec2(0.80, 0.60);
    const vec2 kRippleDirection2 = vec2(-0.50, 0.86);
    const vec2 kRippleDirection3 = vec2(0.20, -0.98);
    const float kRippleWavenumber1 = 1.30, kRippleWavenumber2 = 2.10, kRippleWavenumber3 = 3.70; // rad/m
    const float kRippleAmplitude1 = 0.060, kRippleAmplitude2 = 0.040, kRippleAmplitude3 = 0.022;   // m

    float p1 = (dot(kRippleDirection1, pointXZ) * kRippleWavenumber1 + time * 1.7) + phase.x;
    float p2 = (dot(kRippleDirection2, pointXZ) * kRippleWavenumber2 + time * 2.3) + phase.y;
    float p3 = (dot(kRippleDirection3, pointXZ) * kRippleWavenumber3 + time * 3.1) + phase.z;

    // slope = d/dXZ of sum(a*sin(phase)) = sum(a*k*cos(phase)*dir)
    vec2 slope = kRippleAmplitude1 * kRippleWavenumber1 * cos(p1) * kRippleDirection1
               + kRippleAmplitude2 * kRippleWavenumber2 * cos(p2) * kRippleDirection2
               + kRippleAmplitude3 * kRippleWavenumber3 * cos(p3) * kRippleDirection3;
    return normalize(vec3(-slope.x, 1.0, -slope.y));
}

const vec2 kFoamWindDirection = vec2(0.866, 0.5);

// The patterns that the normals and foam scales set, read in one pattern frame. WaterShade reads them in each
// pattern frame of the fragment and blends the results, so each pattern reads its own world point in every frame.
struct WaterPatternReads
{
    vec3 Detail;          // the detail perturbation normal, Y up
    float ContactClumps;  // the two intersection foam reads; 0 without intersection foam
    float ContactBubbles;
    float Coverage;       // the foam pattern that the coverage dissolves
    float Bubbles;        // the bubble underlayer pattern
};

// The reads in the frame `frame` at `normalsScale` and `foamScale`; Nmacro is the side's wave normal.
WaterPatternReads WaterReadPatterns(WaterInputs inputs, uint frame, float normalsScale, float foamScale, vec3 Nmacro,
                                    vec3 V, bool texturedFoam)
{
    waterPatternFrame = frame;
    inputs.RipplePhase = WaterRipplePatternPhase(inputs.RipplePhase);
    WaterPatternReads reads;
    vec2 foamSampleXZ = inputs.WorldXZ;
    vec2 flowVel = inputs.Flow;
    float detailFootprint = inputs.SurfaceFootprint * normalsScale;
    vec3 detail;
    if (inputs.DetailedSurface)
    {
        detail = WaterFlowNormal(inputs.WorldXZ * normalsScale, flowVel * normalsScale * inputs.FlowDetailScale,
                                 detailFootprint, inputs.Time);
    }
    else
    {
        vec2 detailUV = inputs.WorldXZ - flowVel * inputs.Time * inputs.FlowDetailScale;
        detail = WaterDetailNormal(detailUV * normalsScale, inputs.RipplePhase, inputs.Time);
    }
    reads.Detail = detail;

    reads.ContactClumps = 0.0;
    reads.ContactBubbles = 0.0;
    if (inputs.IntersectionFoam.y > 0.0)
    {
        vec2 contactUV = foamSampleXZ / max(foamScale, 0.01);
        reads.ContactClumps =
            WaterFoamPattern(contactUV * 0.85 + vec2(inputs.Time * 0.07, -inputs.Time * 0.035),
                             WaterFoamPatternOffset(kWaterFoamContactClumps), inputs.Time);
        reads.ContactBubbles =
            WaterFoamPattern(contactUV * 2.6 - vec2(inputs.Time * 0.04, inputs.Time * 0.055),
                             WaterFoamPatternOffset(kWaterFoamContactBubbles), inputs.Time);
    }

    if (texturedFoam)
    {
        float foamTile = max(foamScale, 0.01) / 1.25;
        vec2 foamDrift = vec2(inputs.Time * 0.1);
        reads.Coverage = WaterFlowFoam(foamSampleXZ, flowVel, inputs.FlowAvailable, foamTile, foamDrift,
                                       WaterFoamPatternOffset(kWaterFoamCoverageTextured), inputs.Time);
        float bubbleTile = max(foamScale, 0.01) / 0.74;
        // Bounded parallax suggests bubbles below the surface without a grazing-angle
        // singularity. Use the geometric normal to avoid sparkle in this broad layer.
        vec2 parallax = -inputs.Look.Bubbles.y * V.xz / max(abs(dot(Nmacro, V)), 0.25);
        vec2 bubbleOffset = 0.5 * inputs.Time * kFoamWindDirection / bubbleTile +
                            0.125 * Nmacro.xz + parallax;
        reads.Bubbles = WaterFlowFoam(foamSampleXZ, flowVel, inputs.FlowAvailable, bubbleTile, bubbleOffset,
                                      WaterFoamPatternOffset(kWaterFoamBubblesTextured), inputs.Time);
    }
    else
    {
        vec2 foamUV = 1.25 * foamSampleXZ / max(foamScale, 0.01) + vec2(inputs.Time * 0.1);
        reads.Coverage = WaterFoamPattern(foamUV, WaterFoamPatternOffset(kWaterFoamCoverage), inputs.Time);
        vec2 bubbleUV = (foamSampleXZ + 0.5 * inputs.Time * kFoamWindDirection) * (0.74 / max(foamScale, 0.01)) +
                        0.125 * Nmacro.xz;
        reads.Bubbles = WaterFoamPattern(bubbleUV, WaterFoamPatternOffset(kWaterFoamBubbles), inputs.Time);
    }
    return reads;
}

// The fragment's reads. With share 0 and the view's frame in slot 0: the view's frame at the look's scales
// `normalsScale` and `foamScale`. Else each slot's frame at its own scales, blended by the share of slot 1. A slot
// reads where a fragment of its quad needs it, so the implicit derivatives of its reads come from four fragments that
// all read; a fragment that does not need the slot does not use the result.
WaterPatternReads WaterReadFragmentPatterns(WaterInputs inputs, float normalsScale, float foamScale, vec3 Nmacro,
                                            vec3 V, bool texturedFoam)
{
    float share = inputs.PatternShare;
    bvec2 quadReads = bvec2(GE_QuadAny(share < 1.0), GE_QuadAny(share > 0.0));
    WaterPatternReads first;
    WaterPatternReads second;
    if (quadReads.x)
    {
        bool viewOnly = share <= 0.0 && inputs.PatternFrames.x == kWaterViewPatternFrame;
        vec2 firstScales = viewOnly ? vec2(normalsScale, foamScale) : inputs.PatternScales.xy;
        first = WaterReadPatterns(inputs, inputs.PatternFrames.x, firstScales.x, firstScales.y, Nmacro, V,
                                  texturedFoam);
    }
    if (quadReads.y)
        second = WaterReadPatterns(inputs, inputs.PatternFrames.y, inputs.PatternScales.z, inputs.PatternScales.w,
                                   Nmacro, V, texturedFoam);
    if (share <= 0.0)
        return first;
    if (share >= 1.0)
        return second;
    first.Detail = normalize(mix(first.Detail, second.Detail, share));
    first.ContactClumps = mix(first.ContactClumps, second.ContactClumps, share);
    first.ContactBubbles = mix(first.ContactBubbles, second.ContactBubbles, share);
    first.Coverage = mix(first.Coverage, second.Coverage, share);
    first.Bubbles = mix(first.Bubbles, second.Bubbles, share);
    return first;
}

vec3 WaterTintPositiveHighlights(vec3 factor, vec3 tint)
{
    vec3 darkening = min(factor, vec3(1.0));
    vec3 highlight = max(factor - vec3(1.0), vec3(0.0));
    float highlightPeak = max(max(highlight.r, highlight.g), highlight.b);
    if (highlightPeak <= 1.0e-5)
        return factor;

    vec3 highlightTint = max(tint, vec3(0.0));
    float tintPeak = max(max(highlightTint.r, highlightTint.g), max(highlightTint.b, 1.0e-3));
    highlightTint /= tintPeak;
    return darkening + highlight * highlightTint;
}

// Foam breaks the waterline at the scene depth into bubbles and streaks.
// Give the whole quad a gap and water depth for the fine derivatives. Disabled foam uses zeros
// and skips the center and neighbor depth reads.
float WaterIntersectionFoam(SurfaceInput sIn, WaterInputs inputs, WaterPatternReads patterns, bool intersectionEnabled)
{
    float intersection = 0.0;
    float ifFragEye = 0.0;
    ivec2 ifTexel = ivec2(0);
    float ifSceneRaw = 0.0;
    float ifGap = 0.0;
    if (intersectionEnabled)
    {
        ifFragEye = GE_EyeDepthFromRaw(gl_FragCoord.z, sIn.screenUV);
        ifTexel = GE_ScreenTexel(gl_FragCoord.xy * ge_screenSize.zw);
        ifSceneRaw = texelFetch(ge_sceneDepth, ifTexel, 0).r;
        float ifSceneEye = GE_EyeDepthFromRaw(ifSceneRaw, sIn.screenUV);
        ifGap = ifSceneEye - ifFragEye;
    }
    vec2 ifGapDerivatives =
        WaterIntersectionGapDerivatives(ifGap, ifFragEye, ifTexel, sIn.screenUV, intersectionEnabled);
    if (intersectionEnabled)
    {
        vec2 ifProfile = WaterIntersectionFoamProfile(ifGap, ifGapDerivatives, inputs.IntersectionFoam.x);
        float line = ifProfile.x;
        float wash = ifProfile.y;

        float breakup = smoothstep(0.18, 0.82, patterns.ContactClumps * 0.65 + patterns.ContactBubbles * 0.45);

        // Mask background pixels after the quad has computed the derivatives.
        intersection = clamp((line + wash * breakup * 0.75) * inputs.IntersectionFoam.y, 0.0, 1.0) *
                       float(!IsBackgroundDepth(ifSceneRaw));
    }
    return intersection;
}

SurfaceOutput WaterShade(SurfaceInput sIn, WaterInputs inputs)
{
    // The detailed surface (filtered normal-map ripples, foam relief, submerged
    // bubbles, filtered glint) shades only where a detail normal texture is
    // assigned. Without one, every term below is the analytic surface's.
    bool detailedSurface = inputs.DetailedSurface;
    SurfaceOutput o = DefaultSurfaceOutput();
    o.iblGroundDarkening = 0.0;
    vec3 V = normalize(sIn.viewDirWS);
    float surfaceFootprint = inputs.SurfaceFootprint;
    float normalsStrength = inputs.Look.Surface.x;
    float normalsScale = inputs.Look.Surface.y;
    float foamScale = inputs.Look.FoamDetail.y;
    float foamFeather = inputs.Look.FoamDetail.z;
    float reflectionStrength = inputs.Look.Optics.x;
    float iorAir = inputs.Look.Optics.y;
    float iorWater = inputs.Look.Optics.z;
    float subsurfaceStrength = inputs.Look.Optics.w;

    // The wave normal drives foam, the depth tint, the screen-space lookups and the shadow bias.
    // The detail ripples change only the shading normal.
    vec3 macroN = inputs.MacroNormal;
    vec2 foamSampleXZ = inputs.WorldXZ;

    // Under water the surface draws two-sided and a back face is the underside. The adapter flips
    // o.normalWS for back faces; these local normals flip here for the underside terms only.
    float underBelow = (inputs.Underwater && !gl_FrontFacing) ? 1.0 : 0.0;
    vec3 NmacroTop = normalize(macroN);
    vec3 Nmacro = mix(NmacroTop, -NmacroTop, underBelow);
    bool texturedFoam = detailedSurface && inputs.FoamTextureAssigned;
    // The current scrolls the detail ripples downstream; zero flow leaves them in place. The detail
    // texture advects in two overlapping phases, so it never stretches; the analytic detail scrolls.
    WaterPatternReads patterns = WaterReadFragmentPatterns(inputs, normalsScale, foamScale, Nmacro, V, texturedFoam);

    // The detail fades at grazing angles and with the footprint, so it does not shimmer.
    float detailFade = smoothstep(0.06, 0.35, abs(dot(macroN, V)));
    float detailFootprint = surfaceFootprint * normalsScale;
    if (!detailedSurface)
        detailFade *= 1.0 - smoothstep(0.35, 1.25, detailFootprint);
    vec3 detail = patterns.Detail;
    // Keep geometric normals for contact and shadow bias; the filtered shading
    // normal adds ripple detail to reflections and surface lighting.
    vec3 Ntop = normalize(NmacroTop + vec3(detail.x, 0.0, detail.z) * detailFade * 0.5 * normalsStrength);
    vec3 N = mix(Ntop, -Ntop, underBelow);

    vec3 sunDir = normalize(inputs.SunDirection); // toward the sun
    vec3 sunCol = inputs.SunColor;

    // The detailed surface reflects and weights Fresnel with its filtered
    // shading normal; the analytic surface keeps the wave normal so unfiltered
    // ripples cannot alias the reflection.
    vec3 Nreflect = detailedSurface ? N : Nmacro;
    float ndv = max(dot(Nreflect, V), 0.0);

    float waveHeight = inputs.WaveHeight;
    float crestMask = clamp(0.4 + waveHeight * 0.7, 0.0, 1.0); // raised crests

    // Diffuse scatter: the grazing tint to the up-look tint by |view.y|, the shadow tint in shadow,
    // and the shallow tint as the bed comes near.
    float viewUp = abs(V.y);
    vec3 scatter = mix(inputs.Look.Grazing.rgb, inputs.Look.Diffuse.rgb, viewUp);
    // The engine's sun shadow darkens the scatter. The bias takes the wave normal, so the ripples
    // cannot make the shadow jitter. The receiver is relative to the render origin, the frame of the cascades.
    float shadow = 1.0;
    float sceneShadow = 1.0;
    float cloudShadow = 1.0;
#ifdef HAS_SHADOWS
    shadow = GE_SampleShadow(sIn.positionRelWS, Nmacro, sIn.linearDepth, sunDir, gl_FragCoord.xy);
    sceneShadow = ge_lastSceneShadowResult;
    cloudShadow = ge_lastCloudShadow;
#endif
    // Accumulated water shadows darken the shallow tint too; the engine shadow
    // alone darkens the deep scatter before the shallow mix.
    bool accumulatedShadows = inputs.AccumulatedShadowAvailable;
    if (!accumulatedShadows)
        scatter = mix(inputs.Look.Shadow.rgb, scatter, shadow);
    // The water's own field holds the scene's shadow alone; the clouds shade it in either case.
    shadow = WaterAccumulatedShadow(inputs.WorldXZ, sceneShadow) * cloudShadow;
    // Without a bed depth (1e6) the shallow factor is 0 and the scatter stays deep.
    float seabedDepth = inputs.BedDepth;
    float shallow = pow(1.0 - clamp(seabedDepth / max(inputs.SubsurfaceDepth.x, 1e-3), 0.0, 1.0),
                        inputs.SubsurfaceDepth.y);
    scatter = mix(scatter, inputs.Look.Shallow.rgb, shallow);
    if (accumulatedShadows)
        scatter = mix(inputs.Look.Shadow.rgb, scatter, shadow);

    // Subsurface scatter through raised crests: a base term and a lobe toward the sun, gated by
    // 1 - |view.y|^2. The weights use the crest height and the view only, so the ripples cannot alias it.
    float v = viewUp;
    // V points from the surface to the camera and sunlight travels along -sunDir: the lobe peaks
    // when the view looks into the incoming light.
    float sunLobe = pow(max(dot(-sunDir, V), 0.0), inputs.SubsurfaceLobe.z);
    float fold = crestMask;
    // Use the sun's HUE, not its raw intensity, so a bright light doesn't wash out.
    vec3 sunTint = sunCol / max(max(sunCol.r, sunCol.g), max(sunCol.b, 1e-3));
    // The sky ambient lights the water body and the base share of the light through the crests alike; the share
    // toward the sun takes the sun's direct light under the water's shadow.
    vec3 skyAmbient = WaterApplyIblAmbient(inputs.FallbackAmbient, sIn.positionWS, NmacroTop);
    vec3 sss = WaterCrestSubsurface(inputs.Look.Subsurface.rgb, sunTint, inputs.SubsurfaceLobe.x,
                                    inputs.SubsurfaceLobe.y, sunLobe, skyAmbient, sunCol, shadow)
             * subsurfaceStrength * (1.0 - v * v) * fold;

    // IOR-driven Schlick Fresnel: base reflectance from the air/water boundary.
    float iorRatio = (iorAir - iorWater) / (iorAir + iorWater);
    float R0 = iorRatio * iorRatio;
    float fresnel = WaterFresnel(ndv, R0, inputs.Look.Bubbles.w);

    // The water body: the deep colour and the scatter lit by the sky ambient, plus the subsurface term.
    // The body is radiance and leaves through o.emissive. It never goes into o.baseColor: the lighting
    // would multiply it by the sun's diffuse and turn it white. Only reflectances (foam, paint) go there.
    vec3 col = (inputs.Look.Deep.rgb + scatter) * skyAmbient;
    vec3 waterBody = col + sss;

    // --- Reflected environment: the environment, or the procedural sky dome where no source has content ---
    // Seen from above, a reflected ray under the rest level meets the sea again: the sky part reads the ray mirrored
    // above the level at the second bounce's Fresnel, and the sea body takes the rest. Near the level both join over
    // the lobe's width of the authored roughness (environment_horizon.glsl); the environment term joins at its own.
    vec3 R = reflect(-V, Nreflect);
    float topside = 1.0 - underBelow;
    float horizonHalfWidth = GE_EnvironmentLobeHalfWidth(inputs.Look.Surface.z);
    vec3 Rsky = normalize(GE_HorizonJoinedDirection(R, vec3(0.0, topside, 0.0), horizonHalfWidth));
    // The second bounce's up: min(R.y, 0) joined the same way.
    float secondBounceUp = 0.5 * (R.y - GE_HorizonJoinedUp(R.y, horizonHalfWidth));
    float skyVisibility = mix(1.0, WaterSecondBounceFresnel(secondBounceUp, R0, inputs.Look.Bubbles.w), topside);
    // Reflected sky steered relative to the sun: blend SkyBase toward AwayFromSun
    // by the away-from-sun weight, then toward TowardsSun by towards^Directionality.
    float sunUp = max(dot(Rsky, sunDir), 0.0);
    float away = clamp(1.0 - sunUp, 0.0, 1.0);
    float towards = pow(sunUp, max(inputs.SkyDirectionality, 1e-3));
    vec3 proceduralSky = mix(mix(inputs.SkyBase, inputs.SkyAwayFromSun, away), inputs.SkyTowardsSun, towards);
    float environmentShare = WaterEnvironmentReflectionShare();

    // Planar reflection: the capture's radiance per unit of reflection weight and its coverage over the
    // reflected environment. Weight 0 (no capture): the reflection is the environment term and the sky.
    float planarWeight = 0.0;
    vec3 planarRadiance =
        WaterPlanarReflection(sIn.screenUV, Nmacro, sIn.positionRelWS.y - ge_cameraPosRel.y, planarWeight);
    // Per unit of reflection weight: the share the environment term evaluates, and the reflected
    // radiance this surface emits itself (the planar capture and the procedural sky).
    float environmentReflection = 0.0;
    vec4 reflectionEmission = WaterEmittedReflection(planarRadiance, planarWeight, proceduralSky, environmentShare,
                                                     skyVisibility, waterBody, environmentReflection);
    vec3 emittedSky = reflectionEmission.rgb;
    float emittedSkyWeight = reflectionEmission.a;

    // Paint is a reflectance and leaves through o.baseColor; here its coverage only hides the body.
    vec4 albedoPaint = inputs.Paint;
    waterBody *= (1.0 - albedoPaint.a);

    // Refraction: the grab behind the surface, bent by the wave normal, fades to the body by the
    // per-channel depth fog over the view ray's path through the water. Without a grab, the body only.
    vec3 body = waterBody;
    float refractionClarity = 0.0;
    if (inputs.RefractionAvailable)
    {
        vec2 screenUV = sIn.screenUV;
        // Distort the grab UV by the surface normal's horizontal component.
        vec2 grabUV = clamp(screenUV + Nmacro.xz * inputs.Look.Fog.a * 0.05,
                            vec2(0.0), vec2(1.0));

        // The path length through the water (reverse-Z). A grab texel in front of the surface is a
        // foreground object: the undistorted UV is used there, so the object does not bleed across the edge.
        float sceneRaw = texelFetch(ge_sceneDepth, GE_ScreenTexel(grabUV), 0).r;
        float fragEye  = GE_EyeDepthFromRaw(gl_FragCoord.z, screenUV);
        float sceneEye = GE_EyeDepthFromRaw(sceneRaw, grabUV);
        if (sceneEye < fragEye)
        {
            sceneRaw = texelFetch(ge_sceneDepth, GE_ScreenTexel(screenUV), 0).r;
            sceneEye = GE_EyeDepthFromRaw(sceneRaw, screenUV);
            grabUV = screenUV;
        }
        float waterDist = max(sceneEye - fragEye, 0.0);

        // Per-channel extinction: alpha rises with depth so the water body takes over.
        vec3 fogAlpha = WaterDepthFogAlpha(inputs.Look.Fog.rgb, waterDist, inputs.DepthFogFalloff);
        fogAlpha *= WaterShallowFogScale(waterDist, underBelow, inputs.ShallowClarity.x, inputs.ShallowClarity.y);
        // Seen from above, the background has no bed: fully deep water. Its eye depth is the far plane's,
        // which past the far plane is not behind the surface.
        if (underBelow == 0.0 && IsBackgroundDepth(sceneRaw))
            fogAlpha = vec3(1.0);
        // The grab is scene colour, stored at the pre-exposure P; the water shades in absolute
        // units and the adapter stores its output at P.
        vec3 sceneColour = WaterSampleRefraction(grabUV, sceneRaw) / GE_PreExposure();
#ifdef GE_FORWARD_FOG
        // The grab holds the bed fogged at its own distance; that fog comes off here, and the adapter
        // fogs the water colour once at the surface's distance. The sky (raw depth 0) reads as deep water.
        if (underBelow == 0.0 && sceneRaw > 0.0)
            sceneColour = GE_RemoveForwardFog(sceneColour, GE_RelativePositionFromRaw(sceneRaw, grabUV),
                                              grabUV);
#endif
        // Underwater caustics: refracted-sunlight focusing modulates whatever the
        // water refracts, before the depth fog blends it toward the water body.
        // Driven by the path length to the bed (waterDist) for the focal blur.
        vec3 throughCaustics = WaterCaustics(inputs.WorldXZ, waterDist, sunDir);
        throughCaustics = WaterTintPositiveHighlights(
            throughCaustics, mix(sunTint, inputs.Look.Shallow.rgb, 0.45));
        sceneColour *= throughCaustics;
        body = mix(sceneColour, waterBody, clamp(fogAlpha, 0.0, 1.0));
        float causticVisibility = (1.0 - max(max(fogAlpha.r, fogAlpha.g), fogAlpha.b))
                                * (1.0 - underBelow);
        refractionClarity = causticVisibility;
        // Leave caustics single-pass: re-multiplying after fog turns bright shallow
        // highlights on pale beds into flat gray-white plates.
    }

    // Seen from below, the surface is a mirror at grazing angles and clear at near-normal angles.
    float reflectionWeight = clamp(fresnel * inputs.Look.Surface.w * reflectionStrength, 0.0, 1.0);
    if (underBelow > 0.0 && inputs.UndersideMirror > 0.0)
    {
        float undersideMirror = smoothstep(0.72, 0.18, ndv) * reflectionStrength * inputs.UndersideMirror;
        reflectionWeight = max(reflectionWeight, clamp(undersideMirror, 0.0, 1.0) * underBelow);
    }
    float shallowReflectionTarget =
        mix(1.0, 0.28, clamp(inputs.ShallowReflectionSuppression, 0.0, 1.0));
    reflectionWeight *= mix(1.0, shallowReflectionTarget, clamp(refractionClarity, 0.0, 1.0));

    // The body takes the reflection this surface emits; the environment's share goes out below for
    // the adapter's environment term.
    body = body * (1.0 - reflectionWeight) + emittedSky * reflectionWeight;

    // Foam coverage: the wave foam, the shore band, the intersection line and the steepest crests.
    // A bubble pattern cuts into the coverage.
    float waveFoam = inputs.WaveFoam;
    float shoreFoam = inputs.SimShoreFoam;
    float foamFresh = inputs.FoamFreshness;
    float foamDepositDebug = inputs.FoamDeposit;
    float breaking = waveFoam;
    float crest = clamp(1.0 - macroN.y, 0.0, 1.0);
    // Shoreline foam: a band of whitecaps where the water thins to the bed, beside
    // the shore foam a simulation deposits. Zero with no bed depth (1e6).
    float shoreline = max(shoreFoam, smoothstep(inputs.ShorelineFoam.x, 0.0, seabedDepth) * inputs.ShorelineFoam.y);
    // WGSL can treat the foam switch as non-uniform. Native shaders can skip the whole calculation.
#if defined(GE_COMPAT_PROFILE)
    float intersection = WaterIntersectionFoam(sIn, inputs, patterns, inputs.IntersectionFoam.y > 0.0);
#else
    float intersection = 0.0;
    if (inputs.IntersectionFoam.y > 0.0)
        intersection = WaterIntersectionFoam(sIn, inputs, patterns, true);
#endif
    float steepCrest = smoothstep(0.74, 0.98, crest) * smoothstep(0.0, 0.6, waveHeight);
    float coverage = max(max(max(breaking, shoreline), intersection), steepCrest) * inputs.Look.FoamDetail.x;
    if (inputs.FoamDebugMode != 0u)
    {
        float dbg = 0.0;
        vec3 dbgColor = vec3(0.0);
        if (inputs.FoamDebugMode == 1u)
            dbg = clamp(max(waveFoam, shoreFoam), 0.0, 1.0);
        else if (inputs.FoamDebugMode == 2u)
            dbg = waveFoam;
        else if (inputs.FoamDebugMode == 3u)
            dbg = clamp(max(shoreline, intersection), 0.0, 1.0);
        else if (inputs.FoamDebugMode == 4u)
            dbg = foamFresh;
        else if (inputs.FoamDebugMode == 6u)
            dbgColor = vec3(clamp(seabedDepth / 50.0, 0.0, 1.0));
        else if (inputs.FoamDebugMode == 7u)
            dbgColor = mix(vec3(0.02, 0.08, 0.22), vec3(0.2, 0.95, 0.75), shallow);
        else if (inputs.FoamDebugMode == 8u)
        {
            bool invalid = !inputs.BedDepthAvailable || (seabedDepth > 59000.0);
            dbgColor = invalid ? vec3(1.0, 0.08, 0.0) : vec3(0.05, 0.85, 0.22);
        }
        else
            dbg = foamDepositDebug;
        if (inputs.FoamDebugMode < 6u || inputs.FoamDebugMode > 8u)
            dbgColor = vec3(dbg);

        o.baseColor = dbgColor;
        o.geometricNormalWS = NmacroTop;
        o.normalWS = NmacroTop;
        o.metallic = 0.0;
        o.roughness = 0.6;
        o.opacity = 1.0;
        o.ao = 1.0;
        o.emissive = dbgColor;
        return o;
    }
    // The pattern is read at the rest XZ where the foam was deposited, so whitecaps stay on the wave.
    // foam = smoothstep(1 - coverage, 1 - coverage + feather, pattern): the edges dissolve into bubbles.
    float blackPoint = clamp(1.0 - coverage, 0.0, 1.0);
    float foamTex;
    float foam;
    vec3 foamCol;
    vec3 foamNormal = NmacroTop;
    foamTex = patterns.Coverage;
    if (texturedFoam)
    {
        float foamTile = max(foamScale, 0.01) / 1.25;
        float feather = mix(max(foamFeather, 0.001) * 1.35,
                            max(foamFeather, 0.001) * 0.65, foamFresh);
        // Antialias the dissolve so thin bubble rims survive subpixel footprints.
        feather = max(feather, fwidth(foamTex));
        foam = smoothstep(blackPoint, blackPoint + feather, foamTex);
        foam *= clamp(coverage * 8.0, 0.0, 1.0);
        // Brightness follows how far the pattern clears the threshold, so a
        // whitecap is densest in its core and thins to grey lace at its rim.
        float foamDensity = smoothstep(blackPoint, 1.0, foamTex);
        foamCol = inputs.Look.Foam.rgb * mix(0.82, 1.0, foamFresh) * mix(0.72, 1.0, foamDensity);

        // The pattern's world gradient from its screen derivatives, with no extra sample. An edge-on
        // projection (determinant near 0) gets no relief.
        vec2 px = dFdx(foamSampleXZ), py = dFdy(foamSampleXZ);
        vec2 df = vec2(dFdx(foamTex), dFdy(foamTex));
        float determinant = px.x * py.y - px.y * py.x;
        if (abs(determinant) > 1.0e-10)
        {
            vec2 slope = vec2(df.x * py.y - df.y * px.y,
                              df.y * px.x - df.x * py.x) / determinant;
            slope = clamp(slope * foamTile * 0.05, vec2(-1.0), vec2(1.0));
            // Relief fades with distance and with thin coverage: sparse foam is a
            // film of bubbles, not a crumpled sheet.
            float reliefFade = (1.0 - smoothstep(0.02, 0.15, surfaceFootprint / foamTile)) *
                               smoothstep(0.0, 0.6, coverage);
            foamNormal = normalize(NmacroTop - vec3(slope.x, 0.0, slope.y) *
                                   inputs.Look.FoamDetail.w * reliefFade);
        }
    }
    else
    {
        float feather = mix(max(foamFeather, 0.001) * 1.35,
                            max(foamFeather, 0.001) * 0.65,
                            foamFresh);
        foam = smoothstep(blackPoint, blackPoint + feather, foamTex);
        foamCol = inputs.Look.Foam.rgb * (0.70 + 0.35 * foamTex);
        foamCol *= mix(0.82, 1.12, foamFresh);
    }
    // baseColor is reflectance only: foam and paint. The water's own upwelling is in the body.
    vec3 paintAlbedo = albedoPaint.rgb * albedoPaint.a;
    vec3 baseColor = mix(paintAlbedo, foamCol, foam);

    // The bubble underlayer (after Crest's BubbleFoamTexture): a faint tint below the whitecaps that
    // scrolls with the wind and bends with the world-locked normal, so it does not slide with the camera.
    float albedoCoverage;
    if (texturedFoam)
    {
        float bubbleLayer = patterns.Bubbles * clamp(coverage, 0.0, 1.0) * (1.0 - foam) * inputs.Look.Bubbles.x;
        // Submerged bubbles receive water's ambient illumination and absorption tint;
        // they do not acquire the dry foam's direct surface specular lobe.
        vec3 bubbleTint = mix(inputs.Look.Foam.rgb, inputs.Look.Shallow.rgb, 0.35);
        body = mix(body, bubbleTint * WaterApplyIblAmbient(vec3(0.12), sIn.positionWS, NmacroTop), bubbleLayer);
        albedoCoverage = clamp(max(foam, albedoPaint.a), 0.0, 1.0);
    }
    else
    {
        float bubbleLayer = patterns.Bubbles * clamp(coverage, 0.0, 1.0) * (1.0 - foam);
        baseColor = mix(baseColor, inputs.Look.Foam.rgb * 0.55, bubbleLayer * 0.35);
        // How much reflectance now covers this fragment: the radiometric body is
        // occluded underneath it.
        albedoCoverage = clamp(max(foam, max(albedoPaint.a, bubbleLayer * 0.35)), 0.0, 1.0);
    }
    o.baseColor = baseColor;
    // The topside normal: the adapter flips it for back faces. With a detail normal it carries the
    // ripples, bent by the foam relief where a foam texture drives it.
    o.geometricNormalWS = NmacroTop;
    o.normalWS  = detailedSurface ? normalize(mix(Ntop, foamNormal, foam)) : NmacroTop;
    o.metallic  = 0.0;
    o.roughness = clamp(mix(inputs.Look.Surface.z, texturedFoam ? inputs.Look.Bubbles.z : 0.5, foam), 0.0, 1.0);
    o.opacity   = 1.0;
    o.ao        = 1.0;
    // The standard environment lobe covers only foam and paint. The open water publishes its own
    // reflection weight and emitted reflection, so the environment term and SSR replace all of it.
    o.environmentSpecularCoverage = albedoCoverage;
    float openWater = 1.0 - albedoCoverage;
    o.environmentReflectionWeight = vec3(reflectionWeight * environmentReflection * openWater);
    o.emittedReflection = vec4(emittedSky, emittedSkyWeight) * (reflectionWeight * openWater);
    // The environment term reads a ray under the rest level mirrored above it, as the sky part above does.
    o.environmentHorizonUp = vec3(0.0, topside, 0.0);
    // The lights reflect through the adapter's standard lobe at the air/water F0 (0.02 at the defaults).
    // A boundary reflects the same from either side, so the ratio is the larger index over the smaller.
    o.specularIor = max(iorWater, iorAir) / max(min(iorWater, iorAir), 1.0);

    // The complete radiometric water body (ambient-lit scatter + subsurface +
    // refraction + Fresnel sky/planar reflection), occluded where foam/paint
    // reflectance covers the surface. The sun is not in it: the standard lobe reflects it.
    o.emissive = body * (1.0 - albedoCoverage);

    // Seen from below, the underside glows with the sky's light through the shallow tint. N points down here, so
    // window is 0 while the sun is above the horizon. The sun gives its hue only: its intensity would turn it white.
    if (underBelow > 0.0)
    {
        float window = pow(max(dot(N, sunDir), 0.0), 3.0);
        vec3 underGlow = WaterUndersideGlow(inputs.Look.Shallow.rgb, sunTint, window, skyAmbient);
        o.emissive += underGlow * subsurfaceStrength * (1.0 - albedoCoverage);
    }
    o.subsurfaceColor = inputs.Look.Shallow.rgb;
    o.thickness = clamp(0.3 + waveHeight * 0.5, 0.0, 1.0);

    return o;
}

#endif // GE_WATER_SHADING_GLSL
