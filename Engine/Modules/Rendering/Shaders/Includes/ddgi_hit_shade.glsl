// DDGI ray-hit shading: instance/material lookup, next-event-estimation
// (NEE) direct lighting via shadow rays against the shared TLAS, and the
// world-space sky-miss term, plus the recursive bounce fetch (the previous
// frame's probe field, gathered the same way the forward consumer gathers it).
// Shared by every DDGI trace kernel (HW ray-query,
// ddgi_trace_hw.comp; software BVH traversal, ddgi_trace_sw.comp) so hit
// shading stays as close to identical across trace backends as GLSL allows —
// only ray generation/traversal differs per kernel.
//
// Self-contained bindings (set 0, b0..b4 — DDGI's trace kernel owns its own
// small descriptor set, entirely separate from the forward pass's set 0/1;
// see ddgi_trace_hw.comp for the rest of the set: volume params, the
// previous-frame atlas, and the ray output buffer). Reuses the SAME backing
// buffers the forward pass and clustered lighting already populate
// (MaterialParamsSSBO, LightBuffer, the IBL irradiance cube, GPUScene's
// instance buffer) — DDGI owns no separate material/light/instance table.
//
// Requires the including .comp to have already declared these extensions
// (GLSL #extension pragmas apply file-wide regardless of include order, but
// convention keeps them at the top of the top-level shader file):
//   #extension GL_EXT_ray_query : require
//   #extension GL_EXT_buffer_reference : require
//   #extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
//
// SOFTWARE-LANE SPLIT: an includer that #defines GE_DDGI_SOFTWARE_TRACE before
// including gets only the extension-free half — light array + attenuation
// curve + sky miss. The two guarded regions below need capabilities the
// software lane exists precisely to avoid: buffer_reference/int64 (the
// per-mesh vertex/index device addresses, which the software lane replaces
// with its own pooled vertex SSBO) and the accelerationStructureEXT type
// (NEE's shadow-ray parameter, which the software lane replaces with a
// BLAS/TLAS array walk). Every unguarded declaration below is shared verbatim
// by both kernels; the guarded halves have per-kernel counterparts.

#ifndef GE_DDGI_HIT_SHADE_GLSL
#define GE_DDGI_HIT_SHADE_GLSL

#include "ddgi_common.glsl"
#include "ddgi_trace_common.glsl"
// GE_EMISSION_PAPERWHITE_NITS — the emission authoring anchor. Included from
// the raster path's own header rather than restated here so the two can never
// drift; a GI lane that anchored emission anywhere else would light the scene
// in different units from the image it is supposed to match.
#include "surface_io.glsl"

const float GE_DDGI_PI = 3.14159265358979323846;

#ifndef GE_DDGI_SOFTWARE_TRACE

// Mirrors Rendering::kInstanceFlagGIEmitter (GE_DDGIInstance lives in Includes/ddgi_trace_common.glsl).
// This instance's emissive is published as a type-3 sphere-proxy light record, so per-hit emissive
// must be suppressed for it or the same energy lands in the probe field twice.
const uint GE_DDGI_INSTANCE_FLAG_GI_EMITTER = 64u;

// 6-bit GI TLAS instance mask bits (mirrored in DDGISceneService.h; new classes take spare bit 6 or 7).
const uint GE_GI_TRACE_MASK_STATIC  = 0x01u;
const uint GE_GI_TRACE_MASK_MOVER   = 0x02u;
const uint GE_GI_TRACE_MASK_SKINNED = 0x04u;
const uint GE_GI_TRACE_MASK_GLASS   = 0x08u;
const uint GE_GI_TRACE_MASK_FOLIAGE = 0x10u;
const uint GE_GI_TRACE_MASK_TERRAIN = 0x20u;

// Composite ray cull masks over the 6 GI layers; emitter-proxy shadow rays read GE_GI_RAY_MASK_OPAQUE_SHADOW (skips glass).
// Probe and classify rays trace 0xFFu; non-static hits bypass cache lookup/insertion in ddgi_trace_hw.comp.
const uint GE_GI_RAY_MASK_PROBE         = 0x39u;
const uint GE_GI_RAY_MASK_GATHER        = 0x3Fu;
const uint GE_GI_RAY_MASK_OPAQUE_SHADOW = 0x37u;

