#pragma once

#include "Components/AssetRef.h"
#include "Types/Types.h"

namespace GameEngine::Components { struct MeshRenderer; }

namespace GameEngine::Engine::Renderer { struct ModelRenderResources; }

namespace GameEngine::SplineRecipes
{

// Bind one spawned piece's mesh handle, model GUID and material.
//
// `overrideMaterial` is the piece's own material when set; null leaves the
// material clear, so the piece draws its model's slot material for the submesh.
void BindPieceMaterial(Components::MeshRenderer& renderer,
                       const Engine::Renderer::ModelRenderResources& resources,
                       uint32 submeshIndex,
                       const Components::MaterialRef& overrideMaterial);

} // namespace GameEngine::SplineRecipes
