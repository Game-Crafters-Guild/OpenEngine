#pragma once

#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Components
{
struct ParticleRenderer;
}

namespace GameEngine::Particles
{
struct ParticleSheet;

/// The surface shader every particle material draws with.
inline constexpr std::string_view kParticleSurfaceShader = "Surfaces/particle_surface.glsl";

/// The Emissive Exposure Weight of an unlit particle when no Unlit material authors one: its color and emission
/// keep one screen brightness at every exposure.
inline constexpr float kDefaultUnlitParticleExposureWeight = 0.0f;

/// The texture keys the particle surface declares, resolved from the shader roots that `assets` mounts (the roots
/// a material's registration reads). Empty when the surface does not resolve. The roots are read again only when
/// the mounted sources of `assets` change.
std::vector<std::string> ParticleSurfaceTextureKeys(const AssetManager& assets);

/// The renderer with the cells of `sheet` applied: under Lit lighting the sheet's color texture replaces the
/// texture, and its grid the columns, rows and frame count. Unlit, or with no sheet, the renderer is unchanged.
Components::ParticleRenderer WithParticleSheetCells(const Components::ParticleRenderer& renderer,
                                                    const ParticleSheet* sheet);

/// The material an emitter's particles draw with: `source` or the procedural smoke, with the renderer and the Lit
/// renderer's `sheet` (or null) applied. A key of `source` outside `surfaceTextureKeys` (the particle surface's keys)
/// is dropped, so another surface's material draws without a warning; empty keeps every key.
MaterialDocument BuildParticleRenderMaterialDocument(const Components::ParticleRenderer& renderer,
                                                     const ParticleSheet* sheet, const MaterialDocument* source,
                                                     std::span<const std::string> surfaceTextureKeys = {});

/// One document for every shader program BuildParticleRenderMaterialDocument can ask for (each lighting, packing,
/// texture and emission texture). An emitter's values and textures change no program, so a runtime without a shader
/// compiler draws every emitter from these cooked shapes.
std::vector<MaterialDocument> ParticleRenderMaterialShapes();

/// The pass keywords every particle draw command carries: the sprite and the assigned meshes are
/// mesh-backed instanced draws. The late transparent pass adds its own lighting keywords.
inline constexpr Rendering::MaterialKeyword kParticleDrawKeywords = Rendering::MaterialKeyword::Instanced;

/// One shader variant the renderer asks a particle render material for: the pass keywords and the
/// vertex layout of the mesh it binds.
struct ParticleRenderVariant
{
    const char* Name;
    Rendering::MaterialKeyword PassKeywords;
    Rendering::VertexAttributeFlags VertexFlags;
};

/// Every variant the renderer draws a ParticleRenderMaterialShapes() document with, so the variant cook
/// cooks these and nothing else: the keyword-less base registration builds before the material can draw,
/// and the late transparent pass of the shipped pipelines (ForwardPlus, Shadows, with and without IBL, with
/// and without the reactive mask of a view that resolves with TAA) over kParticleDrawKeywords, on the
/// sprite's layout (with tangents) and a mesh particle's (with or without). Declared, not derived: a
/// pipeline whose transmissive pass carries another keyword set, or a mesh particle with another layout,
/// asks for a variant no cook produced, and a runtime without a shader compiler refuses that draw by name.
std::span<const ParticleRenderVariant> ParticleRenderVariants();
} // namespace GameEngine::Particles
