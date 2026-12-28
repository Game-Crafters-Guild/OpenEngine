// An open project whose AssetDatabase.assetdb another program writes: git on a change of the branch and on a merge, or
// a second editor. The registry follows the rows of the file, so an asset keeps its GUID and its import settings, and
// nothing of either side is lost. The git tests run the git executable in a scratch repository.

#include <gtest/gtest.h>

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BinaryAsset.h"
#include "Assets/FileWatchingService.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "GitFolder.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LaterFileWrite.h"
#include "NewerAssetTable.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "WatchedFileEvents.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;
using GameEngine::TestUtils::GitFolder;
using namespace GameEngine;

namespace
{
constexpr auto kDeadline = std::chrono::seconds(30);
// Longer than the watcher holds a removed file for its rename.
constexpr auto kQuietTime = std::chrono::milliseconds(1500);
constexpr const char* kTags = "tags";

std::string ReadText(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteText(const fs::path& file, std::string_view text)
{
    fs::create_directories(file.parent_path());
    const GameEngine::TestUtils::LaterFileWrite later(file);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

// The files with the changes that the table did not take, one for each session.
std::vector<fs::path> AllUnsavedRows(const fs::path& project)
{
    std::vector<fs::path> files = FileSystem::ListFilesUnder(project / ".Editor" / "AssetDatabase");
    std::erase_if(files, [](const fs::path& file) { return file.extension() != ".assetdb"; });
    return files;
}

// `table` with a slip in the last line that has the setting `value`: the quote before the value is gone.
std::string WithSlipAt(std::string table, const std::string& value)
{
    table.erase(table.rfind("\"" + value + "\""), 1);
    return table;
}

// The one of the only session, or an empty path.
fs::path UnsavedRows(const fs::path& project)
{
    const std::vector<fs::path> files = AllUnsavedRows(project);
    return files.size() == 1 ? files.front() : fs::path();
}

std::string FileName(int index)
{
    return "Part" + std::to_string(index) + ".png";
}

// One editor on a project folder: Assets/ and the table beside it.
class OpenProject
{
  public:
    explicit OpenProject(const fs::path& project, std::string_view cacheName = ".Cache",
                         FileSystem::FileReadQueue* reads = nullptr)
        : m_Project(project)
    {
        m_IsOpen = m_Assets.Initialize(project / "Assets", reads, project / "AssetDatabase.assetdb",
                                       project / cacheName);
        m_Assets.WaitForStartupScan(kAssetSourceAliasProject);
        m_Assets.SetHotReloadEnabled(true);
    }

    bool IsOpen() const { return m_IsOpen; }
    AssetManager& Assets() { return m_Assets; }
    AssetRegistry& Registry() { return m_Assets.GetRegistry(); }
    fs::path File(const fs::path& relative) const { return m_Project / "Assets" / relative; }
    GUID GuidOf(const fs::path& relative) { return Registry().GetAssetGUID(File(relative)); }

    std::string Tags(const fs::path& relative)
    {
        std::string value;
        return Registry().TryGetMetaValue(File(relative), kTags, value) ? value : "none";
    }

    // Runs frames until `isDone` or the deadline.
    bool RunUntil(const std::function<bool()>& isDone)
    {
        const auto end = std::chrono::steady_clock::now() + kDeadline;
        while (!isDone())
        {
            if (std::chrono::steady_clock::now() > end)
                return false;
            m_Assets.Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

  private:
    fs::path m_Project;
    AssetManager m_Assets;
    bool m_IsOpen = false;
};

// What a save writes for a component of an open scene that uses the asset `guid`.
std::string SavedReference(OpenProject& project, const GUID& guid)
{
    Scene::AssetManagerSceneResolver resolver(project.Assets(), project.File({}),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    Scene::SceneWriteContext save = Scene::SceneWriteContext::WithoutWorld();
    save.Resolver = &resolver;
    save.AssetRoot = project.File({});
    return Scene::FormatAssetReferenceForSave(save, guid, {});
}

class AssetDbBranchChange : public testing::Test
{
  protected:
    void SetUp() override { fs::create_directories(m_Project / "Assets"); }

    void TearDown() override
    {
        if (FileWatchingService::GetInstance().IsWatching())
            FileWatchingService::GetInstance().StopWatching();
        std::error_code ec;
        fs::remove_all(m_Project, ec);
    }

    // Watches the project's files. Returns false when no event arrives.
    // Before the project opens: the file that proves the watcher is a new asset for an open project.
    bool Watch()
    {
        m_Events.emplace(m_Project / "Assets", m_Project / "Assets", -100);
        (void)FileWatchingService::GetInstance().StartWatching();
        return ::TestUtils::WaitUntilWatchingIsArmed(m_Project / "Assets");
    }

    // Runs frames until no file event came for kQuietTime and the project knows each file. When git removes the whole
    // folder Assets, the watcher looks for the new one once a second, so its report can come after the quiet time.
    bool RunUntilQuiet(OpenProject& project)
    {
        int seen = m_Events->Count();
        auto last = std::chrono::steady_clock::now();
        return project.RunUntil(
            [&]
            {
                if (const int now = m_Events->Count(); now != seen)
                {
                    seen = now;
                    last = std::chrono::steady_clock::now();
                }
                return std::chrono::steady_clock::now() - last > kQuietTime &&
                       std::ranges::all_of(FileSystem::ListFilesUnder(m_Project / "Assets"),
                                           [&](const fs::path& file) { return project.Registry().IsAssetRegistered(file); });
            });
    }

    void CloseWatch()
    {
        m_Events.reset();
        FileWatchingService::GetInstance().StopWatching();
    }

    // Writes the table as another program does, with the rows that `edit` leaves.
    void WriteTable(const std::function<void(AssetDatabase::AssetStore_TextJsonl&)>& edit) const
    {
        AssetDatabase::AssetStore_TextJsonl table(nullptr);
        ASSERT_TRUE(table.LoadFromFile(Table(), nullptr));
        edit(table);
        const GameEngine::TestUtils::LaterFileWrite later(Table());
        std::error_code ec;
        fs::remove(Table(), ec);
        AssetDatabase::AssetStore_TextJsonl written(nullptr);
        for (const AssetDatabase::AssetRecord& row : table.EnumerateAssets())
            ASSERT_TRUE(written.UpsertAsset(row, nullptr));
        for (const AssetDatabase::RedirectRecord& redirect : table.EnumerateRedirects())
            ASSERT_TRUE(written.AddRedirect(redirect.from, redirect.to, nullptr));
        ASSERT_TRUE(written.SaveToFile(Table(), nullptr));
    }

    void MoveRow(const GUID& guid, const std::string& path) const
    {
        WriteTable(
            [&](AssetDatabase::AssetStore_TextJsonl& table)
            {
                AssetDatabase::AssetRecord row;
                ASSERT_TRUE(table.TryGetAsset(guid, row));
                row.path = path;
                ASSERT_TRUE(table.UpsertAsset(row, nullptr));
            });
    }

    // A notice registers only a file that the registry does not have (AssetManager::ApplyFileChange).
    static bool RegisterAsTheWatcher(OpenProject& project, const fs::path& file)
    {
        return project.Registry().IsAssetRegistered(project.File(file)) ||
               project.Registry().RegisterAsset(project.File(file), kAssetSourceAliasProject);
    }

    // Opens and closes the project one time. The table is there then, so the next session has a cache of the
    // references, and a delete of a file that nothing names takes its row out of the table.
    void OpenOnce() const
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }

    static bool HasRow(OpenProject& project, const GUID& guid)
    {
        bool hasRow = false;
        EXPECT_TRUE(project.Registry().VisitSourceStoreRecords(
            "project", [&](const AssetDatabase::AssetRecord& row) { hasRow |= row.guid == guid; }));
        return hasRow;
    }

    // The report that a file is gone.
    static void RemoveAsTheWatcher(OpenProject& project, const fs::path& file)
    {
        fs::remove(project.File(file));
        project.Assets().UnregisterAssetPath(project.File(file));
        ASSERT_TRUE(project.GuidOf(file).IsNull());
    }

    // As when a checkout removes a file and writes it later: a periodic save can come between.
    static void RemoveAndWriteAgain(OpenProject& project, const fs::path& file, bool isSavedBetween)
    {
        const std::string bytes = ReadText(project.File(file));
        RemoveAsTheWatcher(project, file);
        if (isSavedBetween)
            ASSERT_TRUE(project.Registry().SaveToFile({}));
        WriteText(project.File(file), bytes);
        ASSERT_TRUE(RegisterAsTheWatcher(project, file));
    }

    // Commits Props/Crate.png with a setting on the branch one, and its move to Moved on the branch two. Barrel.png
    // moves too. The project is on the branch two after that.
    void CommitAMove(GUID& crate)
    {
        m_Git.Init();
        WriteText(m_Project / "Assets" / "Props" / "Crate.png", "crate");
        WriteText(m_Project / "Assets" / "Props" / "Barrel.png", "barrel");
        {
            OpenProject project(m_Project);
            crate = project.GuidOf("Props/Crate.png");
            ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Props/Crate.png"), kTags, "wood"));
        }
        m_Git.CommitAll("one");
        m_Git.Run({"checkout", "-q", "-b", "two"});
        {
            OpenProject project(m_Project);
            fs::create_directories(project.File("Moved"));
            for (const char* name : {"Crate.png", "Barrel.png"})
            {
                fs::rename(project.File(fs::path("Props") / name), project.File(fs::path("Moved") / name));
                ASSERT_TRUE(project.Assets().RenameAssetPath(project.File(fs::path("Props") / name),
                                                             project.File(fs::path("Moved") / name)));
            }
        }
        m_Git.CommitAll("two");
    }

    // The files of ForEachOrderOfNames, and the table before the renames.
    struct Names
    {
        std::string Left;
        std::string Taker;
        std::string Third;
        std::string TableBefore;
    };

    // `Left` moves to `Third`, and `Taker` moves to the name that `Left` had. The project closed after that, so its next
    // start gives each file the GUID of its name, and `Taker` has the GUID that the row of `Left` keeps. The names give
    // the GUIDs, and the GUIDs give the order in which the rows are read.
    void ForEachOrderOfNames(const std::function<void(const Names&)>& check)
    {
        const fs::path root = m_Project;
        std::array files = {"a.png", "b.png", "c.png"};
        do
        {
            const Names names{files[0], files[1], files[2]};
            SCOPED_TRACE(names.Left + " to " + names.Third + ", " + names.Taker + " to " + names.Left);
            m_Project = root / (names.Left + names.Taker);
            CheckNames(names, check);
        } while (std::next_permutation(files.begin(), files.end(), std::less<std::string_view>()));
        m_Project = root;
    }

    void CheckNames(Names names, const std::function<void(const Names&)>& check) const
    {
        WriteText(m_Project / "Assets" / names.Left, "left");
        WriteText(m_Project / "Assets" / names.Taker, "taker");
        {
            OpenProject project(m_Project);
            ASSERT_TRUE(project.Registry().SaveToFile({}));
        }
        names.TableBefore = ReadText(Table());
        {
            OpenProject project(m_Project);
            for (const auto& [from, to] : {std::pair{names.Left, names.Third}, std::pair{names.Taker, names.Left}})
            {
                fs::rename(project.File(from), project.File(to));
                ASSERT_TRUE(project.Assets().RenameAssetPath(project.File(from), project.File(to)));
            }
        }
        check(names);
    }

    static GUID GuidOfName(const std::string& file)
    {
        return AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, file);
    }

    // The name of the file that a reference with `guid` finds, or "none".
    static std::string FileOf(OpenProject& project, const GUID& guid)
    {
        AssetMetadata asset;
        return project.Registry().TryGetAssetMetadata(guid, asset)
                   ? PathToUtf8(asset.Path.OnDisk().filename())
                   : "none";
    }

    // The setting that the row of the file has in the table.
    std::string SavedTags(const std::string& file) const
    {
        AssetDatabase::AssetStore_TextJsonl table(nullptr);
        EXPECT_TRUE(table.LoadFromFile(Table(), nullptr));
        std::string value;
        return table.TryGetKeyValue(table.LookupGuidByPath(file).value_or(GUID::Null()), kTags, value) ? value : "none";
    }

    void RemoveRow(const GUID& guid) const
    {
        WriteTable([&](AssetDatabase::AssetStore_TextJsonl& table) { ASSERT_TRUE(table.RemoveAsset(guid, nullptr)); });
    }

    fs::path Table() const { return m_Project / "AssetDatabase.assetdb"; }

    fs::path m_Project = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetdb_branch");
    const GitFolder m_Git{m_Project};
    std::optional<::TestUtils::FileEventWitness> m_Events;
};

// A project as after a crash, without its lock files. A start makes them again, and Windows can refuse to read a locked
// file.
void CopyWithoutLocks(const fs::path& from, const fs::path& to)
{
    fs::create_directories(to);
    for (const fs::directory_entry& entry : fs::directory_iterator(from))
    {
        const fs::path copy = to / entry.path().filename();
        if (entry.is_directory())
            CopyWithoutLocks(entry.path(), copy);
        else if (entry.path().extension() != ".lock")
            fs::copy_file(entry.path(), copy);
    }
}
} // namespace

TEST_F(AssetDbBranchChange, AMovedFileKeepsItsGuidAndSettingsOnEachCheckout)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    constexpr int kFiles = 500;
    std::vector<GUID> guids;
    m_Git.Init();
    for (int i = 0; i < kFiles; ++i)
        WriteText(m_Project / "Assets" / "Props" / FileName(i), "part " + std::to_string(i));
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.IsOpen());
        for (int i = 0; i < kFiles; ++i)
        {
            guids.push_back(project.GuidOf(fs::path("Props") / FileName(i)));
            ASSERT_FALSE(guids.back().IsNull());
            ASSERT_TRUE(project.Registry().SetMetaValue(project.File(fs::path("Props") / FileName(i)), kTags,
                                                        "part" + std::to_string(i)));
        }
    }
    m_Git.CommitAll("one");
    m_Git.Run({"checkout", "-q", "-b", "two"});
    {
        OpenProject project(m_Project);
        fs::create_directories(project.File("Moved"));
        for (int i = 0; i < kFiles; ++i)
        {
            const fs::path from = project.File(fs::path("Props") / FileName(i));
            const fs::path to = project.File(fs::path("Moved") / FileName(i));
            fs::rename(from, to);
            ASSERT_TRUE(project.Assets().RenameAssetPath(from, to));
        }
    }
    m_Git.CommitAll("two");
    m_Git.Run({"checkout", "-q", "one"});

