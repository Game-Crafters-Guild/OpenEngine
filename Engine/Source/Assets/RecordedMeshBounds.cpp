#include "Assets/RecordedMeshBounds.h"

#include "Assets/MeshLODGeometry.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <optional>

namespace GameEngine
{
static_assert(std::endian::native == std::endian::little, "RecordedMeshBounds is saved as its little-endian bytes");

namespace
{
// False for a mesh without geometry and for the values of a damaged record.
bool HasSize(const Mathematics::BoundingBox& box)
{
    const Mathematics::Vector3 corner = box.center + box.halfExtents;
    return box.Radius() > 0.0f && std::isfinite(box.Radius()) && std::isfinite(corner.x) && std::isfinite(corner.y) &&
           std::isfinite(corner.z);
}
} // namespace

std::vector<RecordedMeshBounds> MeshBoundsOf(const ModelAsset& model)
{
    std::vector<RecordedMeshBounds> meshes;
    meshes.reserve(model.GetMeshCount());
    for (const Mesh& mesh : model.GetMeshes())
    {
        RecordedMeshBounds& recorded = meshes.emplace_back();
        recorded.NameHash = Components::HashMeshName(mesh.Name);
        if (const MeshLODGeometry geometry = ResolveMeshLODGeometry(mesh); geometry.LevelCount != 0)
            recorded.Box = geometry.Bounds;
    }
    return meshes;
}

std::string EncodeMeshBounds(std::span<const RecordedMeshBounds> meshes)
{
    return Base64Encode({reinterpret_cast<const std::uint8_t*>(meshes.data()), meshes.size_bytes()});
}

std::vector<RecordedMeshBounds> DecodeMeshBounds(std::string_view text)
{
    const std::optional<std::vector<std::uint8_t>> bytes = Base64Decode(text);
    if (!bytes || bytes->empty() || bytes->size() % sizeof(RecordedMeshBounds) != 0)
        return {};
    std::vector<RecordedMeshBounds> meshes(bytes->size() / sizeof(RecordedMeshBounds));
    std::memcpy(meshes.data(), bytes->data(), bytes->size());
    return meshes;
}

const Mathematics::BoundingBox* FindMeshBounds(std::span<const RecordedMeshBounds> meshes,
                                               const Components::MeshRenderer& renderer)
{
    if (meshes.empty())
        return nullptr;
    const RecordedMeshBounds* shown = &meshes.front();
    if (renderer.meshId != 0)
    {
        if (renderer.meshId < meshes.size())
            shown = &meshes[renderer.meshId];
    }
    else if (renderer.MeshNameId != 0 && meshes.size() > 1)
    {
        const auto named = std::ranges::find(meshes, renderer.MeshNameId, &RecordedMeshBounds::NameHash);
        if (named == meshes.end())
            return nullptr;
        shown = &*named;
    }
    return HasSize(shown->Box) ? &shown->Box : nullptr;
}

} // namespace GameEngine
