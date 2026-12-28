// The sea's EvaluateSurface: it cuts the clip holes, resolves the water-body materials, gathers the
// sea's inputs and defines the hooks over its own textures, then shades through Water/water_shading.glsl.

#include "Ocean/ocean_common.glsl"
#include "Water/water_shading.glsl"
#include "Ocean/ocean_surface_material.glsl"
#include "Includes/masked_bilinear.glsl"
#include "Includes/quad_any.glsl"

// Requires: Includes/surface_io.glsl (included by the adapter)

// Keep refraction's color footprint on the same depth surface. Ordinary bilinear
// filtering pulls bright sky across an object edge even when the depth lookup
// selects that object, leaving a pale contour after shallow-water extinction.
// Used when the MSAA grab kept only the samples on the resolved depth surface.
vec3 OceanRefractionColor(vec2 uv, float referenceDepth)
{
#if defined(GE_COMPAT_PROFILE)
    // The compatibility profile has no scene-color grab.
    return vec3(0.0);
#else
    ivec2 extent = textureSize(uOceanSceneColor, 0);
    vec2 at = uv * vec2(extent) - 0.5;
    ivec2 base = ivec2(floor(at));
    vec2 blend = fract(at);
    float tolerance = max(referenceDepth * 0.005, 1e-6);
    vec4 keep = vec4(0.0);
    for (int tap = 0; tap < 4; ++tap)
    {
        ivec2 texel = clamp(base + ivec2(tap & 1, tap >> 1), ivec2(0), extent - 1);
        float depth = texelFetch(ge_sceneDepth, GE_ScreenTexel((vec2(texel) + 0.5) / vec2(extent)), 0).r;
        keep[tap] = step(abs(depth - referenceDepth), tolerance);
    }
    vec4 weights = GE_MaskedBilinearWeights(blend, keep);
    vec3 color = vec3(0.0);
    for (int tap = 0; tap < 4; ++tap)
        color += texelFetch(uOceanSceneColor, clamp(base + ivec2(tap & 1, tap >> 1), ivec2(0), extent - 1), 0).rgb *
                 weights[tap];
    return color;
#endif
}

#if !defined(GE_COMPAT_PROFILE)
// 1 when the main view sees water at all four screen pixels around `screenUV` (a capture texel's center in the
// jittered raster), else 0. The gather is sized by the depth target, as the ge_sceneDepth binding requires.
float OceanCaptureTexelOverWater(vec2 screenUV, OceanRayTerms terms, float waterHeightOverEye)
{
    vec2 depthSize = vec2(textureSize(ge_sceneDepth, 0));
    vec4 rawDepth = textureGather(ge_sceneDepth, OceanDepthGatherUV(screenUV, depthSize), 0);
    return OceanScreenPixelsOverWater(screenUV, depthSize, rawDepth, terms, waterHeightOverEye);
}

// The planar capture at a capture UV, without the capture texels that cover land: they hold the scene behind the
// shore. The plain bilinear sample where all four lie over water; vec4(0) where none does. `jitterUV` is this
// frame's TAA jitter in screen UV: the scene depth has it, the capture does not.
vec4 OceanSamplePlanarReflection(vec2 reflUV, float waterHeightOverEye, vec2 jitterUV)
{
    ivec2 extent = textureSize(uOceanReflection, 0);
    vec2 at = reflUV * vec2(extent) - 0.5;
    ivec2 base = ivec2(floor(at));
    OceanRayTerms terms = OceanMakeRayTerms(ge_invProj, (ge_viewRel * vec4(0.0, 1.0, 0.0, 0.0)).xyz);
    vec4 keep = vec4(0.0);
    for (int tap = 0; tap < 4; ++tap)
    {
        vec2 captureUV = (vec2(clamp(base + ivec2(tap & 1, tap >> 1), ivec2(0), extent - 1)) + 0.5) / vec2(extent);
        // The capture renders with a flipped viewport: its V is the screen's 1 - V.
        keep[tap] = OceanCaptureTexelOverWater(vec2(captureUV.x, 1.0 - captureUV.y) + jitterUV, terms,
                                               waterHeightOverEye);
    }
    if (all(greaterThan(keep, vec4(0.0))))
        return texture(uOceanReflection, reflUV);
    vec4 weights = GE_MaskedBilinearWeights(at - vec2(base), keep);
    vec4 planar = vec4(0.0);
    for (int tap = 0; tap < 4; ++tap)
        planar += texelFetch(uOceanReflection, clamp(base + ivec2(tap & 1, tap >> 1), ivec2(0), extent - 1), 0) *
                  weights[tap];
    return planar;
}
#endif // GE_COMPAT_PROFILE