    {
        ASSERT_TRUE(Watch()) << "the watcher never delivered an event";
        OpenProject project(m_Project);
        ASSERT_TRUE(RunUntilQuiet(project));
        ASSERT_EQ(m_Git.Run({"diff", "-U0"}), "") << "the open project changed a file that nobody edited";
        for (const auto& [branch, folder] : {std::pair{"two", "Moved"}, std::pair{"one", "Props"},
                                             std::pair{"two", "Moved"}, std::pair{"one", "Props"}})
        {
            SCOPED_TRACE(branch);
            m_Git.Run({"checkout", "-q", branch});
            ASSERT_TRUE(RunUntilQuiet(project));
            int kept = 0;
            int withSettings = 0;
            for (int i = 0; i < kFiles; ++i)
            {
                const fs::path file = fs::path(folder) / FileName(i);
                kept += project.GuidOf(file) == guids[i];
                withSettings += project.Tags(file) == "part" + std::to_string(i);
            }
            EXPECT_EQ(kept, kFiles) << "files that kept their GUID";
            EXPECT_EQ(withSettings, kFiles) << "files that kept their settings";
        }
        CloseWatch();
    }
    EXPECT_EQ(m_Git.Run({"status", "--porcelain"}), "") << "the editor changed files of a branch that nobody edited";
}

// A checkout writes the table before the files. A watcher can report a file as removed while the checkout has not
// written it yet, and as created when it has. The file keeps its import settings, and the table stays as git wrote it.
TEST_F(AssetDbBranchChange, AFileReportedRemovedBeforeTheCheckoutWritesItKeepsItsSettings)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    GUID crate;
    CommitAMove(crate);
    {
        OpenProject project(m_Project);
        m_Git.Run({"checkout", "-q", "one"});
        // The first notice reads the table: the rows are at Props again.
        project.Assets().UnregisterAssetPath(project.File("Moved/Barrel.png"));
        ASSERT_EQ(project.Tags("Props/Crate.png"), "wood") << "the table was not read";
        RemoveAndWriteAgain(project, "Props/Crate.png", false);
        EXPECT_EQ(project.GuidOf("Props/Crate.png"), crate);
        EXPECT_EQ(project.Tags("Props/Crate.png"), "wood") << "the settings went with the report of the removal";
    }
    EXPECT_EQ(m_Git.Run({"status", "--porcelain"}), "") << "the editor changed the table that git wrote";
}

// The row of a renamed file has the GUID of an earlier path, so the path of the file finds the row and not its GUID.
TEST_F(AssetDbBranchChange, AFileThatComesBackAfterASaveKeepsItsGuidAndSettings)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    GUID crate;
    CommitAMove(crate);
    for (const auto& [branch, from, to] : {std::tuple{"one", "Moved", "Props"}, std::tuple{"two", "Props", "Moved"}})
    {
        SCOPED_TRACE(branch);
        const fs::path file = fs::path(to) / "Crate.png";
        OpenProject project(m_Project);
        m_Git.Run({"checkout", "-q", branch});
        project.Assets().UnregisterAssetPath(project.File(fs::path(from) / "Barrel.png"));
        for (const bool isSavedBetween : {false, true})
        {
            SCOPED_TRACE(isSavedBetween ? "with a save between" : "without a save between");
            ASSERT_NO_FATAL_FAILURE(RemoveAndWriteAgain(project, file, isSavedBetween));
            EXPECT_EQ(project.GuidOf(file), crate);
            EXPECT_EQ(project.Tags(file), "wood");
        }
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        EXPECT_EQ(m_Git.Run({"status", "--porcelain"}), "") << "git sees a change of the table";
    }
}

// Git removes a changed file at once, and writes it when its filter has the new bytes: a download can take seconds.
TEST_F(AssetDbBranchChange, AFileThatACheckoutDownloadsKeepsItsSettings)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    const fs::path downloaded = m_Project / ".Cache" / "downloaded";
    m_Git.Init();
    m_Git.Run({"config", "filter.download.smudge",
         "n=0; while [ ! -e .Cache/downloaded ] && [ $n -lt 300 ]; do sleep 0.1; n=$((n+1)); done; cat"});
    WriteText(m_Project / ".gitattributes", "*.png filter=download\n");
    WriteText(m_Project / "Assets" / "Crate.png", "crate");
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Crate.png"), kTags, "wood"));
    }
    m_Git.CommitAll("one");
    m_Git.Run({"checkout", "-q", "-b", "two"});
    WriteText(m_Project / "Assets" / "Crate.png", "another crate");
    m_Git.CommitAll("two");
    {
        ASSERT_TRUE(Watch()) << "the watcher never delivered an event";
        OpenProject project(m_Project);
        ASSERT_TRUE(RunUntilQuiet(project));
        const std::string table = ReadText(Table());
        std::future<std::string> checkout =
            std::async(std::launch::async, [this] { return m_Git.Run({"checkout", "-q", "one"}); });
        EXPECT_TRUE(project.RunUntil([&] { return ReadText(Table()) != table; })) << "no save wrote the removal";
        EXPECT_TRUE(project.GuidOf("Crate.png").IsNull());
        WriteText(downloaded, "");
        EXPECT_EQ(checkout.get(), "");
        ASSERT_TRUE(RunUntilQuiet(project));
        EXPECT_EQ(ReadText(project.File("Crate.png")), "crate");
        EXPECT_EQ(project.Tags("Crate.png"), "wood");
        CloseWatch();
    }
    EXPECT_EQ(m_Git.Run({"status", "--porcelain"}), "") << "git refuses the next checkout for a change of the table";
}

// The last user of a texture takes the row of the texture with it.
TEST_F(AssetDbBranchChange, AFolderThatComesBackKeepsTheSettingsOfItsFiles)
{
    const std::array files = {"Props/Crate.png", "Props/Crate.material"};
    for (const char* file : files)
        WriteText(m_Project / "Assets" / file, "{}");
    {
        OpenProject project(m_Project);
        for (const char* file : files)
            ASSERT_TRUE(project.Registry().SetMetaValue(project.File(file), kTags, "wood"));
    }
    OpenProject project(m_Project);
    AssetDatabase::IAssetDbCache* const cache = project.Registry().ProjectSourcePinned()->Cache.get();
    ASSERT_NE(cache, nullptr);
    DepEdge edge;
    edge.Referrer = project.GuidOf(files[1]);
    edge.Target = project.GuidOf(files[0]);
    ASSERT_TRUE(cache->ReplaceDependencies(edge.Referrer, {edge}));
    for (const char* file : files)
        ASSERT_NO_FATAL_FAILURE(RemoveAsTheWatcher(project, file));
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    for (const char* file : files)
    {
        EXPECT_EQ(SavedTags(file), "none");
        WriteText(project.File(file), "{}");
        ASSERT_TRUE(RegisterAsTheWatcher(project, file));
        EXPECT_EQ(project.Tags(file), "wood") << file;
    }
    EXPECT_TRUE(project.Registry().GetMissingAssets().empty());
}

