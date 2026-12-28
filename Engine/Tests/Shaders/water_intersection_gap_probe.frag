#version 450
#extension GL_GOOGLE_include_directive : require

#include "Includes/view_params.glsl"
#include "Water/water_intersection_gap.glsl"

// Writes the water's intersection gap derivatives at every pixel, as the water shading computes them, over a test scene.
// ge_sceneDepth holds the scene's raw depth. uWaterEye holds the water's eye depth in red, one texel wider and taller
// than the screen, so a helper lane past the edge reads the water's plane as the ocean's interpolated depth does.
layout(set = 0, binding = 0) uniform sampler2D uWaterEye;

layout(location = 0) out vec4 outResult; // xy = the gap's change per pixel along x and y (m), z = the gap (m)

void main()
{
    ivec2 texel = GE_ScreenTexel(gl_FragCoord.xy * ge_screenSize.zw);
    vec2 screenUV = gl_FragCoord.xy * ge_screenSize.zw;
    float waterEye = texelFetch(uWaterEye, ivec2(gl_FragCoord.xy), 0).r;
    float gap = GE_EyeDepthFromRaw(texelFetch(ge_sceneDepth, texel, 0).r, screenUV) - waterEye;
    outResult = vec4(WaterIntersectionGapDerivatives(gap, waterEye, texel, screenUV, true), gap, 0.0);
}
