#pragma once

#include "Assets/ParserRegistry.h"
#include "Assets/SceneAsset.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace GameEngine
{

class SceneAssetParser final : public AssetParser
{
  public:
    // One parser per scene-text kind: `type` is AssetType::Scene for ".scene" and
    // AssetType::Prefab for ".prefab".
    SceneAssetParser(AssetType type, std::string extension) : m_Type(type), m_Extension(std::move(extension)) {}

    AssetType GetAssetType() const override { return m_Type; }

    std::vector<std::string> GetSupportedExtensions() const override { return {m_Extension}; }

    AssetParseResult Parse(const AssetMetadata& metadata, [[maybe_unused]] AssetManager& assetManager) override
    {
        try
        {
            auto asset = std::make_shared<SceneAsset>(metadata.Guid, metadata.Path, m_Type);
            return AssetParseResult(asset);
        }
        catch (const std::exception& e)
        {
            return AssetParseResult(false, "Failed to create Scene asset: " + std::string(e.what()));
        }
    }

    std::string GetName() const override { return "SceneAssetParser"; }

    int GetPriority() const override { return 30; }

    // One edge per asset reference of an [entity] or [prefab] instance field, per [resource] header and per
    // [include] header; a reference with both a GUID and a path gives two edges. A .prefab's field and
    // [resource] edges are PrefabComponent edges; an [include] edge holds the absolute path the load reads.
    bool ExtractDependencies(const GUID& referrer,
                             const AssetMetadata& metadata,
                             DepEdgeSink& sink) const override;

    // Add to `outNames` every component a .scene or .prefab body assigns a field
    // of: the `Component` of each `Component.field = value` line under an
    // [entity ...] or [prefab ...] instance section, read as ExtractDependencies
    // reads them.
    static void CollectComponentNames(std::string_view body, std::unordered_set<std::string>& outNames);

    // One asset reference of a scene text field: its GUID, its path, or both, as written. A `#id` value
    // reads as its [resource] header's. Both empty for no reference or a null GUID.
    struct AssetReferenceText
    {
        std::string Guid;
        std::string Path;
    };
    // The MeshRenderer fields of one entity, or of one prefab override address, in a .scene or .prefab body.
    struct MeshRendererRecord
    {
        AssetReferenceText Model;
        std::string Primitive; // a `meshPrimitive` name: the entity draws an engine primitive, not a model
        uint32_t MeshId = 0;
        std::string MeshName;
        uint64_t MeshNameHash = 0; // the submesh selector saved as a hash when its name was not known
        AssetReferenceText Material;
    };
    // Every [entity ...] or [prefab ...] instance section of `body` (and every override address in it) that
    // assigns a MeshRenderer model or material, in file order.
    static std::vector<MeshRendererRecord> ReadMeshRendererRecords(std::string_view body);

    // A .scene or .prefab body without the lines of the components `isEditorOnly`
    // names: every `Component.field = value` line of such a component under an [entity ...]
    // or [prefab ...] instance section, and every `-Component`, `+Component` or bare
    // `Component` line, each with or without an override's `address/` in front. On an entity that
    // carries a mark-up (a `Markup` line), its `Name` and `Spline` lines go too: the
    // title is conversation and a path mark-up's spline is its shape. Section headers
    // stay, so every entity, its parent link and its other components survive; every
    // other line is kept byte for byte.
    static std::string StripEditorOnlyComponents(std::string_view body,
                                                 const std::function<bool(std::string_view)>& isEditorOnly);

  private:
    AssetType m_Type;
    std::string m_Extension;
};

} // namespace GameEngine