// Each branch has a removal line at the end of the table, so git stops with a conflict there.
TEST_F(AssetDbBranchChange, TheLinesOfBothSidesKeepTheDeletionsOfTwoBranches)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    const std::array files = {"Barrel.png", "Crate.png", "Rock.png"};
    m_Git.Init();
    for (const char* file : files)
        WriteText(m_Project / "Assets" / file, file);
    {
        OpenProject project(m_Project);
        for (const char* file : files)
            ASSERT_TRUE(project.Registry().SetMetaValue(project.File(file), kTags, file));
    }
    m_Git.CommitAll("one");
    for (const auto& [branch, file] : {std::pair{"two", "Barrel.png"}, std::pair{"three", "Crate.png"}})
    {
        m_Git.Run({"checkout", "-q", "-b", branch, "one"});
        {
            OpenProject project(m_Project);
            ASSERT_NO_FATAL_FAILURE(RemoveAsTheWatcher(project, file));
        }
        m_Git.CommitAll(branch);
    }
    const std::vector<std::string> merge = {
        "-C", PathToUtf8(m_Project), "-c", "merge.conflictStyle=merge", "merge", "two"};
    ASSERT_NE(RunProcessCaptured("git", merge).exitCode, 0) << "git joined the two tables";

    // The person deletes the marker lines and keeps the others.
    std::istringstream marked(ReadText(Table()));
    std::string kept;
    int markers = 0;
    for (std::string line; std::getline(marked, line);)
        if (line.starts_with("<<<<<<<") || line == "=======" || line.starts_with(">>>>>>>"))
            ++markers;
        else
            kept += line + "\n";
    ASSERT_EQ(markers, 3);
    WriteText(Table(), kept);
    {
        OpenProject project(m_Project);
        EXPECT_TRUE(project.GuidOf("Barrel.png").IsNull());
        EXPECT_TRUE(project.GuidOf("Crate.png").IsNull());
        EXPECT_EQ(project.GuidOf("Rock.png"), GuidOfName("Rock.png"));
        EXPECT_EQ(project.Tags("Rock.png"), "Rock.png");
    }
    AssetDatabase::AssetStore_TextJsonl table(nullptr);
    ASSERT_TRUE(table.LoadFromFile(Table(), nullptr));
    EXPECT_EQ(table.CountAssets(), 1u);
    EXPECT_EQ(SavedTags("Rock.png"), "Rock.png");
}

TEST_F(AssetDbBranchChange, AFileThatAScanFindsAgainKeepsItsSettings)
{
    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue pooledReads(pool);
    WriteText(m_Project / "Assets" / "Crate.png", "crate");
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Crate.png"), kTags, "wood"));
    }
    // With a job system, as in the editor, the scan writes the rows itself. Without one, it registers each file.
    for (const bool hasJobSystem : {false, true})
    {
        SCOPED_TRACE(hasJobSystem ? "with a job system" : "without a job system");
        {
            OpenProject project(m_Project, ".Cache", hasJobSystem ? &pooledReads : nullptr);
            ASSERT_NO_FATAL_FAILURE(RemoveAsTheWatcher(project, "Crate.png"));
            ASSERT_TRUE(project.Registry().SaveToFile({}));
            WriteText(project.File("Crate.png"), "crate");
            (void)project.Registry().ScanDirectoryAsync(project.File({}), true).get();
            EXPECT_EQ(project.GuidOf("Crate.png"), GuidOfName("Crate.png"));
            EXPECT_EQ(project.Tags("Crate.png"), "wood");
        }
        EXPECT_EQ(SavedTags("Crate.png"), "wood") << "the save at the close did not write the row";
    }
}

// The other branch can have another file at the path of a file that went here.
TEST_F(AssetDbBranchChange, TheTableOfTheOtherBranchDecidesWhatAFileThatComesBackIs)
{
    WriteText(m_Project / "Assets" / "Crate.png", "crate");
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Crate.png"), kTags, "wood"));
    }
    const GUID crate = GuidOfName("Crate.png");
    const std::string table = ReadText(Table());
    for (const std::string& other : {std::string("none"), std::string("oak")})
    {
        SCOPED_TRACE("the other table has the tag " + other);
        WriteText(Table(), table);
        WriteText(m_Project / "Assets" / "Crate.png", "crate");
        OpenProject project(m_Project);
        ASSERT_NO_FATAL_FAILURE(RemoveAsTheWatcher(project, "Crate.png"));
        if (other == "none")
            RemoveRow(crate);
        else
            WriteTable([&](AssetDatabase::AssetStore_TextJsonl& rows)
                       { ASSERT_TRUE(rows.SetKeyValue(crate, kTags, other, nullptr)); });
        (void)project.Registry().JoinDatabaseFile();
        WriteText(project.File("Crate.png"), "another crate");
        ASSERT_TRUE(RegisterAsTheWatcher(project, "Crate.png"));
        EXPECT_EQ(project.Tags("Crate.png"), other);
    }
}

// On the other branch a file took the name that another file had before. Each GUID has a redirect there, and the one
// of the second file leads to the GUID of the first.
TEST_F(AssetDbBranchChange, FilesThatTookANameFromEachOtherKeepTheirGuids)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    m_Git.Init();
    WriteText(m_Project / "Assets" / "Crate.png", "crate");
    WriteText(m_Project / "Assets" / "NewCrate.png", "new crate");
    { OpenProject project(m_Project); }
    m_Git.CommitAll("one");
    m_Git.Run({"checkout", "-q", "-b", "two"});
    {
        OpenProject project(m_Project);
        for (const auto& [from, to] : {std::pair{"Crate.png", "OldCrate.png"}, std::pair{"NewCrate.png", "Crate.png"}})
        {
            fs::rename(project.File(from), project.File(to));
            ASSERT_TRUE(project.Assets().RenameAssetPath(project.File(from), project.File(to)));
        }
    }
    m_Git.CommitAll("two");
    m_Git.Run({"checkout", "-q", "one"});

    ASSERT_TRUE(Watch()) << "the watcher never delivered an event";
    OpenProject project(m_Project);
    const GUID crate = project.GuidOf("Crate.png");
    const GUID newCrate = project.GuidOf("NewCrate.png");
    ASSERT_TRUE(RunUntilQuiet(project));
    for (const auto& [branch, crateFile, newCrateFile] : {std::tuple{"two", "OldCrate.png", "Crate.png"},
                                                          std::tuple{"one", "Crate.png", "NewCrate.png"},
                                                          std::tuple{"two", "OldCrate.png", "Crate.png"}})
    {
        SCOPED_TRACE(branch);
        m_Git.Run({"checkout", "-q", branch});
        ASSERT_TRUE(RunUntilQuiet(project));
        AssetMetadata asset;
        ASSERT_TRUE(project.Registry().TryGetAssetMetadata(crate, asset));
        EXPECT_TRUE(fs::equivalent(asset.Path, project.File(crateFile))) << asset.Path.Shown();
        ASSERT_TRUE(project.Registry().TryGetAssetMetadata(newCrate, asset));
        EXPECT_TRUE(fs::equivalent(asset.Path, project.File(newCrateFile))) << asset.Path.Shown();
    }
    CloseWatch();
    EXPECT_EQ(m_Git.Run({"status", "--porcelain"}), "");
}

// The editor started between the two renames, so OldCrate.png has a record under the GUID of its path. The file of the
// second rename comes after its row, and its event registers it. The project writes nothing that nobody edited.
TEST_F(AssetDbBranchChange, AFileThatTookTheNameOfAnotherOneKeepsItsRedirectWhenItComesAfterTheTable)
{
    const auto rename = [this](const char* from, const char* to)
    {
        OpenProject project(m_Project);
        fs::rename(project.File(from), project.File(to));
        ASSERT_TRUE(project.Assets().RenameAssetPath(project.File(from), project.File(to)));
    };
    WriteText(m_Project / "Assets" / "Crate.png", "crate");
    WriteText(m_Project / "Assets" / "NewCrate.png", "new crate");
    { OpenProject project(m_Project); }
    rename("Crate.png", "OldCrate.png");
    const std::string one = ReadText(Table());
    rename("NewCrate.png", "Crate.png");
    const std::string two = ReadText(Table());
    fs::rename(m_Project / "Assets" / "Crate.png", m_Project / "Assets" / "NewCrate.png");
    WriteText(Table(), one);

    OpenProject project(m_Project, ".OtherCache");
    const GUID newCrate = project.GuidOf("NewCrate.png");
    fs::remove(project.File("NewCrate.png"));
    ASSERT_TRUE(project.Registry().TryUnregisterAssetByPath(project.File("NewCrate.png")));
    WriteText(Table(), two);
    (void)project.Registry().JoinDatabaseFile();
    WriteText(project.File("Crate.png"), "new crate");
    ASSERT_TRUE(RegisterAsTheWatcher(project, "Crate.png"));
    EXPECT_EQ(project.GuidOf("Crate.png"), newCrate);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    EXPECT_EQ(ReadText(Table()), two) << "without its redirect the GUID finds nothing after a start";
}

TEST_F(AssetDbBranchChange, AFileStaysWhenTheOneThatLeftItsNameIsDeleted)
{
    ForEachOrderOfNames(
        [this](const Names& names)
        {
            OpenProject project(m_Project);
            fs::remove(project.File(names.Third));
            RemoveRow(GuidOfName(names.Left));
            const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
            EXPECT_TRUE(project.Registry().IsAssetRegistered(project.File(names.Left)));
            EXPECT_EQ(FileOf(project, GuidOfName(names.Taker)), names.Left);
            EXPECT_FALSE(project.Registry().IsAssetRegistered(project.File(names.Third)));
            ASSERT_EQ(change.Removed.size(), 1u);
            EXPECT_EQ(PathToUtf8(change.Removed.front().Path.OnDisk().filename()), names.Third);
        });
}

// An open scene holds the GUID that the file had since the start. It finds the file under the name of the other branch.
TEST_F(AssetDbBranchChange, AfterAStartAChangeBackFindsEachFileUnderItsEarlierName)
{
    ForEachOrderOfNames(
        [this](const Names& names)
        {
            OpenProject project(m_Project);
            const GUID held = project.GuidOf(names.Third);
            ASSERT_NE(held, GuidOfName(names.Left));
            fs::rename(project.File(names.Left), project.File(names.Taker));
            fs::rename(project.File(names.Third), project.File(names.Left));
            WriteText(Table(), names.TableBefore);
            const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
            EXPECT_EQ(project.GuidOf(names.Left), GuidOfName(names.Left));
            EXPECT_EQ(project.GuidOf(names.Taker), GuidOfName(names.Taker));
            EXPECT_EQ(FileOf(project, held), names.Left);
            EXPECT_TRUE(change.Removed.empty());
            EXPECT_EQ(change.Moved.size(), 2u);
            ASSERT_TRUE(project.Registry().SaveToFile({}));
            EXPECT_EQ(ReadText(Table()), names.TableBefore);
        });
}