#if !defined(GE_COMPAT_PROFILE)
layout(set = 2, binding = 28) uniform sampler2DArray uOceanShadows;
layout(std430, set = 2, binding = 29) readonly buffer OceanShadowInfo
{
    vec4 oceanShadowTiles[7];
    uvec4 oceanShadowMeta;
    vec4 oceanShadowChannels;
};
#endif
bool OceanAccumulatedShadowAvailable()
{
#if defined(GE_COMPAT_PROFILE)
    return false;
#else
    return oceanShadowChannels.z >= 0.5;
#endif
}
vec2 OceanAccumulatedShadow(vec2 xz, float fallback)
{
#if !defined(GE_COMPAT_PROFILE)
    if (!OceanAccumulatedShadowAvailable())
        return vec2(fallback);
    for (uint lod = 0u; lod < min(oceanShadowMeta.x, 7u); ++lod)
    {
        vec4 tile = oceanShadowTiles[lod];
        vec2 uv = (xz - tile.xy) / (tile.z * float(textureSize(uOceanShadows, 0).x));
        if (all(greaterThan(uv, vec2(0.01))) && all(lessThan(uv, vec2(0.99))))
        {
            vec2 lit = texture(uOceanShadows, vec3(uv, lod)).rg;
            if (lod + 1u < oceanShadowMeta.x)
            {
                vec4 coarseTile = oceanShadowTiles[lod + 1u];
                vec2 coarseUV = (xz - coarseTile.xy) / (coarseTile.z * float(textureSize(uOceanShadows, 0).x));
                vec2 coarse = texture(uOceanShadows, vec3(coarseUV, lod + 1u)).rg;
                float edge = min(min(uv.x, uv.y), min(1.0 - uv.x, 1.0 - uv.y));
                lit = mix(coarse, lit, smoothstep(0.01, 0.1, edge));
            }
            return clamp(1.0 - (1.0 - lit) * oceanShadowChannels.xy, 0.0, 1.0);
        }
    }
#endif
    return vec2(fallback);
}

// Foam bubble value at a pre-scaled UV: the water-body material's foam texture (red
// channel), else the ocean's, else the procedural foam of the shared shading. Every
// foam read of the shading (dissolve, tint, bubble underlayer) takes it.
float OceanFoamBubble(vec2 p, WaterFoamOffset offset, float time)
{
#if !defined(GE_COMPAT_PROFILE)
    if (oceanHasMaterial)
    {
        if (oceanFoamTexture != 0xffffffffu)
            return texture(GE_BTEX(oceanFoamTexture, GE_TS_REPEAT), p + offset.Texture).r;
        return WaterProceduralFoam(p, offset, time);
    }
    if (uFoamTextureAvailable != 0u)
        return texture(uOceanFoamBubble, p + offset.Texture).r;
#endif
    return WaterProceduralFoam(p, offset, time);
}

// True when this fragment's foam comes from an assigned texture: the water-body
// material's, else the ocean's. The textured foam path (flow-advected pattern,
// lace tone, relief, submerged bubbles) is tuned for a texture; without one the
// procedural foam keeps its own path whatever the detail normal does.
bool OceanFoamTextureAssigned()
{
#if !defined(GE_COMPAT_PROFILE)
    if (oceanHasMaterial)
        return oceanFoamTexture != 0xffffffffu;
    return uFoamTextureAvailable != 0u;
#else
    return false;
#endif
}

// --- The sea's hooks of the water shading ---

vec3 WaterSampleRefraction(vec2 screenUV, float referenceDepth)
{
#if defined(GE_COMPAT_PROFILE)
    return vec3(0.0);
#else
    return uRefractionFlags.y != 0u ? OceanRefractionColor(screenUV, referenceDepth)
                                    : texture(uOceanSceneColor, screenUV).rgb;
#endif
}

float WaterFoamPattern(vec2 p, WaterFoamOffset offset, float time)
{
    return OceanFoamBubble(p, offset, time);
}

