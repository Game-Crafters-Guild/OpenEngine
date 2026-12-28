// The asset registry finds an asset by a key without letter case, and "ß" is "ss" in it. The path of an asset is not
// that key: it has the names of the disk, so it opens the file, and a person reads the names that they gave.

#include "AssetCore/AssetPath.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatchingService.h"
#include "Assets/ModelAsset.h"
#include "FileSystem/FileSystem.h"
#include "TestLinks.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "WatchedFileEvents.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

constexpr bool kIgnoresLetterCase = kDefaultVolumeLetterCase == PathLetterCase::Ignored;

// Text that is a key, or a path of unknown letters, does not compare with an asset's path.
template <typename Left, typename Right>
concept IsCompared = requires(const Left& left, const Right& right) { left == right; };
template <typename Left, typename Right>
concept IsOrdered = requires(const Left& left, const Right& right) { left < right; };
static_assert(IsCompared<AssetPath, AssetPath>);
static_assert(!IsCompared<AssetPath, fs::path> && !IsCompared<fs::path, AssetPath>);
static_assert(!IsCompared<AssetPath, std::string> && !IsCompared<AssetPath, const char*>);
static_assert(!IsOrdered<AssetPath, fs::path>);

void WriteText(const fs::path& file, std::string_view text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

struct ProjectNames
{
    const char* Case;
    std::string_view Project;
    std::string_view Folder;
    std::string_view Stem;
};

constexpr ProjectNames kNames[] = {
    {"Capitals", "My Game", "Big Walls", "Red Paint"},
    // "ß" (U+00DF) in each name.
    {"SharpS", "Gro\xC3\x9F" "es Spiel", "Stra\xC3\x9F" "en", "Wei\xC3\x9F"},
    // "é" as "e" and the accent U+0301. The key has one letter for both.
    {"AccentAsTwoSigns", "Cafe\xCC\x81", "The\xCC\x81" "a", "E\xCC\x81tage"},
};

class AssetNameOnDisk : public testing::TestWithParam<ProjectNames>
{
  protected:
    void SetUp() override { WriteText(m_File, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n"); }

    void TearDown() override
    {
        if (FileWatchingService::GetInstance().IsWatching())
            FileWatchingService::GetInstance().StopWatching();
        m_Manager.reset();
    }

    // Opens the project as the editor does, with a scan of its files.
    void Open()
    {
        m_Manager = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Manager->Initialize(m_Assets, nullptr, m_Project / "AssetDatabase.assetdb",
                                          m_Project / ".Cache" / "AssetDatabase"));
        m_Manager->WaitForStartupScan(kAssetSourceAliasProject);
    }

    // The path of the asset that has the file `file`; an empty path when there is none.
    fs::path PathOf(const fs::path& file) const
    {
        AssetMetadata row;
        const AssetRegistry& registry = m_Manager->GetRegistry();
        return registry.TryGetAssetMetadata(registry.GetAssetGUID(file), row) ? row.Path.OnDisk() : fs::path();
    }

    void RunUntil(const std::function<bool()>& isDone)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!isDone() && std::chrono::steady_clock::now() < end)
        {
            m_Manager->Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    const GameEngine::TestUtils::ScopedTempDir m_Root{
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_name_on_disk")};
    const fs::path m_Project = m_Root.Path() / PathFromUtf8(GetParam().Project);
    const fs::path m_Assets = m_Project / "Assets";
    const fs::path m_Folder = m_Assets / PathFromUtf8(GetParam().Folder);
    const fs::path m_File = m_Folder / PathFromUtf8(std::string(GetParam().Stem) + ".Obj");
    std::unique_ptr<AssetManager> m_Manager;
};

INSTANTIATE_TEST_SUITE_P(Names, AssetNameOnDisk, testing::ValuesIn(kNames),
                         [](const testing::TestParamInfo<ProjectNames>& info) { return std::string(info.param.Case); });

// The second start reads the rows of the first.
TEST_P(AssetNameOnDisk, EachStartGivesTheAssetThePathOfItsFile)
{
    for (const char* start : {"first start", "second start"})
    {
        SCOPED_TRACE(start);
        ASSERT_NO_FATAL_FAILURE(Open());
        const AssetRegistry& registry = m_Manager->GetRegistry();
        const GUID guid = registry.GetAssetGUID(m_File);
        EXPECT_EQ(PathToUtf8(PathOf(m_File)), PathToUtf8(m_File));
        EXPECT_TRUE(fs::exists(PathOf(m_File)));
        EXPECT_EQ(PathToUtf8(registry.FindAssetPath(guid)), PathToUtf8(m_File));
        EXPECT_EQ(registry.GetRegisteredAssetPaths(), std::vector<fs::path>{m_File});
        AssetMetadata row;
        ASSERT_TRUE(registry.TryGetAssetMetadata(guid, row));
        EXPECT_EQ(row.Name, GetParam().Stem);
        EXPECT_EQ(row.Extension, ".obj") << "a type is found by it";
        EXPECT_TRUE(registry.GetMissingAssets().empty()) << "the start looks for the file of each row";
        m_Manager.reset();
    }
}

TEST_P(AssetNameOnDisk, ALoadOpensTheFile)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    const std::string relative = std::string(GetParam().Folder) + "/" + std::string(GetParam().Stem) + ".Obj";
    const GUID guid = m_Manager->ResolveAssetGuid(PathFromUtf8(relative));
    ASSERT_FALSE(guid.IsNull()) << "the control: the project knows the file";

    const auto model = std::dynamic_pointer_cast<ModelAsset>(m_Manager->LoadAssetAsync(guid).get());

    ASSERT_NE(model, nullptr);
    EXPECT_EQ(model->GetMeshCount(), 1u);
    EXPECT_EQ(PathToUtf8(model->GetPath()), PathToUtf8(m_File));
    EXPECT_EQ(model->GetExtension(), ".obj");
}

// A setting and a scene hold this text, so it is UTF-8 whatever the code page of the program is.
TEST_P(AssetNameOnDisk, ThePathInItsSourceHasTheNamesOfTheFileInUtf8)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    const AssetRegistry& registry = m_Manager->GetRegistry();
    const std::string expected = std::string(GetParam().Folder) + "/" + std::string(GetParam().Stem) + ".Obj";
    EXPECT_EQ(registry.GetPathInSource(PathOf(m_File)), expected);
    EXPECT_EQ(registry.GetPathInSource(m_Assets), "") << "a root has no path in itself";
    EXPECT_EQ(registry.GetPathInSource(m_Project / "Outside.obj"), "");
}

// A file that comes while the project is open. The caller can have other letters than the disk.
TEST_P(AssetNameOnDisk, ARegistrationTakesTheNameOfTheFile)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    const fs::path second = m_Folder / "Second.Obj";
    WriteText(second, "v 0 0 0\n");
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(kIgnoresLetterCase ? m_Folder / "SECOND.obj" : second));
    EXPECT_EQ(PathToUtf8(PathOf(second)), PathToUtf8(second));
}