// What holds the path of a file, such as an open scene, hears of the moves that the table brings. The file that leaves a
// name comes before the one that takes it, and each has the GUID that the session held.
TEST_F(AssetDbBranchChange, AssetsRenamedGivesTheMovesThatTheTableBrings)
{
    ForEachOrderOfNames(
        [this](const Names& names)
        {
            OpenProject project(m_Project);
            const GUID taker = project.GuidOf(names.Left);
            const GUID left = project.GuidOf(names.Third);
            std::vector<std::vector<AssetRename>> reports;
            const EventSubscription subscription = project.Assets().AssetsRenamed.Subscribe(
                [&reports](std::span<const AssetRename> renamed)
                { reports.emplace_back(renamed.begin(), renamed.end()); });
            fs::rename(project.File(names.Left), project.File(names.Taker));
            fs::rename(project.File(names.Third), project.File(names.Left));
            WriteText(Table(), names.TableBefore);
            project.Assets().UnregisterAssetPath(project.File(names.Third)); // the report of the file system

            ASSERT_EQ(reports.size(), 1u);
            ASSERT_EQ(reports.front().size(), 2u);
            const auto expectMove = [&](const AssetRename& move, const GUID& guid, const std::string& from,
                                        const std::string& to)
            {
                EXPECT_EQ(move.Guid, guid);
                EXPECT_EQ(move.OldPath, project.File(from));
                EXPECT_EQ(move.NewPath, project.File(to));
                EXPECT_TRUE(move.IsFromDatabase);
            };
            expectMove(reports.front()[0], taker, names.Left, names.Taker);
            expectMove(reports.front()[1], left, names.Third, names.Left);
        });
}

// A pull of many files, in the order of git: it removes the old file, and that is reported long before it writes the
// table. A periodic save can come between. The new file comes last. The removal can take the row of the file away.
TEST_F(AssetDbBranchChange, AssetsRenamedGivesAMoveThatTheTableBringsLongAfterTheRemoval)
{
    const fs::path root = m_Project;
    for (const int variant : {0, 1, 2, 3})
    {
        const bool isSavedBetween = (variant & 1) != 0;
        const bool isRowGone = (variant & 2) != 0;
        SCOPED_TRACE(isSavedBetween ? "a save between" : "no save between");
        SCOPED_TRACE(isRowGone ? "the row goes" : "the row stays");
        m_Project = root / std::to_string(variant);
        WriteText(m_Project / "Assets" / "House.png", "house");
        if (isRowGone)
            OpenOnce();
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        const std::string before = ReadText(Table());
        const GUID house = project.GuidOf("House.png");
        std::vector<AssetRename> moves;
        const EventSubscription subscription = project.Assets().AssetsRenamed.Subscribe(
            [&moves](std::span<const AssetRename> renamed) { moves.insert(moves.end(), renamed.begin(), renamed.end()); });

        RemoveAsTheWatcher(project, "House.png");
        EXPECT_EQ(HasRow(project, house), !isRowGone) << "control";
        if (isSavedBetween)
            ASSERT_TRUE(project.Registry().SaveToFile({}));
        EXPECT_TRUE(moves.empty()) << "nobody knows yet where the file is";
        WriteText(Table(), before);
        MoveRow(house, "Barn.png");
        project.Assets().UnregisterAssetPath(project.File("Other.png")); // the report of another file

        ASSERT_EQ(moves.size(), 1u);
        EXPECT_EQ(moves.front().Guid, house);
        EXPECT_EQ(moves.front().OldPath, project.File("House.png"));
        EXPECT_EQ(moves.front().NewPath, project.File("Barn.png"));
        EXPECT_TRUE(moves.front().IsFromDatabase);

        WriteText(project.File("Barn.png"), "house");
        ASSERT_TRUE(RegisterAsTheWatcher(project, "Barn.png"));
        EXPECT_EQ(project.GuidOf("Barn.png"), house);
        EXPECT_EQ(moves.size(), 1u) << "the move is told again when the file comes";
    }
    m_Project = root;
}

// Two updates. The first one replaces House with a new file of that name, and the second one brings the old file back as
// Barn. What holds the name House since then holds the new file, so it does not go to Barn.
TEST_F(AssetDbBranchChange, AssetsRenamedGivesNoMoveFromANameThatAnotherFileTook)
{
    WriteText(m_Project / "Assets" / "House.png", "house");
    OpenProject project(m_Project);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const GUID house = project.GuidOf("House.png");
    AssetDatabase::AssetRecord row;
    WriteTable([&](AssetDatabase::AssetStore_TextJsonl& table) { ASSERT_TRUE(table.TryGetAsset(house, row)); });
    size_t reports = 0;
    const EventSubscription subscription =
        project.Assets().AssetsRenamed.Subscribe([&reports](std::span<const AssetRename>) { ++reports; });
    const auto bringRow = [&](const GUID& guid, const std::string& name)
    {
        row.guid = guid;
        row.path = name;
        WriteTable([&](AssetDatabase::AssetStore_TextJsonl& table) { ASSERT_TRUE(table.UpsertAsset(row, nullptr)); });
        WriteText(project.File(name), name);
        project.Assets().UnregisterAssetPath(project.File("Other.png")); // the report of another file
        EXPECT_EQ(project.GuidOf(name), guid) << "control";
    };

    RemoveAsTheWatcher(project, "House.png");
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    bringRow(GUID::Generate(), "House.png");
    bringRow(house, "Barn.png");
    EXPECT_EQ(reports, 0u);
}

// A copy of a project has the same GUIDs. A file that went away in one project is not the file of the next one.
TEST_F(AssetDbBranchChange, AssetsRenamedGivesNoMoveFromTheProjectThatWasOpenBefore)
{
    WriteText(m_Project / "Assets" / "House.png", "house");
    OpenOnce();
    OpenProject project(m_Project);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const GUID house = project.GuidOf("House.png");
    const std::string before = ReadText(Table());
    RemoveAsTheWatcher(project, "House.png");
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const std::string without = ReadText(Table());
    EXPECT_FALSE(HasRow(project, house)) << "control: the next project's own table says nothing about House";

    m_Project /= "Copy";
    fs::create_directories(m_Project / "Assets");
    WriteText(Table(), without);
    ASSERT_TRUE(project.Registry().RebindSource("project", {.Alias = "project",
                                                            .Root = m_Project / "Assets",
                                                            .DerivedIdentity = false,
                                                            .AuthoritativeDbFile = Table(),
                                                            .CacheRoot = m_Project / ".Cache",
                                                            .Priority = 100}));
    size_t reports = 0;
    const EventSubscription subscription =
        project.Assets().AssetsRenamed.Subscribe([&reports](std::span<const AssetRename>) { ++reports; });
    WriteText(Table(), before);
    MoveRow(house, "Barn.png");
    WriteText(m_Project / "Assets" / "Barn.png", "house");
    project.Assets().UnregisterAssetPath(m_Project / "Assets" / "Other.png"); // the report of another file
    EXPECT_EQ(project.Registry().GetAssetGUID(m_Project / "Assets" / "Barn.png"), house) << "control";
    EXPECT_EQ(reports, 0u);
    m_Project = m_Project.parent_path();
}

// The row of the file that left the name moves again. An open scene can hold its GUID for the file that has the name now,
// so that file keeps the GUID, and the moved one gets the GUID of its new path, as at a start.
TEST_F(AssetDbBranchChange, AfterAStartAFileMovesAgainAndTheOneWithItsEarlierNameStays)
{
    ForEachOrderOfNames(
        [this](const Names& names)
        {
            OpenProject project(m_Project);
            const GUID held = project.GuidOf(names.Third);
            fs::rename(project.File(names.Third), project.File("d.png"));
            MoveRow(GuidOfName(names.Left), "d.png");
            const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
            EXPECT_EQ(project.GuidOf("d.png"), GuidOfName("d.png"));
            EXPECT_EQ(FileOf(project, held), "d.png");
            EXPECT_EQ(FileOf(project, GuidOfName(names.Left)), names.Left);
            EXPECT_EQ(project.GuidOf(names.Left), GuidOfName(names.Left));
            EXPECT_TRUE(change.Removed.empty());
        });
}

TEST_F(AssetDbBranchChange, AfterAStartOnePullDeletesAFileAndMovesTheOneThatHasItsName)
{
    ForEachOrderOfNames(
        [this](const Names& names)
        {
            OpenProject project(m_Project);
            const GUID held = project.GuidOf(names.Left);
            fs::remove(project.File(names.Third));
            fs::rename(project.File(names.Left), project.File("d.png"));
            RemoveRow(GuidOfName(names.Left));
            MoveRow(GuidOfName(names.Taker), "d.png");
            const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
            EXPECT_EQ(project.GuidOf("d.png"), GuidOfName(names.Taker));
            EXPECT_EQ(FileOf(project, held), "d.png");
            ASSERT_EQ(change.Removed.size(), 1u);
            EXPECT_EQ(PathToUtf8(change.Removed.front().Path.OnDisk().filename()), names.Third);
        });
}

TEST_F(AssetDbBranchChange, OnePullDeletesAFileAndGivesItsNameToAnotherOne)
{
    std::array files = {"a.png", "b.png"};
    const fs::path root = m_Project;
    for (int round = 0; round < 2; ++round, std::swap(files[0], files[1]))
    {
        const std::string deleted = files[0];
        const std::string taker = files[1];
        SCOPED_TRACE("delete " + deleted + ", " + taker + " to " + deleted);
        m_Project = root / deleted;
        WriteText(m_Project / "Assets" / deleted, "deleted");
        WriteText(m_Project / "Assets" / taker, "taker");
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        fs::remove(project.File(deleted));
        fs::rename(project.File(taker), project.File(deleted));
        WriteTable(
            [&](AssetDatabase::AssetStore_TextJsonl& table)
            {
                AssetDatabase::AssetRecord row;
                ASSERT_TRUE(table.TryGetAsset(GuidOfName(taker), row));
                row.path = deleted;
                ASSERT_TRUE(table.RemoveAsset(GuidOfName(deleted), nullptr));
                ASSERT_TRUE(table.UpsertAsset(row, nullptr));
                ASSERT_TRUE(table.AddRedirect(GuidOfName(taker), GuidOfName(deleted), nullptr));
            });
        const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
        EXPECT_EQ(project.GuidOf(deleted), GuidOfName(taker));
        EXPECT_EQ(FileOf(project, GuidOfName(taker)), deleted);
        ASSERT_EQ(change.Removed.size(), 1u);
        EXPECT_EQ(change.Removed.front().Guid, GuidOfName(deleted));
    }
    m_Project = root;
}