// The pattern frame hooks: the view's frame reads the view's parameters; another frame is the index of a water
// material with scales of its own, which reads the pattern frame of its record.
WaterFoamOffset WaterFoamPatternOffset(uint read)
{
    // A textured read (4, 5) takes the cells of the untextured read of its layer (2, 3).
    uint cellRead = read < kWaterFoamCoverageTextured ? read : read - 2u;
    WaterFoamOffset offset;
#if !defined(GE_COMPAT_PROFILE)
    if (waterPatternFrame != kWaterViewPatternFrame)
    {
        offset.Texture = oceanMaterials[waterPatternFrame].patternFrame.foamTextureOffset[read];
        offset.Macro = oceanMaterials[waterPatternFrame].patternFrame.foamCellOffset[2u * cellRead];
        offset.Micro = oceanMaterials[waterPatternFrame].patternFrame.foamCellOffset[2u * cellRead + 1u];
        return offset;
    }
#endif
    offset.Texture = uFoamTextureOffset[read];
    offset.Macro = uFoamCellOffset[2u * cellRead];
    offset.Micro = uFoamCellOffset[2u * cellRead + 1u];
    return offset;
}

vec2 WaterDetailNormalOffset(int level)
{
    int tileLevel = clamp(level, 0, GE_OCEAN_DETAIL_NORMAL_LEVELS - 1);
#if !defined(GE_COMPAT_PROFILE)
    if (waterPatternFrame != kWaterViewPatternFrame)
        return oceanMaterials[waterPatternFrame].patternFrame.detailNormalOffset[tileLevel];
#endif
    return uDetailNormalOffset[tileLevel];
}

vec3 WaterRipplePatternPhase(vec3 viewPhase)
{
#if !defined(GE_COMPAT_PROFILE)
    if (waterPatternFrame != kWaterViewPatternFrame)
        return oceanMaterials[waterPatternFrame].patternFrame.ripplePhase.xyz;
#endif
    return viewPhase;
}

vec2 WaterDetailNormalSample(vec2 uv, vec2 dx, vec2 dy)
{
    return OceanMaterialNormalSample(uv, dx, dy);
}

vec3 WaterPlanarReflection(vec2 screenUV, vec3 macroNormal, float waterHeightOverEye, out float weight)
{
    weight = 0.0;
#if defined(GE_COMPAT_PROFILE)
    return vec3(0.0);
#else
    if (uPlanarReflectionAvailable == 0u)
        return vec3(0.0);
    // The capture has no TAA jitter and a flipped viewport: this fragment's ray is at its screen UV less the
    // jitter, with V flipped. The normal's horizontal part bends the lookup, so ripples bend the reflection.
    vec2 jitterUV = OceanJitterScreenOffset(ge_taaJitter.xy);
    vec2 rayUV = OceanUnjitteredScreenUV(screenUV, ge_taaJitter.xy);
    vec2 reflBase = vec2(rayUV.x, 1.0 - rayUV.y);
    vec2 reflUV = clamp(reflBase + macroNormal.xz * 0.05, vec2(0.0), vec2(1.0));
    vec4 planar = OceanSamplePlanarReflection(reflUV, waterHeightOverEye, jitterUV);
    // Strength <= 1 blends the reflected environment toward the capture by its coverage.
    // Strength > 1 brightens the captured objects (up to 3 times), and the environment does
    // not show through them.
    return OceanPlanarReflectionRadiance(planar, uPlanarReflectionStrength, weight);
#endif
}

vec3 WaterCaustics(vec2 worldXZ, float pathLength, vec3 sunDirection)
{
    return OceanCaustics(worldXZ, pathLength, sunDirection);
}

float WaterAccumulatedShadow(vec2 worldXZ, float engineShadow)
{
    return OceanAccumulatedShadow(worldXZ, engineShadow).y;
}

#if defined(GE_USER_OCEAN_CLIP)
// The clipped program (OceanSurfaceProgram::Clipped): per-fragment clip state read by adapter_forward.glsl after all
// derivatives, lighting and IBL. The open program holds no kill, so the depth test runs before its fragments.
bool oceanFragmentClipped = false;
#define GE_SURFACE_DISCARD oceanFragmentClipped
#endif

SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
#if defined(GE_USER_OCEAN_CLIP)
    // Clip cascade: flag clipped fragments for adapter discard after shading, lighting and IBL
    // so surviving lanes in a 2x2 quad keep valid derivatives. Skip ocean shading when all four
    // lanes of the quad are clipped.
    oceanFragmentClipped = OceanSampleClip(sIn.uv0) > 0.5;
