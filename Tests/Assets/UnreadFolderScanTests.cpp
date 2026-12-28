// A folder that gives no list or no answer hides no other folder, and the files in it do not count as gone.

#include "AssetCore/AssetIgnoreRules.h"
#include "AssetCore/AssetTreeWalk.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/AssetSourceSnapshot.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "AssetDatabase/IAssetStore.h"
#include "Assets/AssetRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"
#include "UnreadableFolder.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace GameEngine
{
namespace
{
namespace fs = std::filesystem;

void WriteTextFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
    ASSERT_TRUE(out.good()) << path.string();
}

// Gives no list of `folder` while it lives. On Windows it has the folder open for itself alone, as a tool that works
// in it can: that is no matter of rights. The files in the folder still give an answer there.
class RefusingFolder
{
  public:
#ifdef _WIN32
    explicit RefusingFolder(const fs::path& folder)
        : m_Handle(::CreateFileW(folder.c_str(), FILE_LIST_DIRECTORY, 0, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr))
    {
    }
    ~RefusingFolder()
    {
        if (m_Handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(m_Handle);
    }
    bool Refuses() const { return m_Handle != INVALID_HANDLE_VALUE; }
#else
    explicit RefusingFolder(const fs::path& folder) : m_Folder(folder) {}
    // False for a user whose rights pass over those of the folder.
    bool Refuses() const { return m_Folder.IsUnreadable(); }
#endif
    RefusingFolder(const RefusingFolder&) = delete;
    RefusingFolder& operator=(const RefusingFolder&) = delete;

  private:
#ifdef _WIN32
    const HANDLE m_Handle;
#else
    const TestUtils::UnreadableFolder m_Folder;
#endif
};

class UnreadFolderScan : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        WriteTextFile(m_First, "first");
        WriteTextFile(m_Second, "second");
        WriteTextFile(m_BelowSecond, "below");
        WriteTextFile(m_Third, "third");
    }

    struct WalkResult
    {
        std::vector<fs::path> Unread;
        std::set<std::string> Files;
    };

    // Walks the root. The first file that comes from one of the three folders calls `change` with another one, which
    // the walk has in its list and has not read. A walk takes its list from one end, so the middle one is safe.
    WalkResult WalkWithAChange(const std::function<void(const fs::path& folder)>& change) const
    {
        const AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
        std::vector<fs::path> folders;
        bool isChanged = false;
        WalkResult result;
        const auto take = [&](fs::path& path, const fs::directory_entry&, bool isFolder)
        {
            if (isFolder)
            {
                folders.push_back(path);
                return AssetWalkStep::Continue;
            }
            if (!isChanged)
                change(folders.at(1));
            isChanged = true;
            result.Files.insert(path.filename().string());
            return AssetWalkStep::Continue;
        };
        result.Unread = WalkAssetTree(m_Root.Path(), rules, take);
        return result;
    }

    // One session of the editor. `hasJobs` false scans on the thread that opens the project.
    void RunSession(const std::function<void(AssetRegistry&)>& body, bool hasJobs = true, uint32_t ghostSessions = 0)
    {
        const AssetDatabase::AssetDatabasePaths paths = AssetDatabase::GetDefaultPathsForAssetRoot(m_Root.Path());
        AssetSourceDesc project;
        project.Alias = "project";
        project.Root = m_Root.Path();
        project.DerivedIdentity = true;
        project.AuthoritativeDbFile = paths.authoritativeFile;
        project.CacheRoot = paths.cacheRoot;
        project.GhostRetentionSessions = ghostSessions;
        std::optional<JobSystem::WorkStealingThreadPool> pool;
        if (hasJobs)
            pool.emplace(2);
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(pool ? &*pool : nullptr));
        ASSERT_TRUE(registry.RegisterSource(project));
        registry.WaitForStartupScan();
        body(registry);
        registry.Shutdown();
    }

    // The first session makes the database, the second one the cache with the fingerprints and the list of folders.
    void MakeKnownProject()
    {
        RunSession([](AssetRegistry& registry) { ASSERT_TRUE(registry.SaveToFile({})); });
        RunSession(
            [this](AssetRegistry& registry)
            {
                ASSERT_TRUE(registry.ProjectSourcePinned()->Cache);
                m_FirstGuid = registry.GetAssetGUID(m_First);
                m_SecondGuid = registry.GetAssetGUID(m_Second);
                for (const char* folder : {"A", "B", "B/Deep", "C"})
                    GiveAnOldTime(m_Root.Path() / folder);
            });
        ASSERT_FALSE(m_FirstGuid.IsNull() || m_SecondGuid.IsNull());
        ASSERT_EQ(ProvenFoldersOfTheLastClose(), (std::set<std::string>{"A", "B", "B/Deep", "C"}));
    }

    // The close takes a folder time as proof only when it is older than the file clock's step. Each call gives a time
    // that no earlier call gave.
    void GiveAnOldTime(const fs::path& folder)
    {
        m_OldTime += std::chrono::seconds(1);
        fs::last_write_time(folder, m_OldTime);
    }

    // The folders that the next start skips when their time is the same.
    std::set<std::string> ProvenFoldersOfTheLastClose() const
    {
        fs::path mountRoot;
        uint64_t ignoreRules = 0;
        std::vector<AssetDatabase::AssetSourceSnapshotRecord> records;
        std::vector<AssetDatabase::AssetSourceSnapshotDirectory> folders;
        const fs::path cache = AssetDatabase::GetDefaultPathsForAssetRoot(m_Root.Path()).sqliteCacheFile;
        EXPECT_TRUE(AssetDatabase::AssetSourceSnapshot::Load(cache.parent_path() / "watcher.snapshot.bin", nullptr,
                                                             mountRoot, ignoreRules, records, folders));
        std::set<std::string> names;
        for (const AssetDatabase::AssetSourceSnapshotDirectory& folder : folders)
            if (folder.Mtime != std::numeric_limits<int64_t>::min())
                names.insert(folder.CanonicalPath);
        return names;
    }

    void ExpectTheScanGoesOnPastARefusingFolder(bool hasJobs)
    {
        ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
        const std::vector<fs::path> added{m_First.parent_path() / "New.txt", m_Second.parent_path() / "New.txt",
                                          m_Third.parent_path() / "New.txt"};
        for (const fs::path& file : added)
        {
            WriteTextFile(file, file.string());
            GiveAnOldTime(file.parent_path());
        }
        {
            const RefusingFolder refusing(m_Second.parent_path());
            if (!refusing.Refuses())
                GTEST_SKIP() << "this user reads each folder";
            RunSession(
                [&](AssetRegistry& registry)
                {
                    EXPECT_TRUE(registry.IsAssetRegistered(added[0]));
                    EXPECT_FALSE(registry.IsAssetRegistered(added[1]));
                    EXPECT_TRUE(registry.IsAssetRegistered(added[2]));
                    EXPECT_EQ(registry.ScanDirectoryAsync(m_Root.Path()).get().Status, AssetScanStatus::Partial);
                },
                hasJobs);
            const std::set<std::string> proven = ProvenFoldersOfTheLastClose();
            EXPECT_TRUE(proven.contains("A") && proven.contains("C")) << "one folder costs the others their time";
            EXPECT_FALSE(proven.contains("B"));
        }
        RunSession([&](AssetRegistry& registry) { EXPECT_TRUE(registry.IsAssetRegistered(added[1])); }, hasJobs);
    }

    // After the sessions that could not read the file at its new path.
    void ExpectTheReferencesOfTheFirstFileLeadTo(const fs::path& moved)
    {
        RunSession(
            [&](AssetRegistry& registry)
            {
                const GUID newGuid = registry.GetAssetGUID(moved);
                ASSERT_FALSE(newGuid.IsNull());
                EXPECT_EQ(registry.ResolveGuid(m_FirstGuid), newGuid) << "the references to the renamed file are lost";
            },
            /*hasJobs=*/true, /*ghostSessions=*/1);
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_unread_folder")};
    const fs::path m_First = m_Root.Path() / "A" / "First.txt";
    const fs::path m_Second = m_Root.Path() / "B" / "Second.txt";
    const fs::path m_BelowSecond = m_Root.Path() / "B" / "Deep" / "Below.txt";
    const fs::path m_Third = m_Root.Path() / "C" / "Third.txt";
    GUID m_FirstGuid;
    GUID m_SecondGuid;
    fs::file_time_type m_OldTime = fs::file_time_type::clock::now() - std::chrono::hours(1);
};

} // namespace