layout(std430, set = 0, binding = 0) readonly buffer DDGIInstanceBuffer
{
    GE_DDGIInstance ge_ddgiInstances[];
};

// Fetches a GPUScene instance row after rejecting terrain-tagged custom indices.
bool GE_DDGITryFetchInstance(uint instanceIdx, out GE_DDGIInstance outInst)
{
    if (GE_GIIsTerrainCustomIndex(instanceIdx))
        return false;
    outInst = ge_ddgiInstances[instanceIdx];
    return true;
}

layout(std430, set = 0, binding = 1) readonly buffer DDGIMaterialBuffer
{
    GE_DDGIMaterialData ge_ddgiMaterials[];
};
#include "material_row_index.glsl"

#endif // !GE_DDGI_SOFTWARE_TRACE

// DDGI's own light buffer of world positions (DDGIProbeFeature.cpp).
layout(std430, set = 0, binding = 2) readonly buffer DDGILightBuffer
{
    uvec4 ge_ddgiLightHeader;  // x = light count
    GE_DDGILightPacked ge_ddgiLights[];
};

layout(set = 0, binding = 3) uniform samplerCube ge_ddgiSkyIrradiance;

// Material map atlas: 64x64 mipmapped RGBA8 array texture holding baked diffuse
// (baseColor * albedo * (1 - metalness), alpha preserved) and emissive layers.
layout(set = 0, binding = 14) uniform sampler2DArray ge_ddgiMapAtlas;

// Decodes a 24-bit linear RGB8 mean diffuse stored as -float(rgb24 + 1u) in [-16777216, -1].
vec3 GE_DDGIUnpackMeanDiffuse(float encoded)
{
    return GE_DDGIDecodeMeanDiffuse(encoded);
}

// Resolves linear diffuse albedo from a baked diffuse layer (>=0), overflow mean (<-2.5), or flat factors.
vec3 GE_DDGIResolveDiffuseAlbedo(vec3 baseColorFactor, float metallicFactor, float diffuseLayer,
                                 float meanDiffusePacked, vec2 uv, float lod)
{
#ifndef GE_DDGI_SOFTWARE_TRACE
    return GE_DDGIResolveDiffuseAlbedoFromAtlas(ge_ddgiMapAtlas, baseColorFactor, metallicFactor,
                                                diffuseLayer, meanDiffusePacked, uv, lod);
#else
    if (diffuseLayer >= 0.0)
        return textureLod(ge_ddgiMapAtlas, vec3(uv, diffuseLayer), clamp(lod, 0.0, 6.0)).rgb;
    if (diffuseLayer < -2.5)
        return GE_DDGIUnpackMeanDiffuse(meanDiffusePacked);
    return GE_DDGIDiffuseAlbedo(baseColorFactor, metallicFactor);
#endif
}

// Scene-linear emitted radiance at a hit, sampling the emissive atlas layer at `lod` when bound.
// Layer -1 uses flat emissiveFactor; layer -2 (kAwaitedLayer) emits black.
vec3 GE_DDGIApplyEmissiveMapLod(vec3 emissiveFactor, float layer, vec2 uv, float lod)
{
#ifndef GE_DDGI_SOFTWARE_TRACE
    return GE_DDGIApplyEmissiveMapFromAtlas(ge_ddgiMapAtlas, emissiveFactor, layer, uv, lod);
#else
    if (layer < -1.5)
        return vec3(0.0);
    if (layer < 0.0)
        return emissiveFactor;
    return emissiveFactor * textureLod(ge_ddgiMapAtlas, vec3(uv, layer), clamp(lod, 0.0, 6.0)).rgb;
#endif
}

// GE_DDGIShapeBounce lives in Includes/ddgi_common.glsl (included above) so both
// trace lanes and the world radiance cache share the exact same hue-preserving
// gain bound (GE_DDGI_MAX_BOUNCE_ALBEDO) and luminance ceiling (radianceClamp).

