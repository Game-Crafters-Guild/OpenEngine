// PCSS decisions as pure functions of their inputs: no resources, no derivatives,
// so the shadow sampler (shadow_sampling.glsl) and its compute probe
// (shadow_pcss_probe.comp, ShadowPcssDecisionTests) share one definition.
//
// Depths are raw reverse-Z shadow-map depths: nearer the light is LARGER.
// Offsets are in shadow-map UV; `rpBias` is the receiver plane's depth gradient
// per UV (zero when the receiver-plane bias is off).

#ifndef GE_SHADOW_PCSS_DECISIONS_GLSL
#define GE_SHADOW_PCSS_DECISIONS_GLSL

#include "compat_profile.glsl"

// Whether a shadow-map UV lies in the map. Outside it, a tap reads as lit.
bool GE_ShadowUVInBounds(vec2 uv)
{
    return uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0;
}

// Whether a raw depth at a tap `offsetUV` from the receiver centre occludes the
// receiver there. The reference is the receiver plane at the tap, the one the
// PCF loop compares against, so a sloped receiver's own surface inside the
// search disk is not its own blocker.
bool GE_PcssIsBlocker(float tapDepth, float refDepth, vec2 offsetUV, vec2 rpBias)
{
    return tapDepth > refDepth + dot(offsetUV, rpBias);
}

// Whether the pyramid's maximum raw depth over the widest kernel (`capUV`
// radius) proves every PCF tap in it lit. Each tap compares against the receiver
// plane at the tap, so the lowest reference in the kernel is refDepth -
// capUV * (|gradient.x| + |gradient.y|); no depth above that means no tap of any
// kernel up to the cap finds an occluder.
bool GE_PcssKernelProvesLit(float kernelMaxDepth, float refDepth, float capUV, vec2 rpBias)
{
    return kernelMaxDepth <= refDepth - capUV * (abs(rpBias.x) + abs(rpBias.y));
}

// The blocker-search radius in texels, bounded by the widest kernel the filter
// can pick (`capTexels`) but never below `minTexels`, the narrowest disk whose
// taps still average more than one texel.
float GE_PcssBoundedSearchTexels(float searchTexels, float capTexels, float minTexels)
{
    return min(searchTexels, max(capTexels, minTexels));
}

// The PCF kernel radius in texels from the blocker search's average blocker
// depth (negative when it found none): the physical penumbra, depth delta in
// world units times tan(half angle), clamped to [one texel, the world cap]. A
// search that found nothing has no depth delta, so it gets the minimum kernel
// and the filter still decides the result for a blocker inside the kernel the
// sparse search missed.
float GE_PcssPenumbraTexels(float avgBlocker, float refDepth, float depthSpanWorld, float tanHalfAngle,
                            float worldPerTexel, float capWorld)
{
    float penumbraWorld = max(0.0, avgBlocker - refDepth) * depthSpanWorld * tanHalfAngle;
    penumbraWorld = clamp(penumbraWorld, worldPerTexel, max(capWorld, worldPerTexel));
    return penumbraWorld / max(worldPerTexel, 1e-6);
}

// The widest PCF kernel radius in texels: the world cap, never below one texel.
float GE_PcssKernelCapTexels(float capWorld, float worldPerTexel)
{
    return max(capWorld, worldPerTexel) / max(worldPerTexel, 1e-6);
}

// Whether the pyramid's minimum raw depth over a kernel of `radiusUV` proves
// every PCF tap in it shadowed. Each tap's 2x2 footprint reaches `reachUV` from
// the centre and must stay in the map, because a border texel reads as lit.
bool GE_PcssKernelProvesShadowed(float kernelMinDepth, float refDepth, float radiusUV, float reachUV, vec2 rpBias,
                                 vec2 shadowUV)
{
    bool inMap = GE_ShadowUVInBounds(shadowUV - vec2(reachUV)) && GE_ShadowUVInBounds(shadowUV + vec2(reachUV));
    return inMap && kernelMinDepth > refDepth + radiusUV * (abs(rpBias.x) + abs(rpBias.y));
}

// What one pyramid query proves for every PCF tap of a kernel. The lit and
// shadowed values are the filter's result for that kernel.
const int kPcssQueryUndecided = -1;
const int kPcssQueryShadowed = 0;
const int kPcssQueryLit = 1;

// The verdict of one pyramid query. `minMax` is the pyramid's (min, max) raw depth
// over a kernel of `radiusTexels` plus `marginTexels`, the reach of each tap's 2x2
// footprint.
int GE_PcssQueryVerdict(vec2 minMax, float refDepth, float radiusTexels, float marginTexels, float texelSize,
                        vec2 rpBias, vec2 shadowUV)
{
    float radiusUV = radiusTexels * texelSize;
    if (GE_PcssKernelProvesLit(minMax.y, refDepth, radiusUV, rpBias))
        return kPcssQueryLit;
    if (GE_PcssKernelProvesShadowed(minMax.x, refDepth, radiusUV, (radiusTexels + marginTexels) * texelSize, rpBias,
                                    shadowUV))
        return kPcssQueryShadowed;
    return kPcssQueryUndecided;
}

// The min/max pyramid level that a 3x3 read covers `queryTexels` with: the
// smallest level whose texel spans at least that many full-resolution texels.
// -1 when no level up to `levelCount` is wide enough, or the query is NaN.
int GE_PcssPyramidLevel(float queryTexels, int baseDownshift, int levelCount)
{
    // NaN fails every comparison, so an unguarded scan settles on level 0, the
    // smallest footprint, and the bound stops being conservative.
    if (GE_IS_NAN(vec2(queryTexels)).x)
        return -1;
    int level = 0;
    float footprint = float(1 << baseDownshift);
    while (footprint < queryTexels && level < levelCount - 1)
    {
        footprint *= 2.0;
        ++level;
    }
    return (footprint < queryTexels) ? -1 : level;
}

// Compile-time upper bound on the runtime-variable tap count. Drivers need a
// constant loop bound for clean SPIR-V codegen; each loop stops early at its
// runtime tap count.
const int kPcssMaxTaps = 64;

// Kernel width, in texels, from which the tap count grows past the authored one.
const float kPcssTapRefTexels = 16.0;

// The tap count for a kernel of `radiusTexels`, linear in the radius, so one world-size
// penumbra keeps its tap density in every cascade. `authoredTaps` (ge_shadowPcss.y) is the
// count at kPcssTapRefTexels and the floor; the count lies in [authoredTaps, kPcssMaxTaps].
int GE_PcssTapsForRadius(float radiusTexels, int authoredTaps)
{
    float scaled = float(authoredTaps) * radiusTexels / kPcssTapRefTexels;
    return clamp(int(scaled + 0.5), authoredTaps, kPcssMaxTaps);
}

#endif // GE_SHADOW_PCSS_DECISIONS_GLSL