TEST_F(UnreadFolderScan, AFolderThatGoesAwayDuringTheWalkHidesNoOther)
{
    fs::remove_all(m_BelowSecond.parent_path()); // One file in each of three folders.
    const WalkResult walk = WalkWithAChange([](const fs::path& folder) { fs::remove_all(folder); });
    EXPECT_EQ(walk.Files.size(), 2u);
    EXPECT_TRUE(walk.Unread.empty()) << "a folder that is gone has nothing more to read";
}

TEST_F(UnreadFolderScan, AFolderThatRefusesDuringTheWalkHidesNoOther)
{
    fs::remove_all(m_BelowSecond.parent_path()); // One file in each of three folders.
    std::optional<RefusingFolder> refusing;
    fs::path refusingFolder;
    const WalkResult walk = WalkWithAChange(
        [&](const fs::path& folder)
        {
            refusing.emplace(folder);
            refusingFolder = folder;
        });
    ASSERT_TRUE(refusing);
    if (!refusing->Refuses())
        GTEST_SKIP() << "this user reads each folder";
    EXPECT_EQ(walk.Files.size(), 2u);
    EXPECT_EQ(walk.Unread, std::vector<fs::path>{refusingFolder});
}

TEST_F(UnreadFolderScan, ARootThatIsNotThereIsNotRead)
{
    const fs::path root = m_Root.Path() / "Gone";
    const auto take = [](fs::path&, const fs::directory_entry&, bool) { return AssetWalkStep::Continue; };
    EXPECT_EQ(WalkAssetTree(root, AssetIgnoreRules::CreateDefault(), take), std::vector<fs::path>{root});
}

