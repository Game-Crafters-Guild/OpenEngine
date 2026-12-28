#include "Projects/ProjectStartupScene.h"

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Core/Application.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Build/GameConfig.h"
#include "FileSystem/MarkedCopy.h"
#include "Logger/Logger.h"
#include "Platform/UnfinishedCopyMarker.h"
#include "Scene/SceneBackupRecovery.h"
#include "Types/PathUtils.h"

#include <format>
#include <system_error>

namespace GameEngine::Editor
{

namespace fs = std::filesystem;

namespace
{

// Spelled with the casing on disk, so two spellings of one file compare equal.
fs::path CanonicalPath(const fs::path& path)
{
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(path, ec);
    return (ec ? path : canonical).lexically_normal();
}

} // namespace

std::string DescribeUnopenableProject(const std::filesystem::path& project)
{
    switch (FileSystem::ReadCopyMarker(project))
    {
    case FileSystem::CopyMarker::Whole:
        return std::format("\"{}\" is a copy that did not finish, so files of the project can be missing. If another tab "
                           "imports it now, wait for that tab. Else delete it in the project picker, delete the file "
                           "\"{}\" from the source folder when it is there, then import the project again. The web "
                           "editor copies its sample project again when the page loads.",
                           PathToNativeUtf8(project), Platform::kUnfinishedCopyMarker);
    case FileSystem::CopyMarker::Unreadable:
        return std::format("\"{}\" does not open, because the editor cannot read \"{}\" in it and cannot tell if the "
                           "copy of this project finished. Nothing was changed. In the web editor, load the page "
                           "again. If this notice stays, the browser does not give the file any more: delete the "
                           "project in the project picker, which deletes all its files. The web editor copies its "
                           "sample project again when the page loads. On the desktop, make sure that you can read the "
                           "folder. If you know that the project is whole, delete the file.",
                           PathToNativeUtf8(project), Platform::kUnfinishedCopyMarker);
    case FileSystem::CopyMarker::None:
        break;
    }
    const std::filesystem::path table = project / kDefaultAssetDatabaseFile;
    if (AssetDatabase::AssetStore_TextJsonl::IsFileOfNewerVersion(table))
        return AssetDatabase::AssetStore_TextJsonl::DescribeNewerVersion(table);
    return {};
}

std::string DescribeNestedProjectStartupScene(const SettingsStore& settings)
{
    const nlohmann::json& json = settings.Json();
    const auto project = json.find("project");
    if (project == json.end() || !project->is_object() || !project->contains("startupScene"))
        return {};
    return std::format("'{}' names the startup scene in a nested \"project\": {{ \"startupScene\" }} object, "
                       "which the editor does not read; use the top-level key \"{}\"",
                       PathToNativeUtf8(settings.GetFilePath()), kProjectStartupSceneKey);
}

std::string ReadProjectStartupScene(const SettingsStore& settings)
{
    const std::string nestedFix = DescribeNestedProjectStartupScene(settings);
    if (!nestedFix.empty())
        Logger::Log::Warning("Editor: {}", nestedFix);
    std::string startupScene;
    settings.TryGetString(kProjectStartupSceneKey, startupScene);
    return startupScene;
}

std::optional<fs::path> ResolveNamedScene(const fs::path& assetsRoot, const std::string& assetRelative,
                                          const char* source)
{
    if (assetRelative.empty())
        return std::nullopt;
    const fs::path canonicalAssetsRoot = CanonicalPath(assetsRoot);
    const fs::path named = PathFromUtf8IfValid(assetRelative).value_or(fs::path());
    const fs::path absolute = CanonicalPath(canonicalAssetsRoot / named);
    std::error_code ec;
    if (named.empty() || named.is_absolute() || RelativePathUnderRoot(absolute, canonicalAssetsRoot).empty() ||
        !IsSceneFilePath(absolute) || !fs::is_regular_file(absolute, ec))
    {
        Logger::Log::Warning("Editor: the project's {} '{}' is not a scene file under '{}'; skipping it",
                             source, assetRelative, PathToNativeUtf8(canonicalAssetsRoot));
        return std::nullopt;
    }
    return absolute;
}

std::optional<fs::path> ResolveProjectStartupScene(const fs::path& projectRoot,
                                                   const ProjectStartupSceneCandidates& candidates)
{
    const fs::path assetsRoot = CanonicalPath(projectRoot / "Assets");

    if (!candidates.GlobalBuildScenes.empty())
    {
        if (auto scene = ResolveNamedScene(assetsRoot, candidates.GlobalBuildScenes.front(),
                                           "first build scene"))
            return scene;
    }
    if (auto scene = ResolveNamedScene(assetsRoot, candidates.StartupScene, kProjectStartupSceneKey))
        return scene;

    for (const fs::path& recent : candidates.RecentScenes)
    {
        const fs::path absolute = CanonicalPath(recent);
        std::error_code ec;
        if (!RelativePathUnderRoot(absolute, assetsRoot).empty() && IsSceneFilePath(absolute) &&
            fs::is_regular_file(absolute, ec))
            return absolute;
    }
    return std::nullopt;
}

std::string FindNewProjectStartupScene(const fs::path& projectRoot)
{
    const fs::path assetsRoot = CanonicalPath(projectRoot / "Assets");
    std::error_code ec;

    const fs::path gameConfigPath = projectRoot / "game.config";
    if (fs::is_regular_file(gameConfigPath, ec))
    {
        const GameConfig config = LoadGameConfig(gameConfigPath);
        if (ResolveNamedScene(assetsRoot, config.startupScene, "game.config startupScene"))
            return PathToUtf8(PathFromUtf8(config.startupScene));
    }

    fs::path onlyScene;
    for (fs::recursive_directory_iterator it(assetsRoot, ec), end; !ec && it != end; it.increment(ec))
    {
        if (!it->is_regular_file(ec) || !IsSceneFilePath(it->path()))
            continue;
        if (!onlyScene.empty())
            return {};
        onlyScene = it->path();
    }
    return onlyScene.empty() ? std::string{}
                             : PathToUtf8(RelativePathUnderRoot(CanonicalPath(onlyScene), assetsRoot));
}

} // namespace GameEngine::Editor
