#include "Assets/EditorAssetRegistrations.h"

#include "AssetCore/AssetTypes.h"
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
            100);
        (void)typeRegistry.RegisterAssetType(uiLayoutReg);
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