// Both branches have a file at one name, and they are different files with a GUID of their own. A scene that is open
// names the file of the branch that git leaves, so it must not find the other one.
TEST_F(AssetDbBranchChange, AnotherFileAtTheSameNameOnTheOtherBranchIsNotTheOneThatASceneNames)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "git is not on the path";
    m_Git.Init();
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }
    m_Git.CommitAll("the tree");
    const std::array guids = {GUID::Generate(), GUID::Generate()};
    const std::array<const char*, 2> branches = {"with-stone", "with-brick"};
    for (size_t i = 0; i < branches.size(); ++i)
    {
        m_Git.Run({"checkout", "-q", "-b", branches[i], "one"});
        WriteText(m_Project / "Assets" / "Wall.png", branches[i]);
        WriteTable(
            [&](AssetDatabase::AssetStore_TextJsonl& table)
            {
                AssetDatabase::AssetRecord row;
                row.guid = guids[i];
                row.path = "Wall.png";
                row.type = AssetType::Texture;
                row.typeId = AssetTypeToString(row.type);
                row.kv[kTags] = branches[i];
                ASSERT_TRUE(table.UpsertAsset(row, nullptr));
            });
        m_Git.CommitAll(branches[i]);
    }
    m_Git.Run({"checkout", "-q", "one"});

    OpenProject project(m_Project);
    for (const size_t now : {0, 1, 0})
    {
        SCOPED_TRACE(branches[now]);
        {
            const GameEngine::TestUtils::LaterFileWrite laterTable(Table());
            const GameEngine::TestUtils::LaterFileWrite laterWall(project.File("Wall.png"));
            m_Git.Run({"checkout", "-q", branches[now]});
        }
        (void)project.Registry().JoinDatabaseFile();
        ASSERT_TRUE(RegisterAsTheWatcher(project, "Wall.png"));
        EXPECT_EQ(project.GuidOf("Wall.png"), guids[now]);
        EXPECT_EQ(project.Tags("Wall.png"), branches[now]);
        EXPECT_EQ(FileOf(project, guids[now]), "Wall.png");
        EXPECT_EQ(FileOf(project, guids[1 - now]), "none") << "a scene shows the file of the other branch";
        EXPECT_NE(SavedReference(project, guids[1 - now]).find(guids[1 - now].ToString()), std::string::npos)
            << "after a save of the open scene, a change back does not find the first file again";
    }
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    EXPECT_EQ(m_Git.Run({"status", "--porcelain"}), "");
}

// One branch has the row of a renamed file under the GUID of its name, the other one under the GUID from before the
// rename. Both have the redirect of the rename. It is one file, so a loaded asset stays on each change between them.
TEST_F(AssetDbBranchChange, AFileWhoseRowHasItsOtherGuidOnTheOtherBranchStays)
{
    WriteText(m_Project / "Assets" / "Wall.png", "wall");
    OpenProject project(m_Project);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const GUID ofName = project.GuidOf("Wall.png");
    ASSERT_EQ(ofName, GuidOfName("Wall.png"));
    WriteTable([&](AssetDatabase::AssetStore_TextJsonl& table)
               { ASSERT_TRUE(table.AddRedirect(GuidOfName("Stone.png"), ofName, nullptr)); });
    const std::string rowOfName = ReadText(Table());

    WriteTable(
        [&](AssetDatabase::AssetStore_TextJsonl& table)
        {
            AssetDatabase::AssetRecord row;
            ASSERT_TRUE(table.TryGetAsset(ofName, row));
            row.guid = GuidOfName("Stone.png");
            ASSERT_TRUE(table.RemoveAsset(ofName, nullptr));
            ASSERT_TRUE(table.UpsertAsset(row, nullptr));
        });
    EXPECT_TRUE(project.Registry().JoinDatabaseFile().Removed.empty());
    EXPECT_EQ(FileOf(project, ofName), "Wall.png");
    EXPECT_EQ(FileOf(project, GuidOfName("Stone.png")), "Wall.png");

    WriteText(Table(), rowOfName);
    EXPECT_TRUE(project.Registry().JoinDatabaseFile().Removed.empty());
    EXPECT_EQ(FileOf(project, ofName), "Wall.png");
    EXPECT_EQ(FileOf(project, GuidOfName("Stone.png")), "Wall.png");
}

// A new rock took the name of the old one, and the old one is deleted. Then the table goes back to the time before. The
// redirect of the rename is not in that table, so an open scene with the new rock misses it and does not take the old
// one.
TEST_F(AssetDbBranchChange, AFileThatTookANameIsNotTheOneThatHadItWhenTheTableGoesBack)
{
    WriteText(m_Project / "Assets" / "Rock.png", "old rock");
    OpenProject project(m_Project);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const std::string before = ReadText(Table());

    WriteText(project.File("NewRock.png"), "new rock");
    ASSERT_TRUE(RegisterAsTheWatcher(project, "NewRock.png"));
    const GUID newRock = project.GuidOf("NewRock.png");
    for (const auto& [from, to] : {std::pair{"Rock.png", "OldRock.png"}, std::pair{"NewRock.png", "Rock.png"}})
    {
        fs::rename(project.File(from), project.File(to));
        ASSERT_TRUE(project.Assets().RenameAssetPath(project.File(from), project.File(to)));
    }
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    ASSERT_EQ(FileOf(project, newRock), "Rock.png");
    fs::remove(project.File("OldRock.png"));
    ASSERT_TRUE(project.Registry().TryUnregisterAssetByPath(project.File("OldRock.png")));

    WriteText(project.File("Rock.png"), "old rock");
    WriteText(Table(), before);
    const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
    EXPECT_EQ(FileOf(project, newRock), "none");
    EXPECT_TRUE(std::ranges::any_of(change.Removed, [&](const auto& removed) { return removed.Guid == newRock; }));
    EXPECT_NE(SavedReference(project, newRock).find(newRock.ToString()), std::string::npos)
        << SavedReference(project, newRock);
    EXPECT_EQ(FileOf(project, GuidOfName("Rock.png")), "Rock.png");
}

// Git removes files, writes the table, and then writes the other files. A frame in the middle finds the crate in its old
// file, and the row of another asset names this file.
TEST_F(AssetDbBranchChange, ALoadedAssetLeavesItsNameToAnotherOneInTheMiddleOfACheckout)
{
    WriteText(m_Project / "Assets" / "Crate.bin", "crate");
    WriteText(m_Project / "Assets" / "NewCrate.bin", "new crate");
    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue reads(pool);
    OpenProject project(m_Project, ".Cache", &reads);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const GUID crate = project.GuidOf("Crate.bin");
    const GUID newCrate = project.GuidOf("NewCrate.bin");
    ASSERT_NE(project.Assets().LoadAssetAsync(crate, AssetLoadPriority::High).get(), nullptr);
    ASSERT_NE(project.Assets().LoadAssetAsync(newCrate, AssetLoadPriority::High).get(), nullptr);
    const auto isLoadedFrom = [&](const GUID& guid, const char* file, std::string_view text)
    {
        const auto asset = std::dynamic_pointer_cast<BinaryAsset>(project.Assets().LoadAssetAsync(guid).get());
        std::error_code ec;
        return asset && fs::equivalent(asset->GetPath(), project.File(file), ec) &&
               std::string_view(reinterpret_cast<const char*>(asset->GetData()), asset->GetDataSize()) == text;
    };

    fs::remove(project.File("NewCrate.bin"));
    MoveRow(crate, "OldCrate.bin");
    MoveRow(newCrate, "Crate.bin");
    ASSERT_TRUE(project.RunUntil([&] { return project.GuidOf("Crate.bin") == newCrate; }));
    EXPECT_EQ(project.GuidOf("OldCrate.bin"), crate);

    for (const auto& [file, text] : {std::pair{"Crate.bin", "new crate"}, std::pair{"OldCrate.bin", "crate"}})
    {
        ExpectedAssetWrite write = project.Assets().ExpectWrite(project.File(file));
        WriteText(project.File(file), text);
        write.Report(project.File(file));
    }
    EXPECT_TRUE(project.RunUntil([&] { return isLoadedFrom(newCrate, "Crate.bin", "new crate"); }));
    EXPECT_TRUE(project.RunUntil([&] { return isLoadedFrom(crate, "OldCrate.bin", "crate"); }));
}

TEST_F(AssetDbBranchChange, APullBringsNewAssetsWithTheirGuidsAndSettings)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    constexpr int kNewFiles = 50;
    m_Git.Init();
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    { OpenProject project(m_Project); }
    m_Git.CommitAll("one");
    m_Git.Run({"checkout", "-q", "-b", "two"});
    std::vector<GUID> guids;
    for (int i = 0; i < kNewFiles; ++i)
        WriteText(m_Project / "Assets" / "New" / FileName(i), "part " + std::to_string(i));
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
        for (int i = 0; i < kNewFiles; ++i)
        {
            // A moved asset has a GUID that its path does not give.
            const fs::path from = project.File(fs::path("New") / FileName(i));
            const fs::path to = project.File(fs::path("Sorted") / FileName(i));
            guids.push_back(project.Registry().GetAssetGUID(from));
            fs::create_directories(to.parent_path());
            fs::rename(from, to);
            ASSERT_TRUE(project.Assets().RenameAssetPath(from, to));
            ASSERT_TRUE(project.Registry().SetMetaValue(to, kTags, "part" + std::to_string(i)));
        }
    }
    m_Git.CommitAll("two");
    m_Git.Run({"checkout", "-q", "one"});

    ASSERT_TRUE(Watch()) << "the watcher never delivered an event";
    OpenProject project(m_Project);
    ASSERT_TRUE(RunUntilQuiet(project));
    // The import setting of this moment is not in the file yet.
    ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), "note", "unsaved"));
    m_Git.Run({"merge", "-q", "--ff-only", "two"});
    ASSERT_TRUE(RunUntilQuiet(project));
    CloseWatch();

    for (int i = 0; i < kNewFiles; ++i)
    {
        const fs::path file = fs::path("Sorted") / FileName(i);
        EXPECT_EQ(project.GuidOf(file), guids[i]) << file;
        EXPECT_EQ(project.Tags(file), "part" + std::to_string(i));
    }
    EXPECT_EQ(project.Tags("Rock.png"), "stone") << "the setting that the pull brought";
    std::string note;
    EXPECT_TRUE(project.Registry().TryGetMetaValue(project.File("Rock.png"), "note", note) && note == "unsaved")
        << "the pull took a setting that was not saved yet";
    EXPECT_NE(ReadText(Table()).find("unsaved"), std::string::npos) << "the setting is not in the file";
}

