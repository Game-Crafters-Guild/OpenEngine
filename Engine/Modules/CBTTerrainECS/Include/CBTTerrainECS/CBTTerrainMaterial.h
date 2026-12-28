#pragma once

#include "AssetCore/GUID.h"
#include "Engine/Rendering/PipelineVariantCache.h" // VariantServeUnit is a nested type
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <optional>

namespace GameEngine::Engine::Renderer
{
class Material;
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::CBTTerrainECS
{

/// The built-in CBT terrain material, in one place for its two consumers:
/// CBTRenderFeature registers it at runtime, and MaterialVariantCook cooks its
/// variants offline so a compiler-less runtime (web) can still draw the terrain.
/// Both must agree byte-for-byte on the document and keywords — the shader cache
/// is keyed on the composed source and the variant key.

/// Stable derived GUID for the terrain material (not a real asset GUID).
const GUID& CBTTerrainMaterialGuid();

/// The material document the feature registers: StandardPBR lighting over the CBT
/// surface shader, with a fully procedural vertex stage (no vertex buffer — the
/// clamp turns customVertexShader into CustomVertexShader | HasVertexOutputMod and
/// forces vertexFlags = None, which is why the cook cannot use the default variant
/// table and must name its variants explicitly).
MaterialDocument BuildCBTTerrainMaterialDocument();

/// The pass keywords the feature registers with: lit Forward+ with shadows and IBL.
Rendering::MaterialKeyword CBTTerrainMaterialKeywords();

/// The keywords of the probe face material: none of the lighting keywords. A variant ORs the material's
/// keywords into its pass keywords, so the face's world pass alone decides the light, as for a mesh there.
Rendering::MaterialKeyword CBTTerrainProbeFaceMaterialKeywords();

/// The pass keywords of the terrain's camera prepass head in a view whose world pass has `worldPassKeywords`
/// (none when the view recorded no world pass). The feature draws the head with them, and the cook cooks them.
Rendering::MaterialKeyword CBTTerrainPrepassHeadKeywords(
    const std::optional<Rendering::MaterialKeyword>& worldPassKeywords);

/// The camera prepass head of the terrain draw: the material's depth variant with no fragment stage,
/// culled with the renderer's front face, as the color draw is. Null while the variant compiles.
const Engine::Renderer::PipelineVariantCache::VariantServeUnit* FindOrRequestCBTPrepassHead(
    Engine::Renderer::RenderServices& rs, const Engine::Renderer::Material& material,
    Rendering::VertexAttributeFlags vertexFlags, Rendering::MaterialKeyword headKeywords);

} // namespace GameEngine::CBTTerrainECS
