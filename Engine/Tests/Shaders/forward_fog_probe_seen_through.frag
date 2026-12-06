#version 450
// Test-only: the far surface's color pc.color.rgb (at the pre-exposure, written at pc.behindRel) loses
// its fog (GE_RemoveForwardFog) and takes the near surface's fog at pc.positionRel, as the water shows
// its bed (Water/water_shading.glsl); written as the forward adapter writes an opaque surface.
#define GE_HEIGHT_FOG
#include "Includes/view_exposure.glsl"
#include "Includes/forward_fog.glsl"

layout(location = 0) out vec4 oColor;

layout(push_constant) uniform ProbePC
{
    vec4 color;
    vec4 positionRel;
    vec4 behindRel;
} pc;

void main()
{
    vec2 uv = gl_FragCoord.xy * ge_screenSize.zw;
    vec3 behind = GE_RemoveForwardFog(pc.color.rgb / GE_PreExposure(), pc.behindRel.xyz, uv);
    vec3 color = GE_ApplyForwardFog(behind, 1.0, vec3(1.0), GE_EvaluateForwardFog(pc.positionRel.xyz, uv));
    oColor = vec4(color * GE_PreExposure(), 1.0);
}
