#version 450
// Test-only: the volumetric clouds in front of glass beyond them, whose pixel was loaded with a color of its own
// (forward_fog_probe_body.glsl).
#define GE_CLOUDS_IN_FRONT
#define GE_PROBE_GLASS_LOADED vec3(0.1, 0.2, 0.3)
#include "forward_fog_probe_body.glsl"