#ifndef GE_DDGI_SOFTWARE_TRACE

// Per-material map lookup for the hardware lane, indexed by GPUInstance.materialIndex.
layout(std430, set = 0, binding = 15) readonly buffer DDGIMapTable
{
    GE_DDGIMaterialMapRecord ge_ddgiMapTable[];
};

layout(std430, set = 0, binding = 4) readonly buffer DDGIMeshGeometryBuffer
{
    GE_MeshGeometryDesc ge_ddgiMeshGeometry[];
};

// Evaluates direct NEE for one light index against `tlas`. Negative `intensityOverride` uses lp.dirIntensity.w.
vec3 GE_DDGIEvaluateSingleLightNEE(accelerationStructureEXT tlas, vec3 hitPosWS, vec3 hitNormalWS,
                                   vec3 albedo, uint lightIdx, float traceBiasWS, float intensityOverride)
{
    GE_DDGILightPacked lp = ge_ddgiLights[lightIdx];
    if (lp.meta.w == 0u)
        return vec3(0.0);
    uint type = lp.meta.x;  // 0=dir,1=point,2=spot,3=emitter proxy,4=area
    vec3 toLight;
    float dist = GE_DDGI_T_MAX;
    if (type == 0u)
    {
        toLight = normalize(-lp.dirIntensity.xyz);
    }
    else
    {
        vec3 delta = lp.posRange.xyz - hitPosWS;
        dist = length(delta);
        if (dist < 1e-5 || dist > lp.posRange.w)
            return vec3(0.0);
        toLight = delta / dist;
    }
    float ndotl = dot(hitNormalWS, toLight);
    if (ndotl <= 0.0)
        return vec3(0.0);
    if (type == 2u)
    {
        float cosAngle = dot(normalize(lp.dirIntensity.xyz), -toLight);
        if (cosAngle < lp.spotParams.x)
            return vec3(0.0);
    }

    vec3 origin = hitPosWS + hitNormalWS * traceBiasWS;
    float shadowT = (type == 0u) ? GE_DDGI_T_MAX : (dist - traceBiasWS * 2.0);
    if (type == 3u)
        shadowT = max(dist - lp.areaParams.y - traceBiasWS * 2.0, GE_DDGI_RAY_EPS);
    // A proxy's light passes transmissive instances (glass) untinted; other lights' rays stop there.
    uint shadowMask = (type == 3u) ? GE_GI_RAY_MASK_OPAQUE_SHADOW : 0xFFu;
    rayQueryEXT shadowRq;
    rayQueryInitializeEXT(shadowRq, tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                          shadowMask, origin, GE_DDGI_RAY_EPS, toLight, shadowT);
    while (rayQueryProceedEXT(shadowRq)) { }
    if (rayQueryGetIntersectionTypeEXT(shadowRq, true) != gl_RayQueryCommittedIntersectionNoneEXT)
        return vec3(0.0);

    float atten = (type == 0u)
        ? 1.0
        : GE_DDGILocalLightAttenuation(dist, lp.posRange.w, lp.areaParams.z, lp.areaUp.w);
    float intensity = (intensityOverride >= 0.0) ? intensityOverride : lp.dirIntensity.w;
    vec3 radiance = lp.colorAreaWidth.rgb * intensity * atten;
    return (albedo / GE_DDGI_PI) * radiance * ndotl;
}

// Fallback linear NEE direct lighting over the full light array.
vec3 GE_DDGIEvaluateDirectNEE(accelerationStructureEXT tlas, vec3 hitPosWS, vec3 hitNormalWS,
                              vec3 albedo, uint lightCount, float traceBiasWS)
{
    vec3 result = vec3(0.0);
    for (uint i = 0u; i < lightCount; ++i)
        result += GE_DDGIEvaluateSingleLightNEE(tlas, hitPosWS, hitNormalWS, albedo, i, traceBiasWS, -1.0);
    return result;
}

#endif // !GE_DDGI_SOFTWARE_TRACE

