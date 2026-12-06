// Screen-space helpers of the StandardPBR transmission lobe and the ocean refraction: the scene-depth sampler,
// the reverse-Z eye depth, the position relative to the view's render origin from a raw depth, a texel clamp.
//
// Requires ge_invProj, ge_invViewRel and ge_screenSize from view_params.glsl (set 0 binding 7),
// which the forward adapter includes before any surface/IBL shader.

#ifndef GE_SCREEN_SPACE_GLSL
#define GE_SCREEN_SPACE_GLSL

// Opaque scene depth (set 0 binding 17): the resolved opaque depth the world pass
// binds by name to every pass. Single-sample sampler2D, safe at any MSAA level.
layout(set = 0, binding = 17) uniform sampler2D ge_sceneDepth;

// The smallest |w| an unprojection divides by. Only a raw depth of 0 under an infinite far plane has
// w = 0; the bound reads it as 1e20 m, past any view's range, and keeps a planet seen from orbit exact.
const float kScreenSpaceMinViewW = 1.0e-20;

// View-space eye distance from a reverse-Z raw depth at a screen UV. ge_invProj is
// the true projection inverse, so this is correct under reverse-Z (near->1, far->0):
// un-project to view space, perspective-divide, take |z|. Direction-agnostic, so
// callers compare reconstructed eye distances (not raw depths) and the reverse-Z
// sign never bites.
float GE_EyeDepthFromRaw(float rawDepth, vec2 screenUV)
{
    vec2 ndc = screenUV * 2.0 - 1.0;
    vec4 viewP = ge_invProj * vec4(ndc, rawDepth, 1.0);
    viewP.xyz /= max(abs(viewP.w), kScreenSpaceMinViewW);
    return abs(viewP.z);
}

// The position of the surface at a screen UV with a reverse-Z raw depth, relative to the view's render
// origin (the frame of vPosRel). The viewport's height is negative, so V grows downward and NDC y is 1 - 2v.
vec3 GE_RelativePositionFromRaw(float rawDepth, vec2 screenUV)
{
    vec2 ndc = vec2(screenUV.x * 2.0 - 1.0, 1.0 - 2.0 * screenUV.y);
    vec4 viewP = ge_invProj * vec4(ndc, rawDepth, 1.0);
    viewP.xyz /= max(abs(viewP.w), kScreenSpaceMinViewW);
    return (ge_invViewRel * vec4(viewP.xyz, 1.0)).xyz;
}

ivec2 GE_ScreenTexel(vec2 screenUV)
{
    ivec2 size = max(ivec2(ge_screenSize.xy), ivec2(1));
    ivec2 maxCoord = size - ivec2(1);
    return clamp(ivec2(floor(clamp(screenUV, vec2(0.0), vec2(1.0)) * vec2(size))),
                 ivec2(0), maxCoord);
}

#endif // GE_SCREEN_SPACE_GLSL