#if !defined(GE_COMPAT_PROFILE)
    if (uClipAvailable != 0u)
    {
        if (!GE_QuadAny(!oceanFragmentClipped))
            return DefaultSurfaceOutput();
    }
    else if (oceanFragmentClipped)
    {
        return DefaultSurfaceOutput();
    }
#else
    if (oceanFragmentClipped)
        return DefaultSurfaceOutput();
#endif
#endif

    OceanResolveSurfaceMaterial(sIn.uv0, uMaterialEdgePhase);
    float surfaceFootprint = WaterSurfaceFootprint(sIn);

    // macroN = the wave normal that drives foam, depth tint, screen-space lookups,
    // shadows, and depth lookups.
    vec3 macroN;
    float fftFoam = 0.0;
    if (uFFTCascadeCount > 0u)
    {
        // Per-pixel macro normal from the FFT HEIGHT gradient, so shading stays
        // smooth no matter how coarse the camera-following grid is (the grid only
        // carries the silhouette; the normal carries the detail). Height is
        // single-valued, so its slope normal is always well-defined — unlike a
        // full-displacement cross product, which degenerates where the choppy
        // horizontal displacement folds the surface (those folds become foam).
        vec2 worldXZ = sIn.uv0;
        // Avoid using dFdx/dFdy(worldXZ) for FFT band selection here. On the
        // camera-following ocean mesh those derivatives are constant per triangle,
        // so the selected bands change in visible diagonal steps. Use a
        // continuous view-space footprint instead, similar in spirit to Crest's
        // smooth LOD alpha: distance and grazing angle decide which wavelengths a
        // pixel can resolve, independent of the triangle edge layout.
        float minWaveSize = max(0.5, surfaceFootprint * 2.0);
        float e = clamp(minWaveSize * 0.5, 0.5, 4.0);
        vec3 dL = OceanShapeDisplacementFiltered(worldXZ - vec2(e, 0.0), minWaveSize);
        vec3 dR = OceanShapeDisplacementFiltered(worldXZ + vec2(e, 0.0), minWaveSize);
        vec3 dD = OceanShapeDisplacementFiltered(worldXZ - vec2(0.0, e), minWaveSize);
        vec3 dU = OceanShapeDisplacementFiltered(worldXZ + vec2(0.0, e), minWaveSize);
        macroN = normalize(vec3(dL.y - dR.y, 2.0 * e, dD.y - dU.y));

        // Foam from the horizontal-displacement Jacobian (the reference). Where the
        // choppy displacement folds the surface (J < ~0), waves are pinching /
        // breaking — that is where whitecaps form. Threshold kept conservative so
        // foam accents breaking crests rather than blanketing the surface.
        float inv2e = 1.0 / (2.0 * e);
        float dDxdx = (dR.x - dL.x) * inv2e;
        float dDzdz = (dU.z - dD.z) * inv2e;
        float dDxdz = (dU.x - dD.x) * inv2e;
        float dDzdx = (dR.z - dL.z) * inv2e;
        float jacobian = (1.0 + dDxdx) * (1.0 + dDzdz) - dDxdz * dDzdx;
        fftFoam = smoothstep(uWaveFoamCoverage, -0.15, jacobian);
        fftFoam *= fftFoam;
    }
    else
    {
        macroN = normalize(sIn.normalWS);
    }

    // Dynamic (interactive) wave normal fold: tilt the macro normal by the slope
    // of the simulated ripple height so the interactive ripples shade correctly
    // (the vertex stage already added their displacement). Central difference of
    // the height field; inert when the sim is inactive (returns 0 height).
    if (uDynamicWavesAvailable != 0u)
    {
        vec2 wXZ = sIn.uv0;
        float de = 0.5;
        float dynScale = OceanSampleWaveMask(wXZ).x;
        float hL = OceanSampleDynWaveHeight(wXZ - vec2(de, 0.0)) * uDynWavesAmplitude * dynScale;
        float hR = OceanSampleDynWaveHeight(wXZ + vec2(de, 0.0)) * uDynWavesAmplitude * dynScale;
        float hD = OceanSampleDynWaveHeight(wXZ - vec2(0.0, de)) * uDynWavesAmplitude * dynScale;
        float hU = OceanSampleDynWaveHeight(wXZ + vec2(0.0, de)) * uDynWavesAmplitude * dynScale;
        vec3 dynN = normalize(vec3(hL - hR, 2.0 * de, hD - hU));
        macroN = normalize(macroN + vec3(dynN.x, 0.0, dynN.z));
    }

    // Foam comes from the persistent foam simulation when it runs (foam accumulates
    // on breaking crests and trails behind waves over seconds); without it the wave
    // foam is the per-pixel FFT displacement Jacobian.
    vec4 foamData = OceanSampleFoamData(sIn.uv0);
    bool foamSimulated = uOceanCascades[GE_OCEAN_CASCADE_FOAM].Meta.x > 0u;

    WaterInputs inputs;
    inputs.Look = oceanLook;
    inputs.WorldXZ = sIn.uv0;
    inputs.SurfaceFootprint = surfaceFootprint;
    inputs.MacroNormal = macroN;
    inputs.WaveHeight = sIn.positionWS.y - uSeaLevel;
    inputs.WaveFoam = foamSimulated ? clamp(foamData.r, 0.0, 1.0) : fftFoam;
    inputs.SimShoreFoam = foamSimulated ? clamp(foamData.g, 0.0, 1.0) : 0.0;
    inputs.FoamFreshness = foamSimulated ? clamp(foamData.b, 0.0, 1.0) : 1.0;
    inputs.FoamDeposit = foamSimulated ? clamp(foamData.a, 0.0, 1.0) : fftFoam;
    // The seabed depth cascade: the sea-level-to-floor distance, a huge depth when it is inactive.
    inputs.BedDepth = OceanSampleSeabedDepth(sIn.uv0);
    inputs.BedDepthAvailable = uSeabedDepthAvailable != 0u;
    // The flow cascade: world-space velocity (m/s), zero when it is inactive.
    inputs.Flow = OceanSampleFlow(sIn.uv0);
    inputs.FlowAvailable = uFlowAvailable != 0u;
    inputs.Paint = OceanSampleAlbedo(sIn.uv0);
    inputs.SunDirection = uSunDirection.xyz;
    inputs.SunColor = uSunColor.rgb;
    inputs.SkyBase = uSkyBase.rgb;
    inputs.SkyTowardsSun = uSkyTowardsSun.rgb;
    inputs.SkyAwayFromSun = uSkyAwayFromSun.rgb;
    inputs.SkyDirectionality = uSkyDirectionality;
    inputs.FallbackAmbient = OceanSkyAmbient();
    inputs.Underwater = uUnderwater != 0u;
    inputs.RipplePhase = uDetailRipplePhase;
    inputs.PatternFrames = oceanPatternFrames;
    inputs.PatternShare = oceanPatternShare;
    inputs.PatternScales = oceanPatternScales;
    inputs.Time = uTime;
    inputs.DetailedSurface = OceanMaterialNormalAvailable() != 0u;
    inputs.FoamTextureAssigned = OceanFoamTextureAssigned();