// A program that removes a file and writes it again, and an undo of the removal, use the path of the asset.
TEST_P(AssetNameOnDisk, AFileMadeAgainAtThePathOfItsAssetHasItsFirstName)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    const fs::path path = PathOf(m_File);
    fs::remove(m_File);
    WriteText(path, "v 0 0 0\n");
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator(m_Folder))
        names.push_back(PathToUtf8(entry.path().filename()));
    EXPECT_EQ(names, std::vector<std::string>{PathToUtf8(m_File.filename())});
}

// A rename of the file or of its folder that changes only letter case.
TEST_P(AssetNameOnDisk, ARenameOfLetterCaseAloneGivesTheAssetTheNewName)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    const GUID guid = m_Manager->GetRegistry().GetAssetGUID(m_File);
    const auto model = m_Manager->LoadAssetAsync(guid).get();
    ASSERT_NE(model, nullptr);

    const fs::path file = m_Folder / PathFromUtf8(std::string(GetParam().Stem) + ".OBJ");
    fs::rename(m_File, file);
    ASSERT_TRUE(m_Manager->RenameAssetPath(m_File, file));
    EXPECT_EQ(PathToUtf8(PathOf(file)), PathToUtf8(file));
    EXPECT_EQ(PathToUtf8(model->GetPath()), PathToUtf8(file));

    const fs::path folder = m_Assets / PathFromUtf8("NEW " + std::string(GetParam().Folder));
    fs::rename(m_Folder, folder);
    ASSERT_TRUE(m_Manager->RenameAssetPath(m_Folder, folder));
    const fs::path otherCase = m_Assets / PathFromUtf8("New " + std::string(GetParam().Folder));
    fs::rename(folder, otherCase);
    ASSERT_TRUE(m_Manager->RenameAssetPath(folder, otherCase));
    const fs::path moved = otherCase / file.filename();
    EXPECT_EQ(PathToUtf8(PathOf(moved)), PathToUtf8(moved));
    EXPECT_EQ(PathToUtf8(model->GetPath()), PathToUtf8(moved));
}

