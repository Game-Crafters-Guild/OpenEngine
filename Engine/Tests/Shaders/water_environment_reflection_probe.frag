#version 450
#extension GL_GOOGLE_include_directive : require

// Test-only: one level sheet of open water lit by the environment term alone. Each pixel shades the same point with
// the wave normal pc.normal.xyz, seen from pc.eye.xyz away, through Water/water_sheet_source.glsl and the shared water
// shading, then evaluates the environment term (GE_EvaluateIBL) on the cubes the test binds. With pc.surface.x at 1 the
// point is a white, rough, level surface instead, with the coat and the glass of pc.surface.yz.

#define GE_IBL_ENABLED
#define GE_CLEARCOAT_ENABLED
#define GE_TRANSMISSION_ENABLED

#include "Includes/view_params.glsl"
#include "Includes/surface_io.glsl"
#include "Includes/ibl.glsl"

layout(push_constant) uniform WaterEnvironmentProbePC
{
    vec4 eye;    // xyz from the surface point to the eye (m)
    vec4 normal; // xyz the wave normal
    vec4 water;  // xyz the attenuation of the light per meter of water, w the water above the point (m)
    vec4 surface; // x 1 for the white surface, y its clear coat, z its transmission weight
} pc;

// The probe binds no exposure state: scene colour is at pre-exposure 1.
float GE_PreExposure()
{
    return 1.0;
}

ivec3 GE_SurfaceOriginSector()
{
    return ivec3(0);
}

#include "Water/water_shading.glsl"
#include "Water/water_sheet_source.glsl"
#include "water_sheet_probe_look.glsl"

layout(location = 0) out vec4 oEnvironment; // rgb the environment term's radiance, a the reflected ray's y
layout(location = 1) out vec4 oEmitted;     // rgb the water's emission, a its environment reflection weight

void main()
{
    ge_waterLight = GE_WaterLight(pc.water.xyz, pc.water.w);
    SurfaceInput sIn = DefaultSurfaceInput();
    sIn.positionRelWS = vec3(0.0);
    sIn.positionWS = vec3(0.0);
    sIn.normalWS = vec3(0.0, 1.0, 0.0);
    sIn.viewVectorWS = pc.eye.xyz;
    sIn.viewDirWS = normalize(pc.eye.xyz);
    sIn.uv0 = vec2(0.0, 20.0);
    sIn.screenUV = gl_FragCoord.xy * ge_screenSize.zw;

    WaterSheetLight light;
    light.SunDirection = normalize(vec3(0.3, 0.8, 0.5));
    light.SunColor = vec3(1.0, 0.95, 0.9) * 3.0;
    light.Ambient = vec3(0.4, 0.5, 0.6);
    light.Time = 0.0;
    light.RippleTime = 0.0;
    light.Wind = vec2(0.0);

    WaterInputs inputs = WaterSheetInputs(sIn, WaterSheetProbeLook(0.0, 2.0, 0.0, false), light);
    inputs.MacroNormal = normalize(pc.normal.xyz);
    SurfaceOutput o = WaterShade(sIn, inputs);
    if (pc.surface.x > 0.5)
    {
        o = DefaultSurfaceOutput();
        o.roughness = 1.0;
        o.normalWS = o.geometricNormalWS = o.coatNormalWS = o.bentNormalWS = vec3(0.0, 1.0, 0.0);
        o.clearCoat = pc.surface.y;
        o.transmissionWeight = pc.surface.z;
    }
    vec3 R = reflect(-sIn.viewDirWS, o.normalWS);
    oEnvironment = vec4(GE_EvaluateIBL(o, sIn.viewDirWS, sIn.positionRelWS), R.y);
    oEmitted = vec4(o.emissive, o.environmentReflectionWeight.x);
}