TEST_F(UnreadFolderScan, AWalkEntersNoLinkToAFolderAndTakesALinkToAFile)
{
    const TestUtils::ScopedTempDir elsewhere{TestUtils::MakeUniqueTempDirectory("ge_unread_folder_links")};
    WriteTextFile(elsewhere.Path() / "Far.txt", "far");
    std::error_code error;
    fs::create_directory_symlink(elsewhere.Path(), m_Root.Path() / "LinkedFolder", error);
    if (!error)
        fs::create_directory_symlink(m_Root.Path(), m_Root.Path() / "A" / "Round", error);
    if (!error)
        fs::create_symlink(elsewhere.Path() / "Far.txt", m_Root.Path() / "LinkedFile.txt", error);
    if (!error)
        fs::create_symlink(elsewhere.Path() / "Nothing.txt", m_Root.Path() / "Dead.txt", error);
    if (error)
        GTEST_SKIP() << "this user cannot make a link: " << error.message();

    const std::vector<fs::path> files = ListAssetFiles(m_Root.Path(), AssetIgnoreRules::CreateDefault());
    EXPECT_EQ(std::set<fs::path>(files.begin(), files.end()),
              (std::set<fs::path>{m_First, m_Second, m_BelowSecond, m_Third, m_Root.Path() / "LinkedFile.txt"}));
}

TEST_F(UnreadFolderScan, TheStartupScanGoesOnPastAFolderThatRefuses)
{
    ExpectTheScanGoesOnPastARefusingFolder(/*hasJobs=*/true);
}

TEST_F(UnreadFolderScan, AScanWithoutAJobSystemGoesOnPastAFolderThatRefuses)
{
    ExpectTheScanGoesOnPastARefusingFolder(/*hasJobs=*/false);
}