// ---------------------------------------------------------------------------
// Recursive bounce fetch — the "infinite bounce" term, shared verbatim by both
// trace kernels.
//
// Lives in THIS file rather than ddgi_common.glsl because it needs three
// bindings of its own, and this file is included by exactly the two trace
// kernels (verified: nothing else includes it), so declaring them here grows
// exactly the two descriptor layouts that need them. ddgi_common.glsl is
// included by every DDGI kernel — blend, upload, clear, classify, both glossy
// kernels and the forward consumer — and bindings there would grow six
// unrelated layouts.
//
// It is also hit shading: this is the second-and-later-bounce half of a hit
// point's outgoing radiance, the direct NEE term above being the first.
// ---------------------------------------------------------------------------

layout(set = 0, binding = 6) uniform sampler2D uPrevIrradianceAtlas;

// Depth moments (r = mean hit distance, g = mean of its square) from the SAME
// previous-frame upload as the irradiance atlas — the Chebyshev gather's input.
// b16: free in both kernels (hardware takes b0..b9 + b14/b15, software takes
// b2/b3 + b5..b14). A sampled texture, not a storage buffer, so the software
// kernel's SSBO count against the web/compat budget is unchanged.
layout(set = 0, binding = 16) uniform sampler2D uPrevDepthAtlas;

// Per-probe relocation offset (xyz) and classify active flag (w) —
// ddgi_classify.comp owns the only write. Read here for the gather's
// corner rejection, and by each kernel's main() for its own probe's offset.
layout(std430, set = 0, binding = 8) readonly buffer DDGIProbeStateRO
{
    vec4 ge_ddgiProbeState[];
};

// Previous-frame irradiance arriving at `posWS` from direction `normalWS` (the
// hit's geometric normal), gathered from the probe field exactly the way the
// forward consumer gathers it: 8-corner trilinear, each corner weighted by a
// Chebyshev visibility test against the depth moments toward the sample point
// and rejected outright when classified inactive, then normalized.
// GE_DDGISampleC0 (Includes/ddgi_probes.glsl) is the mirror; the two differ
// only in which bindings they read and in that this one applies no
// consume-time Intensity. `chebyshevStrength` must be the SAME value the
// consumer is given (both come from DDGIVolume::ChebyshevStrength) — the two
// gathers disagreeing on where light stops is exactly the drift this shared
// implementation exists to prevent. `classifyStrength` carries the same
// requirement for where a probe IS and whether it counts.
//
// The normalization is what keeps the recursive loop convergent: the weights
// are non-negative and divided by their own sum, so the result is a convex
// combination of atlas texels and can never exceed the largest of them. The
// per-cycle feedback gain therefore stays whatever the caller's clamped
// bounceAlbedo says it is (GE_DDGI_MAX_BOUNCE_ALBEDO), exactly as it did under
// the previous single-tap fetch. The all-corners-rejected case returns black
// rather than dividing by a near-zero denominator.
//
// The atlas holds E/PI (ddgi_blend.comp's estimator; ge_irradianceCube uses the
// same convention), which is what the caller's `bounceAlbedo * <this>` term
// expects — no PI factor belongs anywhere on this path.
//
// `depthOctRes` is the previous-frame depth atlas's interior tile resolution
// (DDGIVolumeParams.uGridMinWS.w) — see GE_DDGIDepthTexelUV.
vec3 GE_DDGISampleBounce(GE_DDGIGridInfo grid, vec3 posWS, vec3 normalWS,
                         float chebyshevStrength, float classifyStrength, int depthOctRes)
{
    // Push the lookup point off the hit surface before locating it in the
    // grid: a hit exactly on a wall otherwise indexes the probe embedded in
    // that wall, whose irradiance is meaningless (and, with classify running,
    // whose active flag is 0). Same bias, same units as the consumer's.
    vec3 biasedPos = posWS + normalWS * (grid.minCellWS * GE_DDGI_SURFACE_NORMAL_BIAS_CELL *
                                         grid.normalBiasScale);
    vec3 gridSpace = clamp(GE_DDGIWorldToGridSpace(grid, biasedPos), vec3(0.0),
                           vec3(grid.probeCount - ivec3(1)));
    ivec3 base = clamp(ivec3(floor(gridSpace)), ivec3(0), max(grid.probeCount - ivec3(2), ivec3(0)));
    vec3 frac = gridSpace - vec3(base);

    vec3 numerator = vec3(0.0);
    float denom = 0.0;
    for (int i = 0; i < 8; ++i)
    {
        ivec3 offset = ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        ivec3 coord = base + offset;
        float trilinear = 1.0;
        trilinear *= (offset.x == 1) ? frac.x : (1.0 - frac.x);
        trilinear *= (offset.y == 1) ? frac.y : (1.0 - frac.y);
        trilinear *= (offset.z == 1) ? frac.z : (1.0 - frac.z);
        if (trilinear <= 0.0)
            continue;

        int probeIdx = GE_DDGIProbeIndex(grid, coord);
        vec4 state = GE_DDGIProbeStateApply(ge_ddgiProbeState[probeIdx], classifyStrength);
        if (state.w <= 0.0)
            continue;  // classified inactive (buried) at full classify strength

        vec3 probePosWS = GE_DDGIProbePosition(grid, probeIdx) + state.xyz;
        vec3 toPoint = biasedPos - probePosWS;
        float distToPoint = length(toPoint);
        vec3 towardPoint = distToPoint > 1.0e-5 ? (toPoint / distToPoint) : normalWS;

        vec2 depthUV = GE_DDGIDepthTexelUV(grid, probeIdx, towardPoint, depthOctRes);
        vec2 moments = GE_DDGIBoundedMoments(textureLod(uPrevDepthAtlas, depthUV, 0.0));
        // Same weighting as the consumer's GE_DDGISampleC0 — the two gathers
        // must agree on how much a probe counts, or the bounce feeds the
        // field light the consumer would have rejected.
        float weight = GE_DDGIBackfaceWeight(-towardPoint, normalWS, chebyshevStrength) *
                       GE_DDGIVisibilityWeight(moments, distToPoint, chebyshevStrength,
                                               grid.minCellWS, depthOctRes);
        weight *= trilinear * state.w;

        vec2 irrUV = GE_DDGIProbeTexelUV(grid, probeIdx, normalWS);
        numerator += textureLod(uPrevIrradianceAtlas, irrUV, 0.0).rgb * weight;
        denom += weight;
    }
    if (denom <= 1.0e-4)
        return vec3(0.0);
    return numerator / denom;
}

