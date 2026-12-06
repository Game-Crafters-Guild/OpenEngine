#pragma once

#include "Engine/Build/MaterialVariantCookTool.h"

#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine
{

/// A material as a shipped draw names it: its identity key as the cook names it (MaterialSourceIdentityKey under
/// the cook's roots), or ImportedMeshMaterialName for a material embedded in a model.
struct MeshLayoutMaterial
{
    std::string Material;
    bool IgnoresVertexColor = false;
};

/// One shipped mesh drawn with one material. `MeshLayout` is MeshVertexFlags of the mesh: None when the registry
/// makes the mesh no entry.
struct ShippedMeshDraw
{
    MeshLayoutMaterial Material;
    Rendering::VertexAttributeFlags MeshLayout{};
};

/// The extra layouts of `draws`: each mesh layout that is not None and not one of kPrewarmMeshLayouts, sorted,
/// each once. A material marked to ship always can draw on each of them.
std::vector<Rendering::VertexAttributeFlags> ShippedExtraMeshLayouts(const std::vector<ShippedMeshDraw>& draws);

/// The pairs the cook needs beyond kPrewarmMeshLayouts: each draw's layout as its material draws it
/// (MaterialVertexFlags), and each of `alwaysShipped` on every layout of ShippedExtraMeshLayouts. Sorted, each once.
std::vector<MeshLayoutPair> ShippedMeshLayoutPairs(const std::vector<ShippedMeshDraw>& draws,
                                                   const std::vector<MeshLayoutMaterial>& alwaysShipped);

/// Writes `pairs` to `path`, one line for each pair, in the form ReadMeshLayoutPairsFile reads. False, with
/// `error` naming the file, when it cannot be written.
bool WriteMeshLayoutPairs(const std::filesystem::path& path, const std::vector<MeshLayoutPair>& pairs,
                          std::string& error);

} // namespace GameEngine
