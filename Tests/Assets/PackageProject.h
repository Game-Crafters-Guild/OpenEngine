#pragma once

#include "AssetCore/PathNormalization.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Packages/PackageMounts.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::PackageTests
{
namespace fs = std::filesystem;

inline void WriteText(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

inline std::string ReadText(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

// A project on one computer, with a package named "town" in its folder. Each start opens the project in a registry of
// its own and closes it. The package keeps its table and its cache from one start to the next.
class PackageProject
{
  public:
    PackageProject()
    {
        fs::create_directories(m_Project);
        WritePackageFile();
    }

    fs::path File(const std::string& name) const { return m_Folder / "Assets" / name; }
    fs::path Table() const { return m_Folder / "AssetDatabase.assetdb"; }
    fs::path Cache() const { return m_Folder / ".Cache"; }
    // The file of the cache with this name, or an empty path.
    fs::path CacheFile(const std::string& name) const
    {
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(Cache()))
        {
            if (entry.path().filename() == name)
                return entry.path();
        }
        return {};
    }

    // The manifest of a version of the package: the GUID and the path of each file.
    void WriteManifest(const std::vector<std::pair<GUID, std::string>>& files) const
    {
        std::string text = "{\"format\":\"assetdb\",\"version\":2}\n";
        for (const auto& [guid, path] : files)
            text += "{\"guid\":\"" + guid.ToString() + "\",\"path\":\"" + path + "\",\"type\":\"Unknown\"}\n";
        WriteText(File(".assetmanifest"), text);
    }

    // The files of the new version follow with Bring.
    void RaiseVersion()
    {
        ++m_Version;
        WritePackageFile();
    }

    // Writes a new file, and not into an old one, as a copy tool and version control do.
    void Bring(const std::string& name, const std::string& text) const
    {
        WriteText(File("Incoming.part"), text);
        fs::create_directories(File(name).parent_path());
        fs::rename(File("Incoming.part"), File(name));
    }

    // Opens the project, runs `body` after the scans, and closes the project.
    template <typename Body>
    void Start(Body&& body)
    {
        const AssetDatabase::AssetDatabasePaths paths =
            AssetDatabase::GetDefaultPathsForAssetRoot(m_Project, {}, {});
        JobSystem::WorkStealingThreadPool pool(2);
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(&pool));
        AssetSourceDesc project{};
        project.Alias = "project";
        project.Root = m_Project;
        project.DerivedIdentity = true;
        project.AuthoritativeDbFile = paths.authoritativeFile;
        project.CacheRoot = paths.cacheRoot;
        project.Priority = 100;
        ASSERT_TRUE(registry.RegisterSource(project));
        ResolvedPackage town;
        town.RootDir = m_Folder;
        town.AssetsDir = m_Folder / "Assets";
        town.Alias = "town";
        town.Priority = 25;
        town.Manifest.Version.Major = m_Version;
        ASSERT_TRUE(registry.RegisterSource(MakeEmbeddedPackageMount(town)));
        registry.WaitForStartupScan("project");
        registry.WaitForStartupScan("town");
        body(registry);
        EXPECT_TRUE(registry.SaveToFile({}));
        registry.Shutdown();
    }

    // Opens the project, runs `body`, and puts the snapshot of the session before back, as a crash after a write of
    // the table does.
    template <typename Body>
    void StartAndCrashAfterAWrite(Body&& body)
    {
        const fs::path snapshot = CacheFile("watcher.snapshot.bin");
        ASSERT_FALSE(snapshot.empty());
        const std::string before = ReadText(snapshot);
        Start(body);
        WriteText(snapshot, before);
    }

    // The names of the package's files, without the manifest.
    std::vector<std::string> Files() const
    {
        std::vector<std::string> names;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(File("")))
        {
            if (entry.path().extension() == ".txt")
                names.push_back(PathToUtf8(entry.path().lexically_relative(File("")).generic_u8string()));
        }
        return names;
    }

    // The same contents as new files, as after a change of branch and back.
    void WriteFilesAgain() const
    {
        for (const std::string& name : Files())
            Bring(name, ReadText(File(name)));
    }

    // Takes what `other` has committed: the table, the manifest and each file with another content. The cache stays.
    void PullFrom(const PackageProject& other)
    {
        m_Version = other.m_Version;
        WritePackageFile();
        for (const std::string& name : Files())
        {
            if (!fs::exists(other.File(name)))
                fs::remove(File(name));
        }
        for (const std::string& name : other.Files())
        {
            const std::string text = ReadText(other.File(name));
            if (!fs::exists(File(name)) || ReadText(File(name)) != text)
                Bring(name, text);
        }
        WriteText(File(".assetmanifest"), ReadText(other.File(".assetmanifest")));
        WriteText(Table(), ReadText(other.Table()));
    }

    // The next starts open a copy of the project folder, with the cache in it.
    void GoOnInACopy()
    {
        const fs::path copy = m_Temp.Path() / "Copy";
        fs::copy(m_Temp.Path() / "Project", copy, fs::copy_options::recursive);
        m_Project = copy / "Assets";
        m_Folder = copy / "Packages" / "Town";
    }

    // What a person does with the files of the package in the editor.
    void Rename(AssetRegistry& registry, const std::string& from, const std::string& to) const
    {
        fs::rename(File(from), File(to));
        EXPECT_TRUE(registry.TryRenameAssetPath(File(from), File(to)));
    }
    void Delete(AssetRegistry& registry, const std::string& name) const
    {
        fs::remove(File(name));
        EXPECT_TRUE(registry.TryUnregisterAssetByPath(File(name)));
    }
    void Save(AssetRegistry& registry, const std::string& name, const std::string& text) const
    {
        WriteText(File(name), text);
        EXPECT_TRUE(registry.RegisterAsset(File(name)));
    }

    // Whether a scene with `guid` in it gets the file.
    bool IsFileOf(const AssetRegistry& registry, const GUID& guid, const std::string& name) const
    {
        AssetMetadata asset;
        std::error_code ec;
        return registry.TryGetAssetMetadata(guid, asset) && fs::equivalent(asset.Path, File(name), ec);
    }

  protected:
    TestUtils::ScopedTempDir m_Temp{TestUtils::MakeUniqueTempDirectory("ge_package_starts")};

  private:
    void WritePackageFile() const
    {
        WriteText(m_Folder / "package.json", std::format("{{\"name\": \"town\", \"version\": \"{}.0.0\"}}\n", m_Version));
    }

    fs::path m_Project = m_Temp.Path() / "Project" / "Assets";
    fs::path m_Folder = m_Temp.Path() / "Project" / "Packages" / "Town";
    int m_Version = 1;
};
} // namespace GameEngine::PackageTests