// The close can read the folder, and each file in it has a record: only the scan knows that it compared nothing there.
TEST_F(UnreadFolderScan, AFileReplacedInAFolderThatTheScanCouldNotReadIsReadAtTheNextStart)
{
    ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
    const std::string newText = "another text with another size";
    for (const fs::path& file : {m_BelowSecond, m_Second})
    {
        fs::remove(file);
        WriteTextFile(file, newText);
        GiveAnOldTime(file.parent_path());
    }
    WriteTextFile(m_First.parent_path() / "New.txt", "new"); // A session without a change keeps the last list.
    GiveAnOldTime(m_First.parent_path());
    std::optional<RefusingFolder> refusing(std::in_place, m_Second.parent_path());
    if (!refusing->Refuses())
        GTEST_SKIP() << "this user reads each folder";
    RunSession([&](AssetRegistry&) { refusing.reset(); });
    EXPECT_EQ(ProvenFoldersOfTheLastClose(), (std::set<std::string>{"A", "C"}));

    RunSession(
        [&](AssetRegistry& registry)
        {
            for (const fs::path& file : {m_BelowSecond, m_Second})
            {
                AssetDatabase::IAssetDbCache::FileFingerprint fingerprint;
                ASSERT_TRUE(registry.ProjectSourcePinned()->Cache->TryGetFileFingerprint(registry.GetAssetGUID(file),
                                                                                         fingerprint));
                EXPECT_EQ(fingerprint.size, static_cast<int64_t>(newText.size())) << file.string();
            }
        });
    EXPECT_EQ(ProvenFoldersOfTheLastClose(), (std::set<std::string>{"A", "B", "B/Deep", "C"}));
}

// The new path of the file is in the folder that refuses, so the row looks like the row of a deleted file.
TEST_F(UnreadFolderScan, NoGhostIsCollectedWhileAFolderIsNotRead)
{
    ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
    const fs::path moved = m_Third.parent_path() / "Moved.txt";
    fs::rename(m_First, moved);
    {
        const RefusingFolder refusing(m_Third.parent_path());
        if (!refusing.Refuses())
            GTEST_SKIP() << "this user reads each folder";
        for (int session = 0; session < 3; ++session)
            RunSession([](AssetRegistry&) {}, /*hasJobs=*/true, /*ghostSessions=*/1);
    }
    ExpectTheReferencesOfTheFirstFileLeadTo(moved);
}

// The new path of the file is in the folder that refuses, and its copy is in a folder that the scan reads.
TEST_F(UnreadFolderScan, ACopyTakesNoReferencesWhileAFolderIsNotRead)
{
    ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
    const fs::path moved = m_Third.parent_path() / "Moved.txt";
    fs::rename(m_First, moved);
    WriteTextFile(m_First.parent_path() / "Copy.txt", "first");
    {
        const RefusingFolder refusing(m_Third.parent_path());
        if (!refusing.Refuses())
            GTEST_SKIP() << "this user reads each folder";
        RunSession([](AssetRegistry&) {});
    }
    ExpectTheReferencesOfTheFirstFileLeadTo(moved);
}

// Only the content tells this rename. It waits for the start that reads each folder.
TEST_F(UnreadFolderScan, ARenameThatOnlyTheContentTellsIsFoundAfterTheGap)
{
    ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
    const fs::path renamed = m_First.parent_path() / "Renamed.txt";
    WriteTextFile(renamed, "first"); // Before the old file goes, so it has another file id.
    fs::remove(m_First);
    GiveAnOldTime(m_Third.parent_path()); // Another time than in the list, so the scan enters the folder.
    {
        const RefusingFolder refusing(m_Third.parent_path());
        if (!refusing.Refuses())
            GTEST_SKIP() << "this user reads each folder";
        RunSession([this](AssetRegistry& registry)
                   { EXPECT_FALSE(registry.ProjectSourcePinned()->Store->ResolveRedirect(m_FirstGuid).has_value()); });
    }
    ExpectTheReferencesOfTheFirstFileLeadTo(renamed);
}

// Elsewhere than on Windows a folder with the right to list and without the right to enter tells the names of its
// files and nothing about them.
TEST_F(UnreadFolderScan, NoGhostIsCollectedWhileAFileGivesNoAnswer)
{
    ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
    const fs::path moved = m_Third.parent_path() / "Moved.txt";
    fs::rename(m_First, moved);
    fs::permissions(m_Third.parent_path(), fs::perms::owner_read);
    for (int session = 0; session < 3; ++session)
        RunSession([](AssetRegistry&) {}, /*hasJobs=*/true, /*ghostSessions=*/1);
    fs::permissions(m_Third.parent_path(), fs::perms::owner_all);
    ExpectTheReferencesOfTheFirstFileLeadTo(moved);
}