TEST_F(AssetDbBranchChange, TheTableDecidesWhicheverComesFirstTheFilesOrTheTable)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    OpenProject project(m_Project);
    const GUID rock = project.GuidOf("Rock.png");
    ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
    ASSERT_TRUE(project.Registry().SaveToFile({}));

    // The file moved and its events came: the registry has a new asset, until the table says that it is the rock.
    fs::create_directories(project.File("Moved"));
    fs::rename(project.File("Rock.png"), project.File("Moved/Rock.png"));
    ASSERT_TRUE(project.Registry().TryUnregisterAssetByPath(project.File("Rock.png")));
    ASSERT_TRUE(RegisterAsTheWatcher(project, "Moved/Rock.png"));
    const GUID made = project.GuidOf("Moved/Rock.png");
    ASSERT_NE(made, rock);
    MoveRow(rock, "Moved/Rock.png");
    (void)project.Registry().JoinDatabaseFile();
    EXPECT_EQ(project.GuidOf("Moved/Rock.png"), rock);
    EXPECT_EQ(project.Tags("Moved/Rock.png"), "stone");
    EXPECT_EQ(project.Registry().ResolveSessionAlias(made), rock) << "what loaded the file meanwhile lost it";

    // Now the table comes first, then the removal, then the file.
    MoveRow(rock, "Again/Rock.png");
    fs::remove(project.File("Moved/Rock.png"));
    const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
    ASSERT_EQ(change.Moved.size(), 1u);
    EXPECT_EQ(change.Moved.front().Guid, rock);
    EXPECT_FALSE(project.Registry().TryUnregisterAssetByPath(project.File("Moved/Rock.png")));
    WriteText(project.File("Again/Rock.png"), "rock");
    ASSERT_TRUE(RegisterAsTheWatcher(project, "Again/Rock.png"));
    EXPECT_EQ(project.GuidOf("Again/Rock.png"), rock);
    EXPECT_EQ(project.Tags("Again/Rock.png"), "stone");
}

// Git writes the table before the files, so a frame between them reads rows whose files are not there yet.
TEST_F(AssetDbBranchChange, ANewAssetWhoseRowComesBeforeItsFileHasTheGuidAndTheSettingsOfTheRow)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    OpenProject project(m_Project);
    ASSERT_TRUE(project.Registry().SaveToFile({}));

    // Another person moved the tree before the commit, so its GUID is the one of its first path.
    const GUID tree = AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, "Tree.png");
    WriteTable(
        [&](AssetDatabase::AssetStore_TextJsonl& table)
        {
            AssetDatabase::AssetRecord row;
            row.guid = tree;
            row.path = "Wood/Tree.png";
            row.type = AssetType::Texture;
            row.kv[kTags] = "wood";
            ASSERT_TRUE(table.UpsertAsset(row, nullptr));
            ASSERT_TRUE(table.AddRedirect(
                tree, AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, "Wood/Tree.png"), nullptr));
        });
    (void)project.Registry().JoinDatabaseFile();
    const std::string table = ReadText(Table());
    WriteText(project.File("Wood/Tree.png"), "tree");
    ASSERT_TRUE(RegisterAsTheWatcher(project, "Wood/Tree.png"));
    EXPECT_EQ(project.GuidOf("Wood/Tree.png"), tree);
    EXPECT_EQ(project.Tags("Wood/Tree.png"), "wood");
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    EXPECT_EQ(ReadText(Table()), table) << "a pull without an edit changed the table";
}

// A person who resolves a merge can keep the lines of both sides.
TEST_F(AssetDbBranchChange, TwoRowsOfOnePathAreOneAssetWithTheSettingsOfBoth)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    OpenProject project(m_Project);
    const GUID rock = project.GuidOf("Rock.png");
    ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    fs::create_directories(project.File("Moved"));
    fs::rename(project.File("Rock.png"), project.File("Moved/Rock.png"));

    MoveRow(rock, "Moved/Rock.png");
    const GUID moved = AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, "Moved/Rock.png");
    WriteText(Table(), ReadText(Table()) + R"({"guid":")" + moved.ToString() +
                           R"(","path":"Moved/Rock.png","type":"Texture"})" + "\n");
    (void)project.Registry().JoinDatabaseFile();
    EXPECT_EQ(project.GuidOf("Moved/Rock.png"), moved);
    EXPECT_EQ(project.Tags("Moved/Rock.png"), "stone");
    EXPECT_EQ(project.Registry().ResolveSessionAlias(rock), moved);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    EXPECT_NE(ReadText(Table()).find("stone"), std::string::npos) << "the settings are not in the file";
}

// Both branches have the file, each with a GUID of its own. The rows of both sides are in the file until the person
// takes one side.
TEST_F(AssetDbBranchChange, TheSideThatAPersonTakesGetsNoSettingOfTheOtherSide)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    OpenProject project(m_Project);
    const GUID rock = project.GuidOf("Rock.png");
    const GUID other = AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, "Old/Rock.png");
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const std::string theirs = ReadText(Table());
    WriteTable(
        [&](AssetDatabase::AssetStore_TextJsonl& table)
        {
            AssetDatabase::AssetRecord row;
            ASSERT_TRUE(table.TryGetAsset(rock, row));
            ASSERT_TRUE(table.RemoveAsset(rock, nullptr));
            row.guid = other;
            row.kv[kTags] = "stone";
            ASSERT_TRUE(table.UpsertAsset(row, nullptr));
        });
    const std::string ours = ReadText(Table());
    const size_t firstRow = theirs.find("{\"guid\"");
    ASSERT_EQ(theirs.substr(0, firstRow), ours.substr(0, firstRow));
    const std::string marked = theirs.substr(0, firstRow) + "<<<<<<< HEAD\n" + ours.substr(firstRow) + "=======\n" +
                               theirs.substr(firstRow) + ">>>>>>> two\n";

    for (const auto& [side, guid, tags] : {std::tuple{theirs, rock, "none"}, std::tuple{ours, other, "stone"}})
    {
        SCOPED_TRACE(tags);
        WriteText(Table(), marked);
        (void)project.Registry().JoinDatabaseFile();
        EXPECT_EQ(project.GuidOf("Rock.png"), rock) << "the last row of the file is the one in use";
        WriteText(Table(), side);
        (void)project.Registry().JoinDatabaseFile();
        EXPECT_EQ(project.GuidOf("Rock.png"), guid);
        EXPECT_EQ(project.Tags("Rock.png"), tags);
    }
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    EXPECT_EQ(ReadText(Table()), ours);
}

// A checkout writes the table first and the files for seconds after it. A periodic save in this time would write a
// half-done change into the table.
TEST_F(AssetDbBranchChange, APeriodicSaveWaitsWhileAnotherProgramWrites)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    OpenProject project(m_Project);
    ASSERT_TRUE(project.Registry().SaveToFile({}));
    const std::string table = ReadText(Table());
    ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
    for (int round = 0; round < 12; ++round)
    {
        const std::string text =
            table + R"({"redirect_from":"00000000-0000-4000-8000-00000000000)" + std::to_string(round % 2) +
            R"(","redirect_to":")" + project.GuidOf("Rock.png").ToString() + "\"}\n";
        WriteText(Table(), text);
        const auto written = std::chrono::steady_clock::now();
        const auto age = [&written] { return std::chrono::steady_clock::now() - written; };
        ASSERT_TRUE(project.RunUntil([&] { return age() > std::chrono::milliseconds(250); }));
        const std::string now = ReadText(Table());
        // A frame of a machine under load can take longer than the wait of the save.
        if (age() < std::chrono::milliseconds(800))
            ASSERT_EQ(now, text) << "a save came between the writes of the other program";
    }
    EXPECT_TRUE(project.RunUntil([&] { return ReadText(Table()).find("stone") != std::string::npos; }));
}

TEST_F(AssetDbBranchChange, ARowThatTheTableLostMakesItsFileANewAsset)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    OpenProject project(m_Project);
    const GUID rock = project.GuidOf("Rock.png");
    ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
    const GUID tree = project.GuidOf("Tree.png");
    fs::rename(project.File("Tree.png"), project.File("Oak.png"));
    ASSERT_TRUE(project.Assets().RenameAssetPath(project.File("Tree.png"), project.File("Oak.png")));
    ASSERT_EQ(project.GuidOf("Oak.png"), tree);
    ASSERT_TRUE(project.Registry().SaveToFile({}));

    WriteTable(
        [&](AssetDatabase::AssetStore_TextJsonl& table)
        {
            table.RemoveAsset(rock, nullptr);
            table.RemoveAsset(tree, nullptr);
            table.RemoveRedirect(tree, nullptr);
        });
    const AssetRegistry::DatabaseFileChange change = project.Registry().JoinDatabaseFile();
    EXPECT_EQ(project.GuidOf("Rock.png"), rock) << "the path gives the same GUID again";
    EXPECT_EQ(project.Tags("Rock.png"), "none") << "the settings went with the row";
    ASSERT_EQ(change.Removed.size(), 1u);
    EXPECT_EQ(change.Removed.front().Guid, tree);
    EXPECT_FALSE(project.GuidOf("Oak.png").IsNull());
    EXPECT_NE(project.GuidOf("Oak.png"), tree);
    EXPECT_FALSE(project.Registry().IsAssetRegistered(tree));

    EXPECT_NE(SavedReference(project, tree).find(tree.ToString()), std::string::npos)
        << "the save gave the scene the new asset without a word";
}

TEST_F(AssetDbBranchChange, MergeMarkersAreNeverWrittenOverAndTheChangesOfTheSessionWait)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    std::string clean;
    std::string marked;
    {
        std::vector<std::string> lines;
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Tree.png"), kTags, "wood"));
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        clean = ReadText(Table());
        marked = clean + "<<<<<<< HEAD\n=======\n>>>>>>> two\n";
        WriteText(Table(), marked);

        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(project.RunUntil([&] { return std::chrono::steady_clock::now() - start > std::chrono::seconds(3); }));
        EXPECT_FALSE(project.Registry().SaveToFile({})) << "the save says nothing of the markers";
        EXPECT_EQ(ReadText(Table()), marked) << "the editor wrote over a merge";
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "keep only the line whose path is where the file is now"), 1u);
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "waits for the next try"), 0u) << "a message for each try";

        // The person takes a side: the setting of the session follows by itself.
        WriteText(Table(), clean);
        EXPECT_TRUE(project.RunUntil([&] { return ReadText(Table()).find("stone") != std::string::npos; }));

        clean = ReadText(Table());
        marked = clean + "<<<<<<< HEAD\n=======\n>>>>>>> two\n";
        WriteText(Table(), marked);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "granite"));
    }
    // The editor closed while the markers stand.
    EXPECT_EQ(ReadText(Table()), marked) << "the close wrote over a merge";
    ASSERT_TRUE(fs::exists(UnsavedRows(m_Project))) << "the close lost the setting";

    WriteText(Table(), clean);
    OpenProject project(m_Project);
    EXPECT_EQ(project.Tags("Rock.png"), "granite");
    EXPECT_EQ(project.Tags("Tree.png"), "wood");
    EXPECT_TRUE(project.RunUntil([&] { return !fs::exists(UnsavedRows(m_Project)); }));
    EXPECT_NE(ReadText(Table()).find("granite"), std::string::npos);
}

