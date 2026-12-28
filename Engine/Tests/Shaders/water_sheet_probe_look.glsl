// Test-only: the fixed look of the water probes, after Water/water_sheet_source.glsl: the sea's default colors and the
// Lake material's shore foam. The ripples and the depth source come from the caller.

#ifndef GE_WATER_SHEET_PROBE_LOOK_GLSL
#define GE_WATER_SHEET_PROBE_LOOK_GLSL

// `rippleStrength` and `rippleSize` (m) set the ripples, `gustAmount` their gusts.
WaterSheetSettings WaterSheetProbeLook(float rippleStrength, float rippleSize, float gustAmount, bool depthFromMesh)
{
    WaterSheetSettings settings;
    settings.Look.Deep = vec4(0.05, 0.07, 0.2, 1.0);
    settings.Look.Diffuse = vec4(0.0, 0.0027, 0.17, 1.0);
    settings.Look.Grazing = vec4(0.0, 0.0039, 0.169, 1.0);
    settings.Look.Shadow = vec4(0.0, 0.00135, 0.085, 1.0);
    settings.Look.Shallow = vec4(0.42, 0.75, 0.69, 1.0);
    settings.Look.Subsurface = vec4(0.0885, 0.497, 0.456, 1.0);
    settings.Look.Foam = vec4(1.0, 0.996, 0.972, 1.0);
    settings.Look.Fog = vec4(vec3(3.0, 1.0, 1.17) / 3.3, 1.5);
    settings.Look.Surface = vec4(rippleStrength, 1.0 / rippleSize, 0.12, 1.0);
    settings.Look.FoamDetail = vec4(1.0, 0.25, 0.8, 0.0);
    settings.Look.Bubbles = vec4(0.0, 0.0, 0.5, 5.0);
    settings.Look.Optics = vec4(1.0, 1.0, 1.333, 1.0);
    settings.RippleSize = rippleSize;
    settings.GustAmount = gustAmount;
    settings.DepthFogFalloff = vec4(0.0, 0.0, 1.0, 0.0);
    settings.ShallowClarity = vec2(8.0, 0.22);
    settings.ShorelineFoam = vec2(0.3, 0.75);
    settings.SubsurfaceDepth = vec2(10.0, 2.5);
    settings.SubsurfaceLobe = vec3(0.0, 0.2, 5.0);
    settings.IntersectionFoam = vec2(0.25, 0.0);
    settings.DepthFromMesh = depthFromMesh;
    return settings;
}

#endif // GE_WATER_SHEET_PROBE_LOOK_GLSL
