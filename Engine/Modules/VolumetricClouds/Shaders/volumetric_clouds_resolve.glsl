#ifndef GE_VOLUMETRIC_CLOUDS_RESOLVE_GLSL
#define GE_VOLUMETRIC_CLOUDS_RESOLVE_GLSL

// Completes a march of one pixel in each 2x2 block to the whole view, by depth and by history. Define how to read the
// two inputs before the include: GE_CLOUD_DEPTH(pixel), the view's device depth, and GE_CLOUD_MARCH(texel), the packed
// march (R = light energy, G = transmittance, B = mean cloud distance, A = light energy of the sky).

#include "volumetric_clouds_half_rate.glsl"

/// The march around a pixel of the view.
struct GE_CloudsAround
{
    vec4 clouds;  // the clouds at the pixel, as this frame's march tells them
    vec3 minLumT; // the bounds that the pixel's history may keep, of the two light energies and the transmittance (R, G, A)
    vec3 maxLumT;
    bool marched; // this frame marched the pixel itself
    bool visited; // some frame marches the pixel: the last row or column of an odd size has no texel
    bool matched; // a marched pixel nearby ends as far away as this one
    float depth;  // the pixel's device depth
};

GE_CloudsAround GE_GatherClouds(ivec2 pixel, ivec2 viewSize, ivec2 marchSize, int phase)
{
    ivec2 center = min(pixel >> 1, marchSize - 1);
    float depth = GE_CLOUD_DEPTH(pixel);

    GE_CloudsAround around;
    around.clouds = GE_CLOUD_MARCH(center);
    around.minLumT = around.clouds.rga;
    around.maxLumT = around.clouds.rga;
    around.marched = GE_CloudMarchedPixel(center, phase, viewSize) == pixel;
    around.visited = all(lessThan(pixel, marchSize * 2));
    around.depth = depth;

    // Only taps that end as far away as the pixel: past a roof's edge the sky's clouds are not the roof's.
    vec3 sum = vec3(0.0);
    float weightSum = 0.0;
    float heaviest = 0.0;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        ivec2 texel = clamp(center + ivec2(x, y), ivec2(0), marchSize - 1);
        ivec2 marchedPixel = GE_CloudMarchedPixel(texel, phase, viewSize);
        if (!GE_CloudDepthsMatch(GE_CLOUD_DEPTH(marchedPixel), depth))
            continue;
        vec4 tap = GE_CLOUD_MARCH(texel);
        around.minLumT = weightSum > 0.0 ? min(around.minLumT, tap.rga) : tap.rga;
        around.maxLumT = weightSum > 0.0 ? max(around.maxLumT, tap.rga) : tap.rga;
        // Two pixels lie between marched ones, so a tent of that width is bilinear; the floor keeps a far tap that is
        // the only one of its depth.
        vec2 tent = max(1.0 - abs(vec2(marchedPixel - pixel)) * 0.5, vec2(0.0));
        float weight = max(tent.x * tent.y, 1e-3);
        sum += tap.rga * weight;
        weightSum += weight;
        if (weight > heaviest)
        {
            heaviest = weight;
            around.clouds.b = tap.b;
        }
    }
    around.matched = weightSum > 0.0;
    if (around.matched && !around.marched)
        around.clouds.rga = sum / weightSum;
    return around;
}

/// Whether the pixel keeps a history: a march sample lies in front of its surface (`surfaceDistance`, meters). The
/// march's B is at least the surface's distance on a ray with no sample in front of it. A pixel with no tap of its own
/// depth compares with `firstSample`, the first sample on its own ray (GE_CloudFirstSampleDistance).
bool GE_CloudsInFrontOfSurface(GE_CloudsAround around, float surfaceDistance, float firstSample)
{
    return surfaceDistance > (around.matched ? around.clouds.b : firstSample);
}

/// The distance along the pixel's ray at which its history is found: its clouds', or its surface's where that is
/// nearer (a pixel with no tap of its own depth, whose B is that of something else).
float GE_CloudHistoryDistance(GE_CloudsAround around, float surfaceDistance)
{
    return max(min(surfaceDistance, around.clouds.b), 1.0);
}

/// The clouds of a pixel that keeps no history. Exactly none for a surface at or before `firstSample` (an average of
/// the taps can store a transmittance one step below 1), and none with no tap of its own depth (the taps show what
/// lies behind it); else this frame's march. With no clouds, B is the surface's distance (GE_CloudHistoryHoldsClouds).
vec4 GE_CloudsBeforeTheMarch(GE_CloudsAround around, float surfaceDistance, float firstSample)
{
    if (around.matched && surfaceDistance > firstSample)
        return around.clouds;
    return vec4(0.0, 1.0, GE_CloudHistoryDistance(around, surfaceDistance), 0.0);
}

/// Whether a history holds clouds: its B (`historyDistance`) is not much nearer than `firstSample`, the first sample on
/// this pixel's ray. A surface with no clouds in front of it stores its own distance, so the sky that it uncovers as it
/// moves takes none of its history. The factor of 2 is that of GE_CloudDepthsMatch.
bool GE_CloudHistoryHoldsClouds(float historyDistance, float firstSample)
{
    return 2.0 * historyDistance >= firstSample;
}

/// The light energies and the transmittance of a pixel that has a history; `historyWeight` is the share that a frame
/// leaves to it, 0 = no history.
vec3 GE_ResolveClouds(GE_CloudsAround around, vec3 history, float historyWeight)
{
    float weight = clamp(historyWeight, 0.0, 0.98);
    if (weight <= 0.0)
        return around.clouds.rga;
    // A wire or a gap in leaves, one pixel wide, with clouds in front of it: the march around it shows the clouds of
    // something else, so the pixel keeps what it had until its own turn.
    if (!around.matched)
        return history;

    // Stale history is bounded by what the march around the pixel can produce now, so trails end in a frame or two,
    // and a still picture that has converged is not touched.
    vec3 range = around.maxLumT - around.minLumT;
    vec3 pad = max(range * 0.35, vec3(0.015, 0.01, 0.015));
    history = clamp(history, around.minLumT - pad, around.maxLumT + pad);
    history.g = clamp(history.g, 0.0, 1.0);

    // A pixel is marched once in four frames: it then takes the share that four frames would have given it, and keeps
    // its history in between. One that no frame marches takes a frame's share of its neighbors.
    if (around.visited)
        weight = around.marched ? weight * weight * weight * weight : 1.0;
    return mix(around.clouds.rga, history, weight);
}

#endif // GE_VOLUMETRIC_CLOUDS_RESOLVE_GLSL
