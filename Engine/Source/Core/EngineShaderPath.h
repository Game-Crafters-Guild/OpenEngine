#pragma once
#include "Assets/AssetManager.h"
#include "../Assets/AssetPathSyntax.h"
#include "FileSystem/Content/ContentSources.h"
#include "Logger/Logger.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Types/PathUtils.h"
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_set>

namespace GameEngine::Detail
{
// Logs one line per shader name that resolves to nothing: the place asked and the spelling of a game's file.
// Render and material-compile threads call it, so the seen-set has its own mutex. The set is bounded by the
// number of distinct shader names.
inline void ReportShaderNotFound(const std::filesystem::path& name, const std::string& place,
                                 const std::filesystem::path& nameInSource)
{
    static std::mutex reportedMutex;
    static std::unordered_set<std::string> reported;
    const std::string text = PathToUtf8(name);
    {
        std::lock_guard<std::mutex> lock(reportedMutex);
        if (!reported.insert(text).second)
            return;
    }
    Logger::Log::Warning("Shader '{}' is not found: {}. A plain name is the engine's shader; a game names its own "
                         "with its source, as 'project:{}'.",
                         text, place, PathToUtf8(nameInSource.relative_path()));
}

// The meaning of a shader name in a render pipeline and in an engine pass, for the Editor, the Player, and an export.
// A prefixed name ('project:Shaders/x') is the file of that source. A plain name is the engine's file: in the
// 'editor' mount if there is one, else in the project mount, where an export puts the engine's shaders.
// Only one place is asked. A second probe after a miss can find a stale shader of a sibling project, and on the
// web it touches OPFS from the main thread, which can block boot. Materials use ShaderComposer's own order.
inline std::filesystem::path ResolveEngineShaderPath(AssetManager& am, const std::filesystem::path& relativePath)
{
    std::string sourceAlias;
    std::filesystem::path sourcePath;
    const bool hasSource = AssetPathSyntax::TrySplitAssetSourcePrefix(relativePath, sourceAlias, sourcePath);
    if (!hasSource)
    {
        sourcePath = relativePath;
        sourceAlias = am.IsSourceMounted(kAssetSourceAliasEditor) ? kAssetSourceAliasEditor : kAssetSourceAliasProject;
    }
    const std::filesystem::path resolved = am.ResolveAssetPath(sourcePath, sourceAlias);
    if (!resolved.empty() && FileSystem::ContentOrDiskHasFile(resolved))
        return resolved;
    ReportShaderNotFound(relativePath,
                         resolved.empty() ? "no asset source is mounted as '" + sourceAlias + "'"
                                          : "'" + PathToUtf8(resolved) + "' holds no such file",
                         sourcePath);
    return {};
}

// ShaderReflect where the build stages it: in the Tools folder next to the Apps
// folder that holds the executable (bin/<Config>/Tools beside bin/<Config>/Apps,
// through an app bundle too). Empty when no such file exists, as for a packaged
// game, which ships no tools.
inline std::filesystem::path FindStagedShaderReflect(const std::filesystem::path& executableDirectory)
{
#if defined(_WIN32)
    constexpr const char* kShaderReflectFile = "ShaderReflect.exe";
#else
    constexpr const char* kShaderReflectFile = "ShaderReflect";
#endif
    for (std::filesystem::path directory = executableDirectory; directory.has_relative_path();
         directory = directory.parent_path())
    {
        if (directory.filename() != "Apps")
            continue;
        const std::filesystem::path tool = directory.parent_path() / "Tools" / kShaderReflectFile;
        std::error_code ec;
        return std::filesystem::is_regular_file(tool, ec) ? tool : std::filesystem::path{};
    }
    return {};
}

// What to rebuild when a shader package of another format version is refused,
// chosen by the source its name selects, parsed as ResolveEngineShaderPath parses
// it: unprefixed names and the editor source are the build's staged packages,
// rebuilt by the CompileShaderPkgs target; a project or other source, or an
// absolute path, is a package its owner cooks with ShaderReflect, named by the
// path the build staged it at beside `executableDirectory` when it is there.
// EngineCore installs it, with the running executable's directory, as the
// package loaders' rebuild action (Rendering::SetShaderPackageRebuildAction).
inline std::string ShaderPackageRebuildAction(const std::string& packageName,
                                              const std::filesystem::path& executableDirectory)
{
    std::string sourceAlias;
    std::filesystem::path sourcePath;
    const bool hasSource = AssetPathSyntax::TrySplitAssetSourcePrefix(packageName, sourceAlias, sourcePath);
    const bool enginePackage = hasSource ? sourceAlias == kAssetSourceAliasEditor
                                        : !std::filesystem::path(packageName).is_absolute();
    const std::string resolved = PathToUtf8(Rendering::ResolveShaderPkgPath(packageName));
    if (enginePackage)
        return "Rebuild the staged shader packages with build target CompileShaderPkgs "
               "to replace \"" + resolved + "\".";
    const std::filesystem::path shaderReflect = FindStagedShaderReflect(executableDirectory);
    const std::string tool = shaderReflect.empty()
                                 ? std::string("this SDK's ShaderReflect")
                                 : "this SDK's ShaderReflect \"" + PathToUtf8(shaderReflect) + "\"";
    return "Rebuild this package from its shader sources with " + tool +
           " (--vs/--fs/--cs <compiled-stage-files> --out \"" + resolved + "\").";
}

} // namespace GameEngine::Detail
