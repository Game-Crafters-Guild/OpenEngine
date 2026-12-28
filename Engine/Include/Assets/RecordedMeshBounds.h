#pragma once

#include "Mathematics/Geometry.h"
#include "Types/Types.h"

#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace GameEngine
{
class ModelAsset;
namespace Components { struct MeshRenderer; }

/// The box of one mesh of a model file, recorded when the model was last in memory, so that the size of what a scene
/// draws is known before the file is read. It can describe an older version of the file: it orders loads and gives a
/// ray something to hit, and the bind replaces it.
struct RecordedMeshBounds
{
    uint64 NameHash = 0; // Components::HashMeshName of the mesh's name
    // The box that MeshGPUEntry::bounds has for the mesh: all LOD levels, the bind pose for a skinned mesh.
    Mathematics::BoundingBox Box{{}, {}};
};
// The record is saved as these bytes, little-endian, in the derived cache and in a build's .assetmanifest.
static_assert(sizeof(RecordedMeshBounds) == 32 && std::is_trivially_copyable_v<RecordedMeshBounds>);

/// The derived value (AssetRegistry::SetDerivedValue) that holds a model's boxes, one per mesh in the model's order.
inline constexpr const char* kMeshBoundsDerivedKey = "derived.model.meshBounds";

/// The boxes of the loaded `model`.
std::vector<RecordedMeshBounds> MeshBoundsOf(const ModelAsset& model);

std::string EncodeMeshBounds(std::span<const RecordedMeshBounds> meshes);

/// The boxes in `text`; none when `text` is not a whole number of records.
std::vector<RecordedMeshBounds> DecodeMeshBounds(std::string_view text);

/// The box of the mesh that `renderer` shows, picked as ResolveSubmeshIndex picks it. Null when the record has no such
/// mesh name or the mesh has no size; a name that matches only without its _LOD<N> suffix has no box here.
const Mathematics::BoundingBox* FindMeshBounds(std::span<const RecordedMeshBounds> meshes,
                                               const Components::MeshRenderer& renderer);

} // namespace GameEngine