// The editor crashes while the markers stand. The project folder as it is at that moment opens again with each change,
// and the correction of the table puts them into it.
TEST_F(AssetDbBranchChange, ACrashDuringAMergeConflictLosesNoChange)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    fs::path crashed = m_Project;
    crashed += "-crashed";
    std::string clean;
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        clean = ReadText(Table());
        WriteText(Table(), clean + "<<<<<<< HEAD\n=======\n>>>>>>> two\n");

        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
        const auto isKept = [&](const char* tag)
        { return project.RunUntil([&] { return ReadText(UnsavedRows(m_Project)).find(tag) != std::string::npos; }); };
        ASSERT_TRUE(isKept("stone")) << "a crash now loses the setting";
        const auto written = fs::last_write_time(UnsavedRows(m_Project));
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(project.RunUntil([&] { return std::chrono::steady_clock::now() - start > std::chrono::seconds(2); }));
        EXPECT_EQ(fs::last_write_time(UnsavedRows(m_Project)), written) << "the editor writes the same rows again";

        WriteText(m_Project / "Assets" / "Tree.png", "tree");
        ASSERT_TRUE(RegisterAsTheWatcher(project, "Tree.png"));
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Tree.png"), kTags, "oak"));
        ASSERT_TRUE(isKept("oak"));
        CopyWithoutLocks(m_Project, crashed);
    }
    {
        OpenProject project(crashed);
        EXPECT_EQ(project.Tags("Rock.png"), "stone");
        EXPECT_EQ(project.Tags("Tree.png"), "oak");
        WriteText(crashed / "AssetDatabase.assetdb", clean);
        EXPECT_TRUE(project.RunUntil([&] { return !fs::exists(UnsavedRows(crashed)); }))
            << "a later start would take the old rows again";
        const std::string table = ReadText(crashed / "AssetDatabase.assetdb");
        EXPECT_NE(table.find("stone"), std::string::npos);
        EXPECT_NE(table.find("oak"), std::string::npos);
    }
    fs::remove_all(crashed);
}

// A project can have .Editor under version control for its settings. The rows that wait belong to one computer.
TEST_F(AssetDbBranchChange, GitDoesNotSeeTheRowsThatWaitForTheCorrection)
{
    if (!GitFolder::IsGitInstalled())
        GTEST_SKIP() << "git is not on the path";
    m_Git.Init();
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    WriteText(m_Project / ".Editor" / "ProjectSettings.json", "{}\n");
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }
    WriteText(Table(), ReadText(Table()) + "<<<<<<< HEAD\n=======\n>>>>>>> two\n");
    m_Git.CommitAll("the markers");

    OpenProject project(m_Project);
    ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
    ASSERT_TRUE(project.RunUntil([&] { return fs::exists(UnsavedRows(m_Project)); }));
    EXPECT_EQ(m_Git.Run({"status", "--porcelain", "--untracked-files=all"}), "");
}

// A person corrects the table by hand, saves it with a slip and sees the slip after the message, also after a restart.
TEST_F(AssetDbBranchChange, ASlipInTheTableIsNamedAndNoSettingIsLost)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    std::string right;
    std::string wrong;
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Tree.png"), kTags, "wood"));
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        right = ReadText(Table());
        const size_t colon = right.rfind(R"(":"wood")");
        ASSERT_NE(colon, std::string::npos);
        wrong = right;
        wrong.erase(colon + 1, 1);
        WriteText(Table(), wrong);

        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(project.RunUntil([&] { return std::chrono::steady_clock::now() - start > std::chrono::seconds(3); }));
        EXPECT_EQ(project.Tags("Tree.png"), "wood");
        EXPECT_EQ(ReadText(Table()), wrong) << "the editor wrote over the correction";
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "Correct AssetDatabase.assetdb, line "), 1u);
    }
    {
        // The person closes the editor and opens it again, and the slip is still there.
        OpenProject project(m_Project);
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(project.RunUntil([&] { return std::chrono::steady_clock::now() - start > std::chrono::seconds(3); }));
        EXPECT_EQ(ReadText(Table()), wrong) << "the start wrote over the correction";
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "Correct AssetDatabase.assetdb, line "), 2u);

        WriteText(Table(), right);
        EXPECT_TRUE(project.RunUntil([&] { return ReadText(Table()).find("stone") != std::string::npos; }));
        EXPECT_EQ(project.Tags("Tree.png"), "wood");
        EXPECT_EQ(project.Tags("Rock.png"), "stone");
    }
    OpenProject project(m_Project);
    EXPECT_EQ(project.Tags("Tree.png"), "wood");
    EXPECT_EQ(project.Tags("Rock.png"), "stone");
}

// A newer version of the engine saved the table, and there each file has the GUID that has the other file's name here.
// An open project that git brings the table to keeps the rows from before, and a start does not open the project.
TEST_F(AssetDbBranchChange, ATableOfANewerVersionIsNeitherUsedNorWritten)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const auto messages = [&lines]
    {
        Logger::Log::Flush();
        return TestLog::CountLinesContaining(lines, "was saved by a newer version of the engine");
    };
    std::string right;
    std::string newer;
    {
        OpenProject project(m_Project);
        const GUID rock = project.GuidOf("Rock.png");
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        right = ReadText(Table());
        newer = GameEngine::TestUtils::AsNewerAssetTable(right);
        const size_t rockName = newer.find("Rock.png");
        const size_t treeName = newer.find("Tree.png");
        ASSERT_TRUE(rockName != std::string::npos && treeName != std::string::npos);
        newer.replace(rockName, 4, "Tree");
        newer.replace(treeName, 4, "Rock");
        WriteText(Table(), newer);
        // The two tables have one size, and Linux gives both one time when they are written within some milliseconds.
        fs::last_write_time(Table(), fs::last_write_time(Table()) + std::chrono::seconds(1));

        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        ASSERT_TRUE(project.RunUntil([&] { return std::chrono::steady_clock::now() > end; }));
        EXPECT_EQ(project.GuidOf("Rock.png"), rock);
        EXPECT_EQ(FileOf(project, rock), "Rock.png");
        EXPECT_EQ(messages(), 1u);
    }
    EXPECT_EQ(ReadText(Table()), newer) << "the open project wrote over the table";
    EXPECT_FALSE(UnsavedRows(m_Project).empty());
    {
        const size_t before = messages();
        OpenProject project(m_Project);
        EXPECT_FALSE(project.IsOpen());
        EXPECT_EQ(messages(), before + 1);
    }
    EXPECT_EQ(ReadText(Table()), newer) << "the start wrote over the table";

    WriteText(Table(), right);
    OpenProject project(m_Project);
    ASSERT_TRUE(project.IsOpen());
    EXPECT_EQ(project.Tags("Rock.png"), "stone") << "the setting waited";
    EXPECT_TRUE(project.RunUntil([&] { return ReadText(Table()).find("stone") != std::string::npos; }));
}

// The slip is in the row of an asset that a person changes, and the editor starts twice before the correction. An older
// line of the asset can stand above the one with the slip.
TEST_F(AssetDbBranchChange, ASlipInTheRowOfAChangedAssetKeepsTheChange)
{
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Tree.png"), kTags, "wood"));
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }
    const std::string oneLine = ReadText(Table());
    const size_t start = oneLine.rfind('\n', oneLine.rfind("wood")) + 1;
    std::string older = oneLine.substr(start, oneLine.find('\n', start) + 1 - start);
    older.replace(older.find("wood"), 4, "bark");
    const std::string twoLines = oneLine.substr(0, start) + older + oneLine.substr(start);
    for (const std::string& right : {oneLine, twoLines})
    {
        SCOPED_TRACE(right);
        WriteText(Table(), right);
        {
            OpenProject project(m_Project);
            WriteText(Table(), WithSlipAt(right, "wood"));
            ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Tree.png"), kTags, "oak"));
            ASSERT_TRUE(project.RunUntil([&] { return !UnsavedRows(m_Project).empty(); }));
        }
        for (int restart = 0; restart < 2; ++restart)
        {
            OpenProject project(m_Project);
            EXPECT_EQ(project.Tags("Tree.png"), "oak");
        }
        OpenProject project(m_Project);
        WriteText(Table(), right);
        EXPECT_TRUE(project.RunUntil([&] { return ReadText(Table()).find("oak") != std::string::npos; }));
        EXPECT_EQ(project.Tags("Tree.png"), "oak");
    }
}

// A folder with the name of the lock stands for a system that gives no lock, as some network drives do. A start takes
// the changes all the same, and says once that a second editor would not be seen.
TEST_F(AssetDbBranchChange, ASystemWithoutLocksKeepsTheUnsavedChanges)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    std::string clean;
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        clean = ReadText(Table());
        WriteText(Table(), clean + "<<<<<<< HEAD\n=======\n>>>>>>> two\n");
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
        ASSERT_TRUE(project.RunUntil([&] { return !UnsavedRows(m_Project).empty(); }));
    }
    const fs::path lock = UnsavedRows(m_Project).string() + ".lock";
    fs::remove(lock);
    ASSERT_TRUE(fs::create_directory(lock));
    WriteText(Table(), clean);

    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    OpenProject project(m_Project);
    EXPECT_EQ(project.Tags("Rock.png"), "stone");
    EXPECT_TRUE(project.RunUntil([&] { return UnsavedRows(m_Project).empty(); }));
    EXPECT_NE(ReadText(Table()).find("stone"), std::string::npos);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the system gives no lock"), 1u);
}

// The start gives the file of the unreadable row the GUID of its path. The row that a person corrects then wins again.
TEST_F(AssetDbBranchChange, ASlipInTheRowOfARenamedAssetIsCorrectedAfterTheStart)
{
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    GUID tree;
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Tree.png"), kTags, "wood"));
        tree = project.GuidOf("Tree.png");
        fs::rename(project.File("Tree.png"), project.File("Oak.png"));
        ASSERT_TRUE(project.Registry().TryRenameAssetPath(project.File("Tree.png"), project.File("Oak.png")));
        ASSERT_EQ(project.GuidOf("Oak.png"), tree);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }
    WriteTable([](AssetDatabase::AssetStore_TextJsonl&) {}); // one line for each row
    const std::string right = ReadText(Table());
    std::string wrong = right;
    const size_t colon = wrong.rfind(R"(":"wood")");
    ASSERT_NE(colon, std::string::npos);
    wrong.erase(colon + 1, 1);
    WriteText(Table(), wrong);
    {
        OpenProject project(m_Project);
        ASSERT_NE(project.GuidOf("Oak.png"), tree);
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(project.RunUntil([&] { return std::chrono::steady_clock::now() - start > std::chrono::seconds(2); }));
        ASSERT_EQ(ReadText(Table()), wrong);

        WriteText(Table(), right);
        EXPECT_TRUE(project.RunUntil([&] { return project.GuidOf("Oak.png") == tree; }));
        EXPECT_EQ(project.Tags("Oak.png"), "wood");
        EXPECT_EQ(project.Registry().GetRegisteredAssetPaths().size(), 1u);
    }
    OpenProject project(m_Project);
    EXPECT_EQ(project.Tags("Oak.png"), "wood");
    AssetMetadata metadata;
    ASSERT_TRUE(project.Registry().TryGetAssetMetadata(tree, metadata));
    EXPECT_EQ(metadata.Path.OnDisk(), project.File("Oak.png"));
}

