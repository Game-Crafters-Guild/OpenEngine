#include "SplineRecipes/SplinePieceMaterial.h"

#include "Components/Rendering/MeshRenderer.h"
#include "Engine/Rendering/ModelRenderSetup.h"

namespace GameEngine::SplineRecipes
{

void BindPieceMaterial(Components::MeshRenderer& renderer,
                       const Engine::Renderer::ModelRenderResources& resources,
                       uint32 submeshIndex,
                       const Components::MaterialRef& overrideMaterial)
{
    // A null override leaves the field clear, so the piece follows its model's slot.
    renderer.materialAssetGuid = overrideMaterial;
    Engine::Renderer::PopulateMeshRenderer(renderer, resources, submeshIndex);
}

} // namespace GameEngine::SplineRecipes