// The file is there and gives no answer. Its copy has the same content, so the start that gets an answer compares it.
TEST_F(UnreadFolderScan, ACopyTakesNoReferencesOfAFileThatGivesNoAnswer)
{
    ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
    const fs::path copy = m_Third.parent_path() / "Copy.txt";
    WriteTextFile(copy, "second");
    WriteTextFile(m_Third.parent_path() / "Other.txt", "a text of its own");
    GiveAnOldTime(m_Third.parent_path());
    GiveAnOldTime(m_Second.parent_path()); // Another time than in the list, so the start asks for the file.
    const auto expectItsOwnName = [this](AssetRegistry& registry)
    {
        const auto project = registry.ProjectSourcePinned();
        EXPECT_FALSE(project->Store->ResolveRedirect(m_SecondGuid).has_value()) << "the copy took the references";
        AssetDatabase::AssetRecord row;
        ASSERT_TRUE(project->Cache->TryGetAsset(m_SecondGuid, row));
        EXPECT_FALSE(row.missing);
    };
    std::optional<TestUtils::UnreadableFolder> lockedFile(std::in_place, m_Second);
    std::optional<TestUtils::UnreadableFolder> lockedFolder(std::in_place, m_Second.parent_path());
    std::error_code error;
    const bool hasNoAnswer = fs::status(m_Second, error).type() == fs::file_type::none;
    if (!hasNoAnswer)
    {
        lockedFolder.reset(); // The file gets its rights back only in a folder that has them.
        lockedFile.reset();
        GTEST_SKIP() << "this user gets an answer from each file";
    }
    RunSession(
        [&](AssetRegistry& registry)
        {
            expectItsOwnName(registry);
            const std::vector<AssetDatabase::IAssetDbCache::UnpairedFile> waiting =
                registry.ProjectSourcePinned()->Cache->EnumerateUnpairedFiles();
            EXPECT_EQ(waiting.size(), 1u) << "only the copy can be the file under a new path";
            for (const AssetDatabase::IAssetDbCache::UnpairedFile& file : waiting)
                EXPECT_EQ(file.Guid, registry.GetAssetGUID(copy));
            lockedFolder.reset();
            lockedFile.reset();
        });
    EXPECT_EQ(ProvenFoldersOfTheLastClose(), (std::set<std::string>{"A", "B/Deep", "C"}));
    RunSession(
        [&](AssetRegistry& registry)
        {
            expectItsOwnName(registry);
            EXPECT_TRUE(registry.ProjectSourcePinned()->Cache->EnumerateUnpairedFiles().empty());
        });
}

// The folder is empty after the rename and gives its list, so the scan has no gap. Elsewhere than on Windows the row of
// the renamed file gives no answer all the same, because this user cannot enter the folder.
TEST_F(UnreadFolderScan, ARenameOutOfAFolderThatGivesNoAnswerIsFoundLater)
{
    const fs::path folder = m_Second.parent_path();
    ASSERT_NO_FATAL_FAILURE(MakeKnownProject());
    fs::remove_all(m_BelowSecond.parent_path());
    const fs::path moved = m_Third.parent_path() / "Moved.txt";
    fs::rename(m_Second, moved);
    GiveAnOldTime(folder);
    fs::permissions(folder, fs::perms::owner_read);
    RunSession([](AssetRegistry&) {});
    fs::permissions(folder, fs::perms::owner_all);
    RunSession(
        [&](AssetRegistry& registry)
        {
            const GUID newGuid = registry.GetAssetGUID(moved);
            ASSERT_FALSE(newGuid.IsNull());
            EXPECT_EQ(registry.ResolveGuid(m_SecondGuid), newGuid) << "the references to the renamed file are lost";
        });
}

} // namespace GameEngine