// Miss term: the engine's pre-convolved diffuse irradiance cube — the same
// physical texture the forward pass's ambient term samples (Includes/ibl.glsl)
// — so a probe with an empty hemisphere converges toward the same sky
// contribution flat IBL alone would give. A direct cube sample (not
// GE_SampleEnvironmentIrradiance's ground-darkening/tint pipeline, which is
// bound to the forward pass's own descriptor set and Env UBO) — a documented
// M2 simplification; the two terms share the same source texture and will
// read the same to a first approximation.
// `scale` is DDGIVolume::SkyIntensity folded with the scene environment's
// global IblIntensity on the CPU (DDGIProbeFeature's SkyIntensityScale). The
// fold has to happen somewhere on this path: ibl.glsl applies the global
// intensity inside GE_SampleEnvironmentIrradiance, and DDGI's field REPLACES
// that call for the receiver, so a raw cube sample here would leave the
// scene's sky slider with no effect on anything DDGI lights.
vec3 GE_DDGISampleSkyMiss(vec3 rayDirWS, float scale)
{
    // Returns RADIANCE, which is what the ray buffer holds. The cube stores
    // E/PI (sky_diffuse_convolve.comp: cosine-weighted sampling makes the
    // unweighted sample mean an unbiased estimator of E/PI), and for a
    // uniform-radiance hemisphere E = PI*L, so E/PI is exactly L — the
    // stored value is already the radiance this needs. No scale here.
    return texture(ge_ddgiSkyIrradiance, normalize(rayDirWS)).rgb * max(scale, 0.0);
}

#endif // GE_DDGI_HIT_SHADE_GLSL
