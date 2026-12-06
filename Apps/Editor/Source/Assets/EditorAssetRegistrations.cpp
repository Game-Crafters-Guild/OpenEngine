#include "Assets/EditorAssetRegistrations.h"

#include "AssetCore/AssetTypes.h"
#include "Graph/GraphAsset.h"
#include "UI/Assets/UILayoutAsset.h"

namespace GameEngine
{

void RegisterEditorAssetTypes(AssetTypeRegistry& typeRegistry)
{
    if (!typeRegistry.IsAssetTypeRegistered(AssetType::UILayout))
    {
        AssetTypeRegistration uiLayoutReg(
            AssetType::UILayout,
            GetDefaultExtensionsForAssetType(AssetType::UILayout),
            [](const AssetMetadata& md) -> SharedPtr<Asset>
            {
                return std::static_pointer_cast<Asset>(std::make_shared<UILayoutAsset>(md.Guid, md.Path));
            },
            "UI Layout (.uxml/.xml)",
            100);
        (void)typeRegistry.RegisterAssetType(uiLayoutReg);
    }

    if (!typeRegistry.IsAssetTypeRegistered(AssetType::Graph))
    {
        AssetTypeRegistration graphReg(
            AssetType::Graph,
            GetDefaultExtensionsForAssetType(AssetType::Graph),
            [](const AssetMetadata& md) -> SharedPtr<Asset>
            {
                return std::static_pointer_cast<Asset>(std::make_shared<GraphAsset>(md.Guid, md.Path));
            },
            "Node Graph (.graph)",
            100);
        (void)typeRegistry.RegisterAssetType(graphReg);
    }
}

AssetSourceDesc MakeEditorAssetSource(const std::filesystem::path& root)
{
    // Derived identity with no store: the build recreates the mount, so the registry keeps no state
    // for it between sessions. Leaving AuthoritativeDbFile and CacheRoot empty selects this mode.
    AssetSourceDesc source{};
    source.Alias = std::string(kAssetSourceAliasEditor);
    source.Root = root;
    // The mount has no metadata store, so a bind cannot save inferred settings.
    source.InfersTextureImportSettings = false;
    // Icons/ holds the editor's icons and option pictures, UI/ its panel layouts and style sheets.
    source.InterfaceFolders = {"Icons", "UI"};
    return source;
}

} // namespace GameEngine
