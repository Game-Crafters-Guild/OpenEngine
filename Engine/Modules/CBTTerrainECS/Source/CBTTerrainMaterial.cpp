#include "CBTTerrainECS/CBTTerrainMaterial.h"

#include "Engine/Rendering/DepthDrawRecorder.h"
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

MaterialKeyword CBTTerrainProbeFaceMaterialKeywords()
{
    // A probe face's world pass binds no cluster lists, shadow maps or environment cubes. The terrain takes
    // its lighting keywords from that pass, as a mesh does, so it gets the flat ambient term there.
    return MaterialKeyword::SurfaceInputsAtPixelCenter;
}

MaterialKeyword CBTTerrainPrepassHeadKeywords(const std::optional<MaterialKeyword>& worldPassKeywords)
{
    // The vertex stage fetches the geometry (gIdxVis, gVertex from set 2), so the head is the material's depth
    // variant with no fragment stage, never the shared depth pipeline, which knows nothing of the modifier.
    using Engine::Renderer::DepthPassType;
    return Engine::Renderer::ChooseDepthHeadPipeline(Engine::Renderer::ForwardProducerPrepassKeywords(worldPassKeywords),
                                                     DepthPassType::Prepass, /*alphaTest=*/false,
                                                     /*runsVertexModifier=*/true, /*sharedDepthOffered=*/false,
                                                     /*writesReliefDepth=*/false, /*shadesAlongRay=*/false)
        .Keywords;
}

const PipelineVariantCache::VariantServeUnit* FindOrRequestCBTPrepassHead(RenderServices& rs, const Material& material,
                                                                          VertexAttributeFlags vertexFlags,
                                                                          MaterialKeyword headKeywords)
{
    return rs.Materials().Variants().FindOrRequestPrepassVariant(
        material, vertexFlags, Rendering::PrimitiveTopology::TriangleList, headKeywords, rs.GetFrontFace());
}

} // namespace GameEngine::CBTTerrainECS
