// The horizon frame of a sky-view eye: sky_view_lut.comp bakes the LUT by it, and sky_capture_cube.frag reads
// the LUT by it to bake the cubes on world axes. The tests' CPU reference is Engine/Tests/SkyEyeFrameReference.h.

#ifndef GE_SKY_EYE_FRAME_GLSL
#define GE_SKY_EYE_FRAME_GLSL

// East and north around the unit `up`. North points toward +Z, or toward +X where `up` is within
// 0.98 of the Z axis.
void GE_SkyEyeFrame(vec3 up, out vec3 east, out vec3 north)
{
    vec3 northRef = abs(up.z) > 0.98 ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 0.0, 1.0);
    east = normalize(cross(up, northRef));
    north = normalize(cross(east, up));
}

#endif
