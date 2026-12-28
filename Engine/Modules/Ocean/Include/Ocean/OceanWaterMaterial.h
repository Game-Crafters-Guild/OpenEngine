#pragma once
#include "Components/Rendering/Ocean.h"
#include "ECS/ECS.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Ocean/OceanTypes.h"
#include "Types/Color.h"
#include "Types/Types.h"
#include <cstddef>
#include <span>
#include <vector>
namespace GameEngine::Ocean
{
/// The view's sector origin in each pattern that a normals scale and a foam scale set (the analytic detail ripples,
/// the detail normal tiles and the foam reads), reduced by that pattern's own period (ComputeOceanScalePatternFrame).
/// std430 mirror of OceanWaterMaterialPatternFrame in ocean_material_profiles.glsl. All +0 at sector X and Z 0.
struct alignas(16) OceanScalePatternFrameGPU
{
    Mathematics::Vector4 RipplePhase{}; // xyz rad per analytic ripple; w unused
    Mathematics::Vector2 DetailNormalOffset[kOceanDetailNormalLevels]{};
    Mathematics::Vector2 FoamTextureOffset[kOceanFoamReads]{};
    Mathematics::Vector4 FoamCellOffset[2 * kOceanFoamCellReads]{};
};
static_assert(sizeof(OceanScalePatternFrameGPU) == 320);
// std430 offsets of the GLSL mirror: the vec2 arrays have a stride of 8 bytes.
static_assert(offsetof(OceanScalePatternFrameGPU, RipplePhase) == 0);
static_assert(offsetof(OceanScalePatternFrameGPU, DetailNormalOffset) == 16);
static_assert(offsetof(OceanScalePatternFrameGPU, FoamTextureOffset) == 144);
static_assert(offsetof(OceanScalePatternFrameGPU, FoamCellOffset) == 192);
// A surface preset supplies material values; world/simulation fields are not overridden.
// std430 mirror of OceanWaterMaterialRecord in ocean_material_profiles.glsl. Eight-point footprints match water bodies.
struct alignas(16) OceanWaterMaterialGPU
{
    Mathematics::Vector4 Bounds;
    Mathematics::Vector4 Points[8];
    float PointCount = 0.0f;
    float _MetaPad[3]{}; // mirrors metaPad0..2 in ocean_material_profiles.glsl
    ColorLinear Deep{0.0f, 0.0f, 0.0f, 0.0f}, Diffuse{0.0f, 0.0f, 0.0f, 0.0f}, Grazing{0.0f, 0.0f, 0.0f, 0.0f}, Shadow{0.0f, 0.0f, 0.0f, 0.0f};
    ColorLinear Shallow{0.0f, 0.0f, 0.0f, 0.0f}, Subsurface{0.0f, 0.0f, 0.0f, 0.0f}, Foam{0.0f, 0.0f, 0.0f, 0.0f};
    Mathematics::Vector4 Fog;              // xyz extinction, w refraction strength
    Mathematics::Vector4 Surface;          // normal strength, normal scale, roughness, specular
    Mathematics::Vector4 FoamDetail;       // amount, scale, feather, relief
    Mathematics::Vector4 Bubbles;          // coverage, parallax, foam roughness, fresnel power
    Mathematics::Vector4 Optics;           // reflection strength, IOR air, IOR water, subsurface strength
    uint32 FoamTexture = ~0u;   // bindless foam texture index; ~0 = procedural foam
    uint32 NormalTexture = ~0u; // bindless detail normal index; ~0 = none
    uint32 EntityIndex = 0u;    // the owning entity's index; no shader reads it
    int32 Priority = 0;         // higher applies later, over lower priorities
    // The pattern frame of the view that draws this upload, at this material's own normals and foam scales.
    // UploadWaterMaterials writes it; the surface reads it only where a scale differs from the ocean's.
    OceanScalePatternFrameGPU PatternFrame;
};
static_assert(sizeof(OceanWaterMaterialGPU) == 688);
// std430 offsets the GLSL mirror relies on: the point count lane pads to a vec4.
static_assert(offsetof(OceanWaterMaterialGPU, Deep) == 160);
static_assert(offsetof(OceanWaterMaterialGPU, FoamTexture) == 352);
static_assert(offsetof(OceanWaterMaterialGPU, PatternFrame) == 368);
/// A zero texture index keeps the material fallback for that texture.
OceanWaterMaterialGPU BuildOceanWaterMaterial(const Components::OceanSurface &surface, uint32 foamIndex = 0,
                                            uint32 normalIndex = 0);
/// Sorts water materials into the order the surface draw applies them: lowest priority first, equal
/// priorities by the owning entity's handle, and a full tie in the given order. owners[i] is the
/// entity of materials[i] before the sort; `order` is scratch storage the call reuses.
void SortOceanWaterMaterials(std::span<OceanWaterMaterialGPU> materials, std::span<const ECS::EntityHandle> owners,
                             std::vector<uint32> &order);
} // namespace GameEngine::Ocean