#if defined(GE_COMPAT_PROFILE)
    inputs.RefractionAvailable = false; // the compatibility profile has no scene-color grab
#else
    inputs.RefractionAvailable = uRefractionFlags.x != 0u;
#endif
    inputs.AccumulatedShadowAvailable = OceanAccumulatedShadowAvailable();
    inputs.UndersideMirror = uPlanarReflectionAvailable != 0u ? clamp(uPlanarReflectionStrength, 0.0, 1.0) : 0.0;
    inputs.DepthFogFalloff = uDepthFogFalloff;
    inputs.ShallowClarity = vec2(uShallowClarityDistance, uShallowClarityFloor);
    inputs.ShorelineFoam = vec2(uShorelineFoamMaxDepth, uShorelineFoamStrength);
    inputs.SubsurfaceDepth = vec2(uSubSurfaceDepthMax, uSubSurfaceDepthPower);
    inputs.SubsurfaceLobe = vec3(uSubSurfaceBase, uSubSurfaceSun, uSubSurfaceSunFallOff);
    inputs.IntersectionFoam = vec2(uIntersectionFoamDepth, uIntersectionFoamStrength);
    inputs.FlowDetailScale = uFlowDetailScale;
    inputs.ShallowReflectionSuppression = uShallowRefractionReflectionSuppression;
    inputs.FoamDebugMode = uFoamDebugMode;
    // A step that moves sIn.positionWS and sIn.positionRelWS (a planet's sea placement) runs before
    // WaterSurfaceFootprint and this call.
    return WaterShade(sIn, inputs);
}
