#include "CBTTerrainECS/CBTTerrainMaterial.h"

#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderServices.h"

namespace GameEngine::CBTTerrainECS
{

using Engine::Renderer::Material;
using Engine::Renderer::PipelineVariantCache;
using Engine::Renderer::RenderServices;
using Rendering::MaterialKeyword;
using Rendering::VertexAttributeFlags;

const GUID& CBTTerrainMaterialGuid()
{
    static const GUID kGuid = GUID::Derive(GUID{}, "cbt_terrain/default_material");
    return kGuid;
}

MaterialDocument BuildCBTTerrainMaterialDocument()
{
    MaterialDocument doc{};
    doc.materialName = "CBTTerrain/Default";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "CBT/cbt_surface.glsl";
    doc.vertexModifier = "CBT/cbt_vertex_modifier.glsl";
    // Fully-procedural geometry: no vertex buffer. The clamp turns this into
    // CustomVertexShader | HasVertexOutputMod and forces vertexFlags = None.
    doc.customVertexShader = true;
    // One-sided: the vertex modifier draws every facet front-facing from outside the ground
    // (CBT_DrawnCorner), so the pipelines cull back faces and nothing of the ground draws from below it.
    doc.alphaMode = MaterialAlphaMode::Opaque;
    return doc;
}

MaterialKeyword CBTTerrainMaterialKeywords()
{
    // Lit Forward+ (matches the world pass set-0 layout). The inputs are read at the pixel center:
    // the terrain's fields are continuous across its facets (cbt_surface.glsl refuses the centroid).
    return MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL |
           MaterialKeyword::SurfaceInputsAtPixelCenter;
}

const PipelineVariantCache::VariantServeUnit* FindOrRequestCBTPrepassHead(RenderServices& rs, const Material& material,
                                                                          VertexAttributeFlags vertexFlags,
                                                                          MaterialKeyword headKeywords)
{
    return rs.Materials().Variants().FindOrRequestPrepassVariant(
        material, vertexFlags, Rendering::PrimitiveTopology::TriangleList, headKeywords, rs.GetFrontFace());
}

} // namespace GameEngine::CBTTerrainECS