// Another program renames the file. The file watcher of each system reports that in its own way.
TEST_P(AssetNameOnDisk, ARenameByAnotherProgramOfLetterCaseAloneGivesTheAssetTheNewName)
{
    // The watcher tells nothing of an .obj file: it takes one for a file of a build.
    const fs::path picture = m_Folder / PathFromUtf8(std::string(GetParam().Stem) + ".Png");
    WriteText(picture, "a picture");
    (void)FileWatchingService::GetInstance().StartWatching();
    ASSERT_NO_FATAL_FAILURE(Open());
    m_Manager->SetHotReloadEnabled(true);
    ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(m_Assets));

    const fs::path file = m_Folder / PathFromUtf8(std::string(GetParam().Stem) + ".PNG");
    fs::rename(picture, file);
    RunUntil([&] { return PathToUtf8(PathOf(file)) == PathToUtf8(file); });
    EXPECT_EQ(PathToUtf8(PathOf(file)), PathToUtf8(file));

    const fs::path folder = m_Assets / PathFromUtf8("Big " + std::string(GetParam().Folder));
    fs::rename(m_Folder, folder);
    RunUntil([&] { return !PathOf(folder / file.filename()).empty(); });
    const fs::path otherCase = m_Assets / PathFromUtf8("BIG " + std::string(GetParam().Folder));
    fs::rename(folder, otherCase);
    const fs::path moved = otherCase / file.filename();
    RunUntil([&] { return PathToUtf8(PathOf(moved)) == PathToUtf8(moved); });
    EXPECT_EQ(PathToUtf8(PathOf(moved)), PathToUtf8(moved));
}

// A setting can hold a path of the project's folder while the project is open through a link to that folder.
TEST(AssetPathInSource, AFileThatIsNamedThroughTheTargetOfALinkHasThePathOfItsSource)
{
    const GameEngine::TestUtils::ScopedTempDir scratch{GameEngine::TestUtils::MakeUniqueTempDirectory("ge_in_source")};
    const fs::path real = scratch.Path() / "Real";
    const fs::path link = scratch.Path() / "Link";
    WriteText(real / "Assets" / "Walls" / "Paint.obj", "v 0 0 0\n");
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, real));
    AssetManager manager;
    ASSERT_TRUE(manager.Initialize(link / "Assets", nullptr, link / "AssetDatabase.assetdb",
                                   link / ".Cache" / "AssetDatabase"));
    manager.WaitForStartupScan(kAssetSourceAliasProject);
    const AssetRegistry& registry = manager.GetRegistry();
    EXPECT_EQ(registry.GetPathInSource(link / "Assets" / "Walls" / "Paint.obj"), "Walls/Paint.obj");
    EXPECT_EQ(registry.GetPathInSource(real / "Assets" / "Walls" / "Paint.obj"), "Walls/Paint.obj");
    EXPECT_EQ(registry.GetPathInSource(real / "Outside.obj"), "");
}

TEST(AssetPath, IsEqualByItsKeyAndKeepsItsName)
{
    const fs::path root = fs::temp_directory_path().root_path();
    const AssetPath file = AssetPath::Absolute(root / "Big Walls" / "." / "Drafts" / ".." / "Red Paint.PNG");
    EXPECT_EQ(file.Shown(), PathToUtf8(root / "Big Walls" / "Red Paint.PNG"));
    EXPECT_EQ(file.OnDisk(), root / "Big Walls" / "Red Paint.PNG");

    const AssetPath otherCase(root / "big walls" / "red paint.png");
    EXPECT_EQ(file == otherCase, kIgnoresLetterCase);
    EXPECT_EQ(file.Key() == otherCase.Key(), kIgnoresLetterCase);
    EXPECT_NE(file, AssetPath(root / "Big Walls" / "Red Paint 2.PNG"));

    const AssetPath sharpS(root / PathFromUtf8("Stra\xC3\x9F" "e.png"));
    EXPECT_EQ(sharpS.Shown(), PathToUtf8(root / PathFromUtf8("Stra\xC3\x9F" "e.png")));
    EXPECT_EQ(sharpS == AssetPath(root / "STRASSE.png"), kIgnoresLetterCase);
    EXPECT_TRUE(AssetPath::Absolute({}).empty());
}

TEST(AssetPath, TakesTheNamesOfTheDiskAndKeepsALinkAboveTheFile)
{
    if (!kIgnoresLetterCase)
        GTEST_SKIP() << "This file system keeps letter case, so a path that finds the file has its name.";
    const GameEngine::TestUtils::ScopedTempDir scratch{GameEngine::TestUtils::MakeUniqueTempDirectory("ge_asset_path")};
    const fs::path real = scratch.Path() / "Real";
    WriteText(real / "Walls" / "Paint.PNG", "x");
    EXPECT_EQ(AssetPath(scratch.Path() / "real" / "WALLS" / "paint.png").WithNameOnDisk().OnDisk(),
              real / "Walls" / "Paint.PNG");
    EXPECT_EQ(AssetPath(real / "walls" / "None.PNG").WithNameOnDisk().OnDisk(), real / "Walls" / "None.PNG");

    std::error_code error;
    fs::create_directory_symlink(real, scratch.Path() / "Link", error);
    if (error)
        GTEST_SKIP() << "This account cannot make a link: " << error.message();
    EXPECT_EQ(AssetPath(scratch.Path() / "Link" / "walls" / "paint.png").WithNameOnDisk().OnDisk(),
              scratch.Path() / "Link" / "Walls" / "Paint.PNG");
}

} // namespace
