#include "DebugServer/OpenAssetPath.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "DebugServer/DebugServerReply.h"
#include "Editor/Registries/AssetOpenerRegistry.h"
#include "Graph/GraphKindChrome.h"
#include "Panels/Scribe/ScribePanel.h"
#include "Types/PathUtils.h"

#include <string>
#include <string_view>
#include <system_error>

namespace GameEngine::Editor
{
namespace
{

bool IsAnimationAssetExtension(std::string_view extension)
{
    return extension == ".anim" || extension == ".animation" || extension == ".fbx" || extension == ".gltf" ||
           extension == ".glb" || extension == ".timeline" || extension == ".clipset";
}

} // namespace

std::filesystem::path ResolveOpenAssetPath(const AssetManager& assetManager, const std::filesystem::path& path)
{
    if (path.empty())
        return {};
    if (path.is_absolute())
        return path.lexically_normal();
    return assetManager.ResolveAssetPath(path);
}

nlohmann::json DispatchOpenAssetRequest(const nlohmann::json& params,
                                        const AssetManager& assetManager,
                                        const AssetOpenerRegistry& assetOpeners,
                                        const OpenAssetHandlers& handlers)
{
    if (!params.is_object() || !params.contains("path") || !params["path"].is_string())
        return RefuseRequest("Provide path");

    const std::string requestedPath = params["path"].get<std::string>();
    if (requestedPath.empty())
        return RefuseRequest("Provide path");

    const std::filesystem::path path = ResolveOpenAssetPath(assetManager, PathFromUtf8(requestedPath));
    if (path.empty())
        return RefuseRequest("Cannot resolve asset path: " + requestedPath);

    const std::string ext = LowerCaseExtension(path);

    if (IsAnimationAssetExtension(ext))
    {
        return handlers.OpenAnimation ? handlers.OpenAnimation(path, ext)
                                      : RefuseRequest("Animation panel not found");
    }

    if (ExtensionOpensInGraphPanel(ext))
    {
        return handlers.OpenGraph ? handlers.OpenGraph(path, ext)
                                  : RefuseRequest("Graph panel failed to open asset");
    }

    if (GetAssetTypeFromExtension(ext) == AssetType::AiStateTree)
    {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec)
            return RefuseRequest("Asset file not found: " + PathToNativeUtf8(path));
        if (!assetOpeners.Open(path))
            return RefuseRequest("No opener is registered for .scribe files");
        return nlohmann::json{{"ok", true}, {"path", PathToNativeUtf8(path)}, {"panel", kScribePanelId}};
    }

    return RefuseRequest("Unsupported asset type: " + ext);
}

} // namespace GameEngine::Editor
