#include "Ocean/ocean_material_profiles.glsl"
#include "Includes/bindless_textures.glsl"
#include "Includes/quad_any.glsl"
// The water look at this fragment (the ocean's, blended with the water-body materials over it)
// and the bindless textures of the material that covers it. Requires Water/water_shading.glsl.
WaterLook oceanLook;
uint oceanFoamTexture = 0xffffffffu;   // bindless index; 0xffffffff = procedural foam
uint oceanNormalTexture = 0xffffffffu; // bindless index; 0xffffffff = none
bool oceanHasMaterial = false;
// The two pattern frames of this fragment (WaterInputs.PatternFrames). A slot holds the view's frame
// (kWaterViewPatternFrame) or the index of a water material whose normals or foam scale differs from the ocean's.
// A frame is known by its scales (xy slot 0, zw slot 1). Slot 1 has the share oceanPatternShare, slot 0 the rest.
uvec2 oceanPatternFrames = uvec2(kWaterViewPatternFrame);
vec4 oceanPatternScales = vec4(0.0);
float oceanPatternShare = 0.0;
// Blends the frame of material `index` over the slots by `weight`, as the look blends the material. A third frame
// takes the slot with the smaller share, and the two shares that stay are scaled to a sum of 1: a fragment reads at
// most two frames, and a frame can change along a line only where three frames overlap.
void OceanBlendPatternFrame(uint index, OceanWaterMaterial m, float weight)
{
    vec2 scales = vec2(m.surface.y, m.foamDetail.y);
    if (scales == oceanPatternScales.xy)
    {
        oceanPatternShare *= 1.0 - weight;
        return;
    }
    uint frame = scales == vec2(uNormalsScale, uFoamScale) ? kWaterViewPatternFrame : index;
    if (oceanPatternShare <= 0.0 || scales == oceanPatternScales.zw)
    {
        oceanPatternFrames.y = frame;
        oceanPatternScales.zw = scales;
        oceanPatternShare = mix(oceanPatternShare, 1.0, weight);
        return;
    }
    float first = (1.0 - oceanPatternShare) * (1.0 - weight);
    float second = oceanPatternShare * (1.0 - weight);
    if (first <= second)
    {
        oceanPatternFrames.x = oceanPatternFrames.y;
        oceanPatternScales.xy = oceanPatternScales.zw;
        first = second;
    }
    oceanPatternFrames.y = frame;
    oceanPatternScales.zw = scales;
    oceanPatternShare = weight / (first + weight);
}
void OceanResolveSurfaceMaterial(vec2 pointXZ, vec4 edgePhase)
{
    // Both slots start at the view's frame at the ocean's scales, share 0.
    oceanPatternScales = vec4(uNormalsScale, uFoamScale, uNormalsScale, uFoamScale);
    oceanLook.Deep = uDeepColor;
    oceanLook.Diffuse = uDiffuse;
    oceanLook.Grazing = uDiffuseGrazing;
    oceanLook.Shadow = uDiffuseShadow;
    oceanLook.Shallow = uSubSurfaceShallowCol;
    oceanLook.Subsurface = uSubSurfaceColour;
    oceanLook.Foam = uFoamColor;
    oceanLook.Fog = uDepthFogRefraction;
    oceanLook.Surface = vec4(uNormalsStrength, uNormalsScale, uRoughness, uSpecular);
    oceanLook.FoamDetail = vec4(uFoamAmount, uFoamScale, uFoamFeather, uFoamNormalStrength);
    oceanLook.Bubbles = vec4(uFoamBubbleCoverage, uFoamBubbleParallax, uFoamRoughness, uFresnelPower);
    oceanLook.Optics = vec4(uReflectionStrength, uIorAir, uIorWater, uSubsurfaceStrength);
    // Materials arrive sorted by priority; each fades over the result so far
    // across its footprint edge. Textures cannot blend: a material's own
    // textures take over where its weight passes one half.
#if !defined(GE_COMPAT_PROFILE)
    for (uint i = 0u; i < oceanMaterialMeta.x; ++i)
    {
        float weight = OceanMaterialWeight(oceanMaterials[i].material, pointXZ, edgePhase);
        // A frame enters the slots of all four fragments of a quad where one of them has weight, at weight 0 in
        // the others. Each slot then holds one frame and one scale in the quad, so the derivatives of its reads hold.
        if (!GE_QuadAny(weight > 0.0))
            continue;
        OceanWaterMaterial m = oceanMaterials[i].material;
        OceanBlendPatternFrame(i, m, weight);
        if (weight <= 0.0)
            continue;
        oceanLook.Deep = mix(oceanLook.Deep, m.deep, weight);
        oceanLook.Diffuse = mix(oceanLook.Diffuse, m.diffuse, weight);
        oceanLook.Grazing = mix(oceanLook.Grazing, m.grazing, weight);
        oceanLook.Shadow = mix(oceanLook.Shadow, m.shadow, weight);
        oceanLook.Shallow = mix(oceanLook.Shallow, m.shallow, weight);
        oceanLook.Subsurface = mix(oceanLook.Subsurface, m.subsurface, weight);
        oceanLook.Foam = mix(oceanLook.Foam, m.foam, weight);
        oceanLook.Fog = mix(oceanLook.Fog, m.fog, weight);
        oceanLook.Surface = mix(oceanLook.Surface, m.surface, weight);
        oceanLook.FoamDetail = mix(oceanLook.FoamDetail, m.foamDetail, weight);
        oceanLook.Bubbles = mix(oceanLook.Bubbles, m.bubbles, weight);
        oceanLook.Optics = mix(oceanLook.Optics, m.optics, weight);
        if (weight >= 0.5)
        {
            oceanFoamTexture = m.foamTexture;
            oceanNormalTexture = m.normalTexture;
            oceanHasMaterial = true;
        }
    }
#endif
}
uint OceanMaterialNormalAvailable()
{
#if defined(GE_COMPAT_PROFILE)
    return 0u;
#else
    return oceanHasMaterial ? (oceanNormalTexture != 0xffffffffu ? 1u : 0u) : uNormalTextureAvailable;
#endif
}
vec2 OceanMaterialNormalSample(vec2 uv, vec2 dx, vec2 dy)
{
#if defined(GE_COMPAT_PROFILE)
    return vec2(0.5);
#else
    if (oceanHasMaterial)
        return textureGrad(GE_BTEX(oceanNormalTexture, GE_TS_REPEAT), uv, dx, dy).rg;
    return textureGrad(uOceanDetailNormal, uv, dx, dy).rg;
#endif
}
