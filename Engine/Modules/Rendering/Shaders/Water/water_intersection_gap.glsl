#ifndef GE_WATER_INTERSECTION_GAP_GLSL
#define GE_WATER_INTERSECTION_GAP_GLSL

// The gap's change per pixel for the water's intersection foam. Fragment stage only: it uses fine derivatives.
// Requires ge_screenSize and ge_invProj from view_params.glsl.

#include "Includes/screen_space.glsl"

// The change per pixel along x and y of the gap from the water to the scene (`gap` at `texel`, water at `waterEye`).
// Per axis: the smaller of the 2x2 quad's difference and the outside neighbor's, so a silhouette's step is not the
// line's width. Where one of the two is off the screen, the function uses the other.
// The compatibility profile returns zero without either neighbor read when enabled is false.
// Native callers gate the entire calculation and pass true. The native helper ignores enabled.
vec2 WaterIntersectionGapDerivatives(float gap, float waterEye, ivec2 texel, vec2 screenUV, bool enabled)
{
    ivec2 side = (ivec2(gl_FragCoord.xy) & 1) * 2 - 1;
    ivec2 lastTexel = max(ivec2(ge_screenSize.xy), ivec2(1)) - 1;
    vec2 quadStep = vec2(dFdxFine(gap), dFdyFine(gap));
    vec2 waterStep = vec2(dFdxFine(waterEye), dFdyFine(waterEye));
#if defined(GE_COMPAT_PROFILE)
    if (!enabled)
        return vec2(0.0);
#endif
    ivec2 texelX = clamp(texel + ivec2(side.x, 0), ivec2(0), lastTexel);
    ivec2 texelY = clamp(texel + ivec2(0, side.y), ivec2(0), lastTexel);
    vec2 sideUV = vec2(side) * ge_screenSize.zw;
    float sceneX = GE_EyeDepthFromRaw(texelFetch(ge_sceneDepth, texelX, 0).r, screenUV + vec2(sideUV.x, 0.0));
    float sceneY = GE_EyeDepthFromRaw(texelFetch(ge_sceneDepth, texelY, 0).r, screenUV + vec2(0.0, sideUV.y));
    vec2 outsideGap = vec2(sceneX, sceneY) - (vec2(waterEye) + vec2(side) * waterStep);
    vec2 outsideStep = (outsideGap - vec2(gap)) * vec2(side);
    // Off the screen: the outside neighbor clamps to this pixel, or at an odd size the quad's partner is a helper lane.
    bvec2 inside = notEqual(ivec2(texelX.x, texelY.y), texel);
    bvec2 quadOff = greaterThan(texel - side, lastTexel);
    bvec2 useOutside = lessThan(abs(outsideStep), abs(quadStep));
    bvec2 pickOutside = bvec2(quadOff.x || (inside.x && useOutside.x), quadOff.y || (inside.y && useOutside.y));
    return mix(quadStep, outsideStep, pickOutside);
}

#endif // GE_WATER_INTERSECTION_GAP_GLSL
