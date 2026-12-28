#pragma once

#include "AssetCore/GUID.h"
#include "Assets/SourceFileChange.h"
#include "ECS/Entity.h"
#include "UndoRedo/IEditorCommand.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace GameEngine::ECS { class World; }
namespace GameEngine { struct MaterialDocument; }

namespace GameEngine::Editor
{

// Fills doc.texturePaths[slot] (the path-hash self-heal companion) for any
// texture slot that stores a resolvable project-source GUID but has no path
// companion yet, by looking up the texture's source-relative path from the asset
// registry. Skips embedded ("__embedded:N") refs, non-project textures, and slots
// that already carry a path. Call before serializing a material so a plain
// re-save upgrades a guid-only material into a self-healing [path,guid] one.
void BackfillMaterialTexturePaths(MaterialDocument& doc);

// The whole-file form of a new material, with the path companions back-filled
// (2-space indent). An edit of an existing file goes through
// MaterialRows::WriteMaterialEdit (Editor/Materials/MaterialFile.h).
std::string SerializeMaterialDocumentForSave(const MaterialDocument& doc);

// Captured state for a single texture-slot assignment so the action can be
// undone/redone from outside the function. Filled in by
// AssignTextureToEntityMaterialSlot when an outState pointer is supplied.
struct TextureOnMeshAssignState
{
    ECS::EntityHandle entity{};
    std::string slotKey;
    GUID textureGuid; // texture assigned by the drop (null = clear)

    // MeshRenderer material fields before the assignment.
    GUID prevMaterialGuid;

    // Previous value of doc.textures[slot] on the existing material (empty
    // string if the slot was unset or the material was synthesized fresh).
    std::string prevSlotValue;

    // The create of the .material file that the assignment made because the
    // entity had no resolvable material; null when it made none. Its undo
    // deletes the file, and its redo brings it back under the same GUID.
    std::unique_ptr<IEditorCommand> createdMaterial;

    // MeshRenderer material fields after the assignment.
    GUID newMaterialGuid;

    // What the assignment did to the file of a material that was there.
    SourceFileChange fileChange;
};

// Assigns a texture asset to a named slot on the material referenced by an
// entity's MeshRenderer. Resolves the material via MeshRenderer::materialAssetGuid,
// edits the .material document's textures[slotKey], saves it to disk, reloads the
// asset, clears the shader compile cache for that material, and pushes the new
// texture binding to the runtime Material on the GPU.
//
// When outState is non-null, captures enough state for TextureDropOnMeshCommand
// to undo and redo the operation.
//
// Returns true if the entity had a resolvable material and the assignment was
// applied. Returns false if the entity has no MeshRenderer, no material assigned,
// or the material asset could not be loaded.
bool AssignTextureToEntityMaterialSlot(ECS::World& world,
                                       ECS::EntityHandle entity,
                                       const GUID& textureGuid,
                                       std::string_view slotKey,
                                       TextureOnMeshAssignState* outState = nullptr);

// Same as above, but allows specifying a surface shader override when creating
// a new material (e.g., "Surfaces/standard_pbr_extended.glsl" for PBR with AO).
bool AssignTextureToEntityMaterialSlot(ECS::World& world,
                                       ECS::EntityHandle entity,
                                       const GUID& textureGuid,
                                       std::string_view slotKey,
                                       TextureOnMeshAssignState* outState,
                                       const char* surfaceShaderOverride);

// Sets the MeshRenderer material GUID on the entity. Used by the undo
// command to restore/replay the pointer without touching material documents.
void SetEntityMaterialPointer(ECS::World& world,
                              ECS::EntityHandle entity,
                              const GUID& matGuid);

// Takes the assignment back from the file of the material that the entity had: the whole file while it holds what the
// assignment left, else only the slot. Then reloads the asset and pushes the binding to the GPU. A no-op when the
// entity had no material.
bool RestoreMaterialTextureSlot(const TextureOnMeshAssignState& state);

// Makes the assignment to the material that the entity had again, and records in the state what that did to the file.
// Then reloads the asset and pushes the binding to the GPU. A no-op when the entity had no material.
bool ReplayMaterialTextureSlot(TextureOnMeshAssignState& state);

} // namespace GameEngine::Editor