// The table of a package inside the project is in version control too.
TEST_F(AssetDbBranchChange, ASettingOfAPackageWaitsForTheCorrectionOfItsTable)
{
    const fs::path package = m_Project / "Packages" / "Props";
    const fs::path table = package / "AssetDatabase.assetdb";
    const fs::path rock = package / "Assets" / "Rock.png";
    fs::create_directories(rock.parent_path());
    WriteText(rock, "rock");
    const auto open = [&](const std::function<void(AssetRegistry&)>& session)
    {
        OpenProject project(m_Project);
        AssetRegistry& registry = project.Registry();
        AssetSourceDesc source;
        source.Alias = "props";
        source.Root = package / "Assets";
        source.DerivedIdentity = true;
        source.AuthoritativeDbFile = table;
        source.CacheRoot = package / ".Cache";
        ASSERT_TRUE(registry.RegisterSource(source));
        ASSERT_TRUE(registry.RegisterAsset(rock, "props"));
        session(registry);
    };
    open([&](AssetRegistry& registry) { ASSERT_TRUE(registry.SetMetaValue(rock, kTags, "stone")); });
    const std::string right = ReadText(table);
    WriteText(table, right + "no row\n");

    open([&](AssetRegistry& registry) { ASSERT_TRUE(registry.SetMetaValue(rock, kTags, "granite")); });
    EXPECT_EQ(ReadText(table), right + "no row\n");
    WriteText(table, right);
    open(
        [&](AssetRegistry& registry)
        {
            std::string tags;
            EXPECT_TRUE(registry.TryGetMetaValue(rock, kTags, tags));
            EXPECT_EQ(tags, "granite");
        });
}

// Two editors have one project open while the table has merge markers. Each keeps its own changes, whichever closes
// first.
TEST_F(AssetDbBranchChange, TwoEditorsKeepTheChangesOfBothUntilTheMarkersAreGone)
{
    for (const char* file : {"Rock.png", "Tree.png"})
        WriteText(m_Project / "Assets" / file, file);
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }
    const std::string clean = ReadText(Table());
    for (const bool isFirstClosedFirst : {true, false})
    {
        SCOPED_TRACE(isFirstClosedFirst);
        WriteText(Table(), clean + "<<<<<<< HEAD\n=======\n>>>>>>> two\n");
        {
            std::optional<OpenProject> first(std::in_place, m_Project);
            std::optional<OpenProject> second(std::in_place, m_Project, ".Cache2");
            ASSERT_TRUE(first->Registry().SetMetaValue(first->File("Rock.png"), kTags, "stone"));
            ASSERT_TRUE(first->RunUntil([&] { return AllUnsavedRows(m_Project).size() == 1; }));
            ASSERT_TRUE(second->Registry().SetMetaValue(second->File("Tree.png"), kTags, "wood"));
            ASSERT_TRUE(second->RunUntil([&] { return AllUnsavedRows(m_Project).size() == 2; }));
            (isFirstClosedFirst ? first : second).reset();
        }
        WriteText(Table(), clean);
        OpenProject third(m_Project);
        EXPECT_EQ(third.Tags("Rock.png"), "stone");
        EXPECT_EQ(third.Tags("Tree.png"), "wood");
        EXPECT_TRUE(third.RunUntil([&] { return AllUnsavedRows(m_Project).empty(); }));
    }
}

// Two editors changed one setting while the table waits for a person. The session whose file was written last wins, and
// the Console names the value of the other one. This holds also when the slip is in the row of the asset.
TEST_F(AssetDbBranchChange, TheLastOfTwoEditorsWinsForOneSetting)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "pebble"));
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }
    const std::string right = ReadText(Table());
    for (const std::string& wrong : {right + "<<<<<<< HEAD\n=======\n>>>>>>> two\n", WithSlipAt(right, "pebble")})
    {
        SCOPED_TRACE(wrong);
        WriteText(Table(), right);
        {
            OpenProject first(m_Project);
            OpenProject second(m_Project, ".Cache2");
            WriteText(Table(), wrong);
            ASSERT_TRUE(first.Registry().SetMetaValue(first.File("Rock.png"), kTags, "stone"));
            ASSERT_TRUE(first.RunUntil([&] { return AllUnsavedRows(m_Project).size() == 1; }));
            ASSERT_TRUE(second.Registry().SetMetaValue(second.File("Rock.png"), kTags, "granite"));
            ASSERT_TRUE(second.RunUntil([&] { return AllUnsavedRows(m_Project).size() == 2; }));
        }
        std::vector<std::string> lines;
        const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        OpenProject third(m_Project);
        EXPECT_EQ(third.Tags("Rock.png"), "granite");
        WriteText(Table(), right);
        EXPECT_TRUE(third.RunUntil([&] { return ReadText(Table()).find("granite") != std::string::npos; }));
        EXPECT_EQ(third.Tags("Rock.png"), "granite");
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "The project keeps 'granite'. The other side had 'stone'."), 1u);
    }
}

// A project that never had unsaved changes has no folder for them, and its start says nothing about it.
TEST_F(AssetDbBranchChange, AStartWithoutUnsavedChangesIsQuiet)
{
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    {
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
    }
    Logger::Log::Flush();
    EXPECT_FALSE(fs::exists(m_Project / ".Editor" / "AssetDatabase"));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, ".Editor"), 0u);
}

// The changes of an editor that is still open are not those of a session that ended.
TEST_F(AssetDbBranchChange, AnEditorTakesNoChangeOfAnotherOneThatIsOpen)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    OpenProject first(m_Project);
    ASSERT_TRUE(first.Registry().SaveToFile({}));
    const std::string clean = ReadText(Table());
    WriteText(Table(), clean + "<<<<<<< HEAD\n=======\n>>>>>>> two\n");
    ASSERT_TRUE(first.Registry().SetMetaValue(first.File("Rock.png"), kTags, "stone"));
    ASSERT_TRUE(first.RunUntil([&] { return !UnsavedRows(m_Project).empty(); }));

    OpenProject second(m_Project, ".Cache2");
    EXPECT_EQ(second.Tags("Rock.png"), "none");
    ASSERT_TRUE(first.Registry().SetMetaValue(first.File("Rock.png"), kTags, "granite"));
    WriteText(Table(), clean);
    ASSERT_TRUE(first.RunUntil([&] { return ReadText(Table()).find("granite") != std::string::npos; }));
    ASSERT_TRUE(second.Registry().SaveToFile({}));
    EXPECT_TRUE(second.RunUntil([&] { return second.Tags("Rock.png") == "granite"; }));
    EXPECT_EQ(ReadText(Table()).find("stone"), std::string::npos) << "the second editor saved the older value";
}

#ifndef _WIN32
// The table has the changes, but their file cannot be deleted. The project tries again, and a start in this state brings
// no older value back.
TEST_F(AssetDbBranchChange, AFileOfUnsavedChangesThatStaysBringsNoOlderValueBack)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    const fs::path folder = m_Project / ".Editor" / "AssetDatabase";
    const auto allowDelete = [&](bool isAllowed)
    { fs::permissions(folder, isAllowed ? fs::perms::owner_all : fs::perms::owner_read | fs::perms::owner_exec); };
    std::string kept;
    {
        std::vector<std::string> lines;
        const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        OpenProject project(m_Project);
        ASSERT_TRUE(project.Registry().SaveToFile({}));
        const std::string clean = ReadText(Table());
        WriteText(Table(), clean + "<<<<<<< HEAD\n=======\n>>>>>>> two\n");
        ASSERT_TRUE(project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "stone"));
        ASSERT_TRUE(project.RunUntil([&] { return !UnsavedRows(m_Project).empty(); }));
        kept = ReadText(UnsavedRows(m_Project));

        allowDelete(false);
        WriteText(Table(), clean);
        const bool isSaved = project.RunUntil([&] { return ReadText(Table()).find("stone") != std::string::npos; });
        const bool isThere = !UnsavedRows(m_Project).empty();
        const std::string rest = ReadText(UnsavedRows(m_Project));
        const bool isChanged = project.Registry().SetMetaValue(project.File("Rock.png"), kTags, "granite") &&
                               project.Registry().SaveToFile({});
        allowDelete(true);
        ASSERT_TRUE(isSaved && isChanged);
        if (!isThere)
            GTEST_SKIP() << "this account can delete a file in a folder without write permission";
        EXPECT_EQ(rest, "") << "a start can bring the older value back";
        EXPECT_TRUE(project.RunUntil([&] { return UnsavedRows(m_Project).empty(); })) << "nothing tries again";
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "could not be deleted"), 1u);
    }
    // The editor stopped after its save, before it could delete or empty the file.
    WriteText(folder / "Unsaved-stays.assetdb", kept);
    OpenProject project(m_Project);
    EXPECT_EQ(project.Tags("Rock.png"), "granite");
    EXPECT_TRUE(project.RunUntil([&] { return UnsavedRows(m_Project).empty(); }));
    EXPECT_EQ(SavedTags("Rock.png"), "granite");
}
#endif

// The table loses the row of the file that took a name, and the file stays. The one that had the name before keeps its
// settings: its row has the GUID that the path derives.
TEST_F(AssetDbBranchChange, ALostRowTakesNoSettingFromTheFileThatHadItsName)
{
    ForEachOrderOfNames(
        [&](const Names& names)
        {
            WriteTable([&](AssetDatabase::AssetStore_TextJsonl& table)
                       { ASSERT_TRUE(table.SetKeyValue(GuidOfName(names.Left), kTags, "stone", nullptr)); });
            ASSERT_EQ(SavedTags(names.Third), "stone");
            OpenProject project(m_Project);
            RemoveRow(GuidOfName(names.Taker));
            (void)project.Registry().JoinDatabaseFile();
            ASSERT_TRUE(project.Registry().SaveToFile({}));
            EXPECT_EQ(SavedTags(names.Third), "stone");
        });
}

TEST_F(AssetDbBranchChange, TwoEditorsOfOneProjectKeepTheSettingsOfBoth)
{
    WriteText(m_Project / "Assets" / "Rock.png", "rock");
    WriteText(m_Project / "Assets" / "Tree.png", "tree");
    OpenProject first(m_Project);
    ASSERT_TRUE(first.Registry().SaveToFile({}));
    OpenProject second(m_Project, ".Cache2");

    ASSERT_TRUE(first.Registry().SetMetaValue(first.File("Rock.png"), kTags, "stone"));
    ASSERT_TRUE(second.Registry().SetMetaValue(second.File("Tree.png"), kTags, "wood"));
    ASSERT_TRUE(first.Registry().SaveToFile({}));
    EXPECT_TRUE(second.RunUntil([&] { return second.Tags("Rock.png") == "stone"; }))
        << "the second editor does not see the setting of the first";
    ASSERT_TRUE(second.Registry().SaveToFile({}));
    EXPECT_TRUE(first.RunUntil([&] { return first.Tags("Tree.png") == "wood"; }));
    const std::string table = ReadText(Table());
    EXPECT_NE(table.find("stone"), std::string::npos);
    EXPECT_NE(table.find("wood"), std::string::npos);
}
