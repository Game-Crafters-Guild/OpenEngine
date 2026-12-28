// cbt_draw_level.glsl: the terrain draw's level rule for both graphics stages (mirror CBTLayout.h
// CBTDrawLevelParams), bound to this frame's ring slot on set 2: the level of a far vertex, of the normal chain
// and of the terrain shadow's receiver. Not declared under the compat profile (its kernels build no chain).
#ifndef CBT_DRAW_LEVEL_GLSL
#define CBT_DRAW_LEVEL_GLSL

struct CBTDrawLevelParamsData
{
    vec4 eye;     // xyz = the CBT camera (world), w = the level scale of a planar draw; 0 = no level rule
    vec4 height;  // x = height scale, y = origin Y
    uvec4 lattice; // x = the level-0 samples (x | z << 16) the chain must have been built from, 0 = no chain
                   // (the draw keeps the cached corners); y = the normal chain's mips, 0 = the surface keeps
                   // the level-0 normal map
    vec4 surfaceExtent; // xy = the authored size in terrain uv: the draw clips past it (GE_CLIP_DISTANCE)
    vec4 farDraw;       // a probe face's far terrain draw: x = its clip-space z (no far plane), 0 = the projected z;
                        // y = 1: it clips the ground under the water's surface at world Y z
};
layout(std140, set = 2, binding = 14) uniform CBTDrawLevelBuffer
{
    CBTDrawLevelParamsData Params;
} gCbtDrawLevel;

#endif // CBT_DRAW_LEVEL_GLSL
