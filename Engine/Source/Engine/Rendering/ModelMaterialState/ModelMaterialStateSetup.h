#pragma once

// Model material state and drawn-material resolution helpers shared inside the engine library.

#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Engine/Rendering/MeshGPURegistry.h"

#include <memory>
#include <span>
#include <vector>

namespace GameEngine
{
class ModelAsset;

namespace Engine::Renderer
{
class RenderServices;

// Builds each submesh's follow material from `slotMaterials`, or null when a submesh names no file
// material.
std::vector<GUID> BuildModelFollowMaterials(const ModelAsset& model, std::span<const GUID> slotMaterials);

// Returns the material `meshRenderer` draws: its own, else `followMaterial`, else null.
// Inline because the extraction path reads DrawnMaterialGuid per record.
inline GUID DrawnMaterialGuid(const Components::MeshRenderer& meshRenderer, const GUID& followMaterial)
{
    return meshRenderer.materialAssetGuid.IsNull() ? followMaterial : meshRenderer.materialAssetGuid.ToGuid();
}

// Returns the material `meshRenderer` draws from `entry`, an entry of `registry`: its own, else the
// entry's follow material, else null. Inline because the extraction path reads it per record.
inline GUID DrawnMaterialGuid(const Rendering::MeshGPURegistry& registry,
                              const Components::MeshRenderer& meshRenderer, const Rendering::MeshGPUEntry* entry)
{
    if (!meshRenderer.materialAssetGuid.IsNull())
        return meshRenderer.materialAssetGuid.ToGuid();
    return entry ? registry.FollowMaterialOf(*entry) : GUID::Null();
}

// Converts the model's file materials, resolves its slot table, and keeps the result on the mesh
// registry, which writes each submesh entry's FollowMaterial. The meshes must be registered.
std::shared_ptr<const Rendering::ModelMaterialState> KeepModelMaterialState(RenderServices& renderServices,
                                                                            const GUID& modelGuid,
                                                                            const ModelAsset& model);

// Registers the assigned slot materials that are resident; the resolve service requests the others.
void RegisterResidentSlotMaterials(RenderServices& renderServices, const Rendering::ModelMaterialState& state);

} // namespace Engine::Renderer
} // namespace GameEngine
