// Whether the opaque scene hides a transmissive surface, for a pass that has no depth attachment to test against.
#ifndef GE_GLASS_OCCLUSION_GLSL
#define GE_GLASS_OCCLUSION_GLSL

// How far in front of the glass the opaque surface has to be, as a share of the glass's distance: it absorbs the noise
// of a resolved depth along a silhouette.
const float kGlassOcclusionSlack = 1.0e-3;
// The same in raw depth, for glass near the camera.
const float kGlassOcclusionMaxRawSlack = 1.0e-4;

// Both depths are reverse-Z raw depths of one pixel. A perspective raw depth is near / distance, so a constant raw slack
// grows with the square of the distance (1e-4 at a near plane of 0.1 m is 0.4 m at 20 m and 3.6 m at 60 m). A share of
// the raw depth is the same share of the distance everywhere.
bool GE_OpaqueHidesGlass(float sceneRaw, float glassRaw)
{
    return sceneRaw > glassRaw + min(glassRaw * kGlassOcclusionSlack, kGlassOcclusionMaxRawSlack);
}

#endif // GE_GLASS_OCCLUSION_GLSL
