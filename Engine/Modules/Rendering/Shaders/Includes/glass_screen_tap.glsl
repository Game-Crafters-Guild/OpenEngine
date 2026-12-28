// How much of a transmissive surface's background comes from the scene color behind it, and how much from the environment.
#ifndef GE_GLASS_SCREEN_TAP_GLSL
#define GE_GLASS_SCREEN_TAP_GLSL

// How far beyond the screen a refracted lookup still finds a usable color, as a share of the screen's size: past the
// border the clamped lookup only repeats the border's own texels.
const float kGlassScreenTapReach = 0.04;

// `uv` is where the refracted view ray meets the screen. The share is 1 on the whole screen, its border included, and
// falls to 0 over the reach beyond it.
float GE_GlassScreenTapShare(vec2 uv)
{
    vec2 beyond = max(-uv, uv - vec2(1.0));
    return clamp(1.0 - max(beyond.x, beyond.y) / kGlassScreenTapReach, 0.0, 1.0);
}

// Lays a second lookup over the first: `color` and `share` are the first's on entry and both together's on return. The
// second shows by its own share, and what it leaves is the first's color and the environment as they were. A second
// lookup that leaves nothing of the first takes no part of its color, not even zero times an infinite one.
void GE_CoverGlassScreenTap(inout vec3 color, inout float share, vec3 coverColor, float coverShare)
{
    float together = mix(share, 1.0, coverShare);
    color = coverShare >= together ? coverColor : mix(color, coverColor, coverShare / together);
    share = together;
}

#endif // GE_GLASS_SCREEN_TAP_GLSL
