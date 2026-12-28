#include "EditorContextMenu/MenuIconPreload.h"

#include "AssetCore/Asset.h"
#include "AssetCore/PathNormalization.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace GameEngine::MenuIcons
{

void PreloadEditorIconAssets()
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path root = assets.GetRegistry().GetSourceRoot(kAssetSourceAliasEditor);
    uint32_t requested = 0;
    for (const GUID& guid : assets.GetRegistry().GetAssetsByType(AssetType::Texture))
    {
        AssetMetadata meta{};
        if (!assets.GetRegistry().TryGetAssetMetadata(guid, meta))
            continue;

        // The editor's own icon folder, not the project's textures: a project
        // can hold gigabytes of them and none of it reaches a menu row.
        std::string relative;
        if (!AssetPaths::TryMakeCanonicalRelativePath(root, meta.Path, relative) || !relative.starts_with("Icons/"))
            continue;

        if (const SharedPtr<Asset> loaded = assets.GetAsset(guid);
            loaded && loaded->IsLoaded() && !loaded->HasFailed())
            continue;

        assets.LoadAsset(guid, AssetLoadResultCallback{}, AssetLoadPriority::Low);
        ++requested;
    }

    if (requested > 0)
        Logger::Log::Info("Menu icons: requested {} editor icon assets", requested);
}

} // namespace GameEngine::MenuIcons
