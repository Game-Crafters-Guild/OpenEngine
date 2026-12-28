#pragma once

#include "Editor/EditorPaths.h"
#include "Scene/SceneBackupRecovery.h"
#include "ScopedDeepTempDir.h"
#include "SharedEditorEngineTest.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "FileSystem/FileSystem.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace GameEngine::SceneBackupTests
{

// Removes each backup folder whose manifest records a path in `scratch`, also one that a claim moved aside. A folder that
// stays is offered as the backup of a missing scene to the tests of the next process.
inline void RemoveBackupFoldersOfScratch(const std::filesystem::path& scratch)
{
    const std::string scratchName = PathToUtf8(scratch.filename());
    const std::filesystem::path backups = Editor::GetCurrentEditorProjectPaths().projectEditorRoot / "Backups";
    std::vector<std::filesystem::path> folders;
    std::error_code ec;
    for (const std::filesystem::path& parent : {backups, backups / "Paths"})
    {
        for (auto it = std::filesystem::directory_iterator(parent, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
        {
            std::ifstream manifest(it->path() / "Manifest.json", std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(manifest)), std::istreambuf_iterator<char>());
            if (text.find(scratchName) != std::string::npos)
                folders.push_back(it->path());
        }
        ec.clear();
    }
    for (const std::filesystem::path& folder : folders)
        std::filesystem::remove_all(folder, ec);
}

// Removes every backup in the editor folder of the test program. One that a failed test or an earlier run left is offered
// to the next test as the backup of a missing scene.
inline void RemoveEachBackup()
{
    std::error_code ec;
    std::filesystem::remove_all(Platform::GetExecutablePath().parent_path() / ".Editor" / "Backups", ec);
}

// In characters: a plain Windows file path of this length or more does not open.
inline constexpr std::size_t kPlainPathLimit = 260;

// True when a file or folder is at `path`, also past kPlainPathLimit.
inline bool IsOnDisk(const std::filesystem::path& path)
{
    std::filesystem::path extended;
    std::error_code ec;
    return std::filesystem::exists(FileSystem::SystemPathOf(path, extended), ec);
}

// A project whose root path has `rootLength` characters, the engine's workspace and an asset source while the object
// lives. Its scene ScenePath has a GUID, as the Editor gives a scene in its assets, so its backups are in
// Backups/<GUID>. The tree is removed through the extended-length form, also when a test stops early.
class ScopedDeepProject
{
  private:
    static constexpr std::string_view kSourceAlias = "ge_deep_project";
    TestUtils::ScopedDeepTempDir m_Temp{"ge_deep_project"};
    std::filesystem::path m_PreviousRoot = EngineCore::GetInstance().GetWorkspaceRoot();

  public:
    explicit ScopedDeepProject(std::size_t rootLength)
        : Root(TestUtils::FolderOfLength(m_Temp.Path(), rootLength)), ScenePath(Root / "Deep.scene")
    {
        std::error_code ec;
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(Root), ec);
        EngineCore::GetInstance().SetWorkspaceRoot(Root);
        EditorTesting::MountAssetSource(kSourceAlias, Root);
        AssetMetadata meta{};
        meta.Guid = GUID::Generate();
        meta.Path = ScenePath;
        EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(meta);
    }

    ~ScopedDeepProject()
    {
        EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(ScenePath);
        EditorTesting::UnmountAssetSource(kSourceAlias);
        EngineCore::GetInstance().SetWorkspaceRoot(m_PreviousRoot);
    }

    ScopedDeepProject(const ScopedDeepProject&) = delete;
    ScopedDeepProject& operator=(const ScopedDeepProject&) = delete;

    const std::filesystem::path Root;
    const std::filesystem::path ScenePath;
};

} // namespace GameEngine::SceneBackupTests
