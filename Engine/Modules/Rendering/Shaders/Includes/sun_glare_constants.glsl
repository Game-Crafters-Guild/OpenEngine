// The sun glare's sampling constants, once, as #defines that GLSL and C++ both compile. sun_glare.glsl includes this
// file; Rendering/Sky/SunGlareConstants.h wraps it for SunGlareRenderNode and the sun cascades' caster cull.
#ifndef GE_SUN_GLARE_CONSTANTS_GLSL
#define GE_SUN_GLARE_CONSTANTS_GLSL

// Radius of the disc the visibility terms sample, in units of the sun's angular radius: the screen probe's ring and
// the cascade term's taps, so both fade over the same sweep of the sun. At three radii the taps on the occluded side
// leave the sum while the disc is still hidden; just over one radius keeps the probe on the sun.
#define GE_SUN_GLARE_PROBE_RADIUS_IN_SUN_RADII 1.4

// Distance bins along the beam, in meters from the eye toward the sun: edges 0, 0.25, 1, 4, 16, 64 and 256, and a
// last bin that runs to the cascade's near plane. Four to one per bin, so the lateral distance a bin assumes is within
// a factor of two of any occluder in it.
#define GE_SUN_GLARE_CASCADE_BINS 7
#define GE_SUN_GLARE_CASCADE_FIRST_EDGE 0.25
#define GE_SUN_GLARE_CASCADE_BIN_RATIO 4.0

#endif // GE_SUN_GLARE_CONSTANTS_GLSL
