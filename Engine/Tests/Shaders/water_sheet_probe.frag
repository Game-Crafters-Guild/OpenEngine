#version 450
#extension GL_GOOGLE_include_directive : require

// Test-only: shades a level sheet through Water/water_sheet_source.glsl with no grab or environment. Pixel (x, y) is
// the point pc.place.xy + (x, y) * pc.spacing.xy at height 0 in the sector pc.sector, seen from pc.eye.xyz away; with
// pc.points.xy not zero, each 2x2 quad shades one point at one time (see points). pc.shade is the sun's shadow.

#include "Includes/view_params.glsl"
#include "Includes/surface_io.glsl"

layout(push_constant) uniform WaterSheetProbePC
{
    vec4 depth;   // x still depth (m) at the left column, y at the right column, z 1 = Depth From Mesh, w time (s)
    vec4 place;   // xy XZ of pixel (0, 0) relative to the sector's origin, z ripple size (m), w ripple strength
    vec4 eye;     // xyz from the surface point to the eye (m), w the screen's width in pixels
    vec4 spacing; // x m per pixel along X, y m per pixel along Z, z gust amount
    ivec4 sector; // xyz the render origin's sector
    vec4 points;  // xy m between quad columns along X and Z, z m between quad rows along Z, w s between quad rows
    vec4 wind;    // xy the steady wind along X and Z (m/s)
    vec4 shade;   // the sunlight held back by x the scene, y the clouds, z the water's own shadow field (0..1); w that
                  // field: 0 = the water has none, 1 = the point is in one of its tiles, 2 = outside every tile
} pc;

// The probe binds no exposure state: scene colour is at pre-exposure 1.
float GE_PreExposure()
{
    return 1.0;
}

ivec3 GE_SurfaceOriginSector()
{
    return pc.sector.xyz;
}

// The sun's shadow as Includes/shadow_sampling.glsl leaves it: the product returned, and its two factors kept.
#define HAS_SHADOWS
float ge_lastSceneShadowResult = 1.0;
float ge_lastCloudShadow = 1.0;

float GE_SampleShadow(vec3 positionRelWS, vec3 normalWS, float linearDepth, vec3 towardLight, vec2 fragCoord)
{
    ge_lastSceneShadowResult = 1.0 - pc.shade.x;
    ge_lastCloudShadow = 1.0 - pc.shade.y;
    return ge_lastSceneShadowResult * ge_lastCloudShadow;
}

#include "Water/water_shading.glsl"
// A sheet has no shadow field; the probe's stands in for the ocean's, which holds the scene's shadow alone.
#define WaterAccumulatedShadow WaterSheetAccumulatedShadow
#include "Water/water_sheet_source.glsl"
#undef WaterAccumulatedShadow

float WaterAccumulatedShadow(vec2 worldXZ, float engineShadow)
{
    return pc.shade.w == 1.0 ? 1.0 - pc.shade.z : engineShadow;
}
#include "water_sheet_probe_look.glsl"

layout(location = 0) out vec4 oShade;   // rgb the emitted water body, a the foam coverage (0..1)
layout(location = 1) out vec4 oNormal;  // xyz the wave normal, w the still depth the shading read (m)
layout(location = 2) out vec4 oSurface; // x the shaded roughness, y the shore foam depth the shading read (m)

void main()
{
    vec2 pixel = floor(gl_FragCoord.xy);
    float columns = max(pc.eye.w - 1.0, 1.0);
    vec2 position = pc.place.xy + pixel * pc.spacing.xy;
    float time = pc.depth.w;
    if (pc.points.x != 0.0 || pc.points.y != 0.0)
    {
        vec2 quad = floor(pixel * 0.5);
        position = pc.place.xy + quad.x * pc.points.xy + vec2(0.0, quad.y * pc.points.z);
        time = pc.depth.w + quad.y * pc.points.w;
    }
    SurfaceInput sIn = DefaultSurfaceInput();
    sIn.positionRelWS = vec3(position, 0.0).xzy;
    sIn.positionWS = sIn.positionRelWS + vec3(pc.sector.xyz) * GE_SECTOR_SIZE;
    sIn.normalWS = vec3(0.0, 1.0, 0.0);
    sIn.viewVectorWS = pc.eye.xyz;
    sIn.viewDirWS = normalize(pc.eye.xyz);
    sIn.uv0 = vec2(0.0, mix(pc.depth.x, pc.depth.y, pixel.x / columns));
    sIn.screenUV = gl_FragCoord.xy * ge_screenSize.zw;

    WaterSheetLight light;
    light.SunDirection = normalize(vec3(0.3, 0.8, 0.5));
    light.SunColor = vec3(1.0, 0.95, 0.9) * 3.0;
    light.Ambient = vec3(0.4, 0.5, 0.6);
    light.Time = time;
    light.RippleTime = time;
    light.Wind = pc.wind.xy;

    WaterSheetSettings settings = WaterSheetProbeLook(pc.place.w, pc.place.z, pc.spacing.z, pc.depth.z > 0.5);
    WaterInputs inputs = WaterSheetInputs(sIn, settings, light);
    inputs.AccumulatedShadowAvailable = pc.shade.w > 0.5;
    SurfaceOutput o = WaterShade(sIn, inputs);
    oShade = vec4(o.emissive, o.environmentSpecularCoverage);
    oNormal = vec4(inputs.MacroNormal, inputs.BedDepth);
    oSurface = vec4(o.roughness, inputs.ShorelineFoam.x, 0.0, 1.0);
}
