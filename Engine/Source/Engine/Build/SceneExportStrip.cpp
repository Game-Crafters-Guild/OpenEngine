#include "Engine/Build/SceneExportStrip.h"

#include "Assets/Parsers/SceneAssetParser.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/EditorOnlyComponentNames.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/PathUtils.h"

#include <fstream>
#include <functional>
#include <string_view>

namespace GameEngine
{
namespace
{
bool StripStagedScene(const std::filesystem::path& stagedFile, const EditorOnlyComponentNames& editorOnly,
                      std::string& error)
{
    String authored;
    if (!ReadFileTextShared(stagedFile, authored))
    {
        error = "cannot read the staged scene to strip its editor-only components";
        return false;
    }

    const std::string exported = SceneAssetParser::StripEditorOnlyComponents(
        authored, [&editorOnly](std::string_view component) { return editorOnly.Contains(component); });
    if (exported == authored)
        return true;

    std::ofstream out(stagedFile, std::ios::binary | std::ios::trunc);
    out.write(exported.data(), static_cast<std::streamsize>(exported.size()));
    if (!out)
    {
        error = "cannot write the staged scene without its editor-only components";
        return false;
    }
    return true;
}
} // namespace

bool StripEditorOnlyComponentsFromStagedScenes(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                                               const EditorOnlyComponentNames& editorOnly,
                                               const std::function<bool()>& cancelRequested, std::string& error)
{
    error.clear();
    for (const auto& entry : manifest.entries)
    {
        if (cancelRequested && cancelRequested())
            return false;
        if (entry.type != AssetType::Scene && entry.type != AssetType::Prefab)
            continue;
        std::string reason;
        if (!StripStagedScene(contentRoot / entry.outputPath, editorOnly, reason))
        {
            error = PathToUtf8(entry.outputPath) + ": " + reason;
            return false;
        }
    }
    return true;
}
} // namespace GameEngine
