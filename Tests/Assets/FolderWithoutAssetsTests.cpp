// A start skips a folder whose write time is the one of the last close. A file in a folder changes the time of that
// folder only, so the start must know each folder below an unchanged one, also one that had no asset at the close.

#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/AssetSourceSnapshot.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "AssetDatabase/IAssetStore.h"
#include "Assets/AssetRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "ScopedUnreadableFile.h"
#include "TestTempDir.h"
#include "UnreadableFolder.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

void WriteTextFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
    ASSERT_TRUE(out.good()) << path.string();
}

class FolderWithoutAssets : public ::testing::Test
{
  protected:
    void SetUp() override { WriteTextFile(m_Textures / "Known.txt", "known"); }

    template <typename Body>
    void RunSession(Body&& body)
    {
        const AssetDatabase::AssetDatabasePaths paths = AssetDatabase::GetDefaultPathsForAssetRoot(m_Root.Path());
        AssetSourceDesc source{};
        source.Alias = "project";
        source.Root = m_Root.Path();
        source.DerivedIdentity = m_DerivesGuids;
        source.AuthoritativeDbFile = paths.authoritativeFile;
        source.CacheRoot = paths.cacheRoot;
        source.Priority = 100;
        JobSystem::WorkStealingThreadPool pool(2);
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(&pool));
        ASSERT_TRUE(registry.RegisterSource(source));
        registry.WaitForStartupScan();
        body(registry);
        registry.Shutdown();
    }

    template <typename Change>
    void CloseTheProjectAfter(Change&& change)
    {
        RunSession(
            [&](AssetRegistry& registry)
            {
                change(registry);
                GiveChangedFoldersAnOldTime();
            });
    }

    // The close takes a folder time as proof only when it is older than the file clock's step. A folder that this
    // session changed gets a time that no earlier session gave.
    void GiveChangedFoldersAnOldTime()
    {
        m_OldTime += std::chrono::seconds(1);
        for (const auto& entry : fs::recursive_directory_iterator(m_Root.Path()))
            if (entry.is_directory() && fs::last_write_time(entry.path()) > m_OldTime)
                fs::last_write_time(entry.path(), m_OldTime);
    }

    fs::path SnapshotFile() const
    {
        const fs::path cache = AssetDatabase::GetDefaultPathsForAssetRoot(m_Root.Path()).sqliteCacheFile;
        return cache.parent_path() / "watcher.snapshot.bin";
    }

    std::set<std::string> FoldersOfTheLastClose() const
    {
        fs::path mountRoot;
        uint64_t ignoreRules = 0;
        std::vector<AssetDatabase::AssetSourceSnapshotRecord> records;
        std::vector<AssetDatabase::AssetSourceSnapshotDirectory> folders;
        EXPECT_TRUE(AssetDatabase::AssetSourceSnapshot::Load(SnapshotFile(), nullptr, mountRoot, ignoreRules, records,
                                                             folders));
        std::set<std::string> names;
        for (const AssetDatabase::AssetSourceSnapshotDirectory& folder : folders)
            names.insert(folder.CanonicalPath);
        return names;
    }

    void ExpectTheNextStartFindsAFileIn(const fs::path& folder)
    {
        const fs::file_time_type parentTime = fs::last_write_time(m_Textures);
        const fs::path added = folder / "Added.txt";
        WriteTextFile(added, "added");
        ASSERT_EQ(fs::last_write_time(m_Textures), parentTime) << "the start walks the parent for its own time";
        RunSession(
            [&](AssetRegistry& registry)
            {
                ASSERT_TRUE(registry.ProjectSourcePinned()->SnapshotDirMtimeByPath.contains("Textures"))
                    << "without the list of the last close the start walks every folder";
                EXPECT_TRUE(registry.IsAssetRegistered(added)) << "the start did not find " << added.string();
            });
    }

    static std::string HashOf(const AssetRegistry& registry, const fs::path& file)
    {
        AssetDatabase::IAssetDbCache::FileFingerprint fingerprint;
        EXPECT_TRUE(registry.ProjectSourcePinned()->Cache->TryGetFileFingerprint(registry.GetAssetGUID(file),
                                                                                 fingerprint));
        return fingerprint.contentHash;
    }

    // No program can read `file` in the first session. The next one can, and the file and its folder keep their times.
    void ExpectTheNextStartReads(const fs::path& file)
    {
        WriteTextFile(file, "late");
        {
            const TestUtils::ScopedUnreadableFile held(file);
            if (!held.Holds())
                GTEST_SKIP() << "this user opens a file without the right to read it";
            CloseTheProjectAfter([&file](AssetRegistry& registry)
                                 { EXPECT_EQ(HashOf(registry, file), "") << "premise: the session read the file"; });
        }
        RunSession(
            [&file](AssetRegistry& registry)
            {
                ASSERT_TRUE(registry.ProjectSourcePinned()->SnapshotDirMtimeByPath.contains("Textures"))
                    << "without the list of the last close the start walks every folder";
                EXPECT_NE(HashOf(registry, file), "") << "the start did not read " << file.string();
            });
    }

    // Writes the table of the project without the row of `file`, as a checkout of another state does.
    void TakeTheRowOutOfTheTable(const fs::path& file) const
    {
        const fs::path table = AssetDatabase::GetDefaultPathsForAssetRoot(m_Root.Path()).authoritativeFile;
        const std::string path = file.lexically_relative(m_Root.Path()).generic_string();
        AssetDatabase::AssetStore_TextJsonl rows(nullptr), written(nullptr);
        ASSERT_TRUE(rows.LoadFromFile(table, nullptr));
        ASSERT_TRUE(rows.LookupGuidByPath(path)) << "premise: the table has the row";
        for (const AssetDatabase::AssetRecord& row : rows.EnumerateAssets())
            if (row.path != path)
                ASSERT_TRUE(written.UpsertAsset(row, nullptr));
        fs::remove(table);
        ASSERT_TRUE(written.SaveToFile(table, nullptr));
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_folder_without_assets")};
    const fs::path m_Textures = m_Root.Path() / "Textures";
    const fs::path m_New = m_Textures / "New";
    fs::file_time_type m_OldTime = fs::file_time_type::clock::now() - std::chrono::minutes(1);
    bool m_DerivesGuids = false;
};

// An asset whose file goes while no session sees it. A project derives its GUIDs and has the mark of a deleted file in
// its cache (true). A package with a manifest stores its GUIDs, and the mark is in the row (false).
class FileThatGoesUnseen : public FolderWithoutAssets, public ::testing::WithParamInterface<bool>
{
  protected:
    void SetUp() override
    {
        FolderWithoutAssets::SetUp();
        m_DerivesGuids = GetParam();
        WriteTextFile(m_Rock, "rock");
        WriteTextFile(m_Root.Path() / "Sounds" / "Bell.txt", "bell");
        // A project that derives its GUIDs has a cache only when it has its table already.
        RunSession([](AssetRegistry& registry) { ASSERT_TRUE(registry.SaveToFile({})); });
        CloseTheProjectAfter([this](AssetRegistry& registry) { m_Asset = registry.GetAssetGUID(m_Rock); });
        ASSERT_FALSE(m_Asset.IsNull());
    }

    // A session that sees one new file, so that its close writes a list, and not the `change` just before the close.
    template <typename Change>
    void CloseTheProjectAfterUnseen(Change&& change)
    {
        CloseTheProjectAfter(
            [&](AssetRegistry& registry)
            {
                WriteTextFile(m_Root.Path() / "Seen.txt", "seen");
                ASSERT_TRUE(registry.RegisterAsset(m_Root.Path() / "Seen.txt"));
                change();
            });
        ASSERT_TRUE(FoldersOfTheLastClose().contains("Textures"));
    }

    const fs::path m_Rock = m_Textures / "Rock.txt";
    GUID m_Asset;
};

} // namespace

TEST_F(FolderWithoutAssets, AFileInAnEmptyFolderIsFoundAtTheNextStart)
{
    fs::create_directories(m_New);
    CloseTheProjectAfter([](AssetRegistry&) {});
    ExpectTheNextStartFindsAFileIn(m_New);
}

TEST_F(FolderWithoutAssets, AFileBelowAnEmptyFolderIsFoundAtTheNextStart)
{
    fs::create_directories(m_New / "Deep");
    CloseTheProjectAfter([](AssetRegistry&) {});
    ExpectTheNextStartFindsAFileIn(m_New / "Deep");
}

TEST_F(FolderWithoutAssets, AFileInAFolderOfIgnoredFilesIsFoundAtTheNextStart)
{
    WriteTextFile(m_New / "Notes.tmp", "ignored");
    CloseTheProjectAfter([](AssetRegistry&) {});
    ExpectTheNextStartFindsAFileIn(m_New);
}

TEST_F(FolderWithoutAssets, AFileInAFolderOfFilesOfNoKnownTypeIsFoundAtTheNextStart)
{
    WriteTextFile(m_New / "Notes.of-no-type", "unknown");
    CloseTheProjectAfter([](AssetRegistry&) {});
    ExpectTheNextStartFindsAFileIn(m_New);
}

TEST_F(FolderWithoutAssets, AFileInAFolderWhoseLastAssetWasDeletedIsFoundAtTheNextStart)
{
    WriteTextFile(m_New / "Last.txt", "last");
    CloseTheProjectAfter(
        [this](AssetRegistry& registry)
        {
            fs::remove(m_New / "Last.txt");
            ASSERT_TRUE(registry.TryUnregisterAssetByPath(m_New / "Last.txt"));
        });
    ExpectTheNextStartFindsAFileIn(m_New);
}

TEST_F(FolderWithoutAssets, AFileInAFolderMadeInTheLastSessionIsFoundAtTheNextStart)
{
    CloseTheProjectAfter(
        [this](AssetRegistry& registry)
        {
            fs::create_directories(m_New);
            WriteTextFile(m_Textures / "Second.txt", "second");
            ASSERT_TRUE(registry.RegisterAsset(m_Textures / "Second.txt"));
        });
    ExpectTheNextStartFindsAFileIn(m_New);
}

// A file that comes just before the close, or that no watcher saw, has no row in the store.
TEST_F(FolderWithoutAssets, AFileThatTheLastSessionDidNotSeeIsFoundAtTheNextStart)
{
    CloseTheProjectAfter([](AssetRegistry&) {});
    const fs::path beside = m_Textures / "Unseen.txt";
    const fs::path below = m_New / "Unseen.txt";
    CloseTheProjectAfter(
        [&](AssetRegistry& registry)
        {
            WriteTextFile(m_Root.Path() / "Seen.txt", "seen");
            ASSERT_TRUE(registry.RegisterAsset(m_Root.Path() / "Seen.txt"));
            WriteTextFile(beside, "unseen");
            WriteTextFile(below, "unseen");
        });
    ASSERT_TRUE(FoldersOfTheLastClose().contains("Textures/New")) << "the later close wrote no list";
    RunSession(
        [&](AssetRegistry& registry)
        {
            EXPECT_TRUE(registry.IsAssetRegistered(beside));
            EXPECT_TRUE(registry.IsAssetRegistered(below));
        });
}

TEST_P(FileThatGoesUnseen, ADeletedFileIsMissingAtTheNextStart)
{
    CloseTheProjectAfterUnseen([this] { fs::remove(m_Rock); });
    RunSession(
        [this](AssetRegistry& registry)
        {
            const auto missing = registry.GetMissingAssets();
            ASSERT_EQ(missing.size(), 1u);
            EXPECT_EQ(missing[0].guid, m_Asset);
        });
}

TEST_P(FileThatGoesUnseen, AFileInAnotherFolderIsTheSameAssetAtTheNextStart)
{
    const fs::path moved = m_Root.Path() / "Sounds" / "Rock.txt";
    CloseTheProjectAfterUnseen([&] { fs::rename(m_Rock, moved); });
    RunSession(
        [&](AssetRegistry& registry)
        {
            const fs::path found = registry.FindAssetPath(registry.ResolveGuid(m_Asset));
            ASSERT_TRUE(fs::exists(found)) << "what uses the asset finds " << found.string();
            EXPECT_TRUE(fs::equivalent(found, moved)) << found.string();
        });
}

// Each start asks for the file of a marked row, so the folder does not count as changed for ever.
TEST_P(FileThatGoesUnseen, TheFolderOfAMissingFileCountsAsUnchanged)
{
    fs::remove(m_Rock);
    CloseTheProjectAfterUnseen([] {}); // the start of this session marks the asset
    RunSession(
        [this](AssetRegistry& registry)
        {
            ASSERT_EQ(registry.GetMissingAssets().size(), 1u);
            const auto project = registry.ProjectSourcePinned();
            const auto folder = project->SnapshotDirMtimeByPath.find("Textures");
            ASSERT_NE(folder, project->SnapshotDirMtimeByPath.end());
            EXPECT_EQ(folder->second, fs::last_write_time(m_Textures).time_since_epoch().count());
        });
}

INSTANTIATE_TEST_SUITE_P(Guids, FileThatGoesUnseen, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& test) { return test.param ? "Derived" : "Stored"; });

// The later close does not look into Textures again, because its time is the one of the first close.
TEST_F(FolderWithoutAssets, AFileInAnEmptyFolderIsFoundAfterALaterClose)
{
    fs::create_directories(m_New);
    CloseTheProjectAfter([](AssetRegistry&) {});
    const fs::path sound = m_Root.Path() / "Sounds" / "Bell.txt";
    CloseTheProjectAfter(
        [&sound](AssetRegistry& registry)
        {
            WriteTextFile(sound, "bell");
            ASSERT_TRUE(registry.RegisterAsset(sound));
        });
    ASSERT_TRUE(FoldersOfTheLastClose().contains("Sounds")) << "the later close wrote no list";
    ExpectTheNextStartFindsAFileIn(m_New);
}

// Rows that come from outside, as a pull with the project open brings them, have no fingerprint. Only a walk makes one,
// and without it a rename of the file with the project closed gives the asset another identity.
TEST_F(FolderWithoutAssets, AFileWithARowAloneGetsItsFingerprintAtTheNextStart)
{
    const GUID pulled = GUID::Generate();
    CloseTheProjectAfter(
        [&](AssetRegistry& registry)
        {
            WriteTextFile(m_New / "Pulled.txt", "pulled");
            AssetDatabase::AssetObservation row;
            row.guid = pulled;
            row.path = "Textures/New/Pulled.txt";
            AssetDatabase::AssetRecord record;
            ASSERT_EQ(registry.ProjectSourcePinned()->Store->MergeObservation(row, record, nullptr),
                      AssetDatabase::StoreMergeResult::Changed);
        });
    RunSession(
        [&](AssetRegistry& registry)
        {
            AssetDatabase::IAssetDbCache::FileFingerprint fingerprint;
            EXPECT_TRUE(registry.ProjectSourcePinned()->Cache->TryGetFileFingerprint(pulled, fingerprint));
            EXPECT_TRUE(fingerprint.valid);
        });
}

// The root has no time in the list, so each start looks at the files in it.
TEST_F(FolderWithoutAssets, AFileInTheRootThatWasNotReadGetsItsHashAtTheNextStart)
{
    ExpectTheNextStartReads(m_Root.Path() / "Late.txt");
}

TEST_F(FolderWithoutAssets, AFileInAFolderThatWasNotReadGetsItsHashAtTheNextStart)
{
    ExpectTheNextStartReads(m_Textures / "Late.txt");
}

// Each start tries to read such a file, because nothing else tells that it can be read now.
TEST_F(FolderWithoutAssets, AFileThatIsNeverReadWritesNothingAtALaterStart)
{
    const fs::path never = m_Textures / "Never.txt";
    WriteTextFile(never, "never");
    const TestUtils::ScopedUnreadableFile held(never);
    if (!held.Holds())
        GTEST_SKIP() << "this user opens a file without the right to read it";
    CloseTheProjectAfter([](AssetRegistry&) {});
    fs::last_write_time(SnapshotFile(), m_OldTime);
    for (int start = 0; start < 2; ++start)
        RunSession(
            [&never](AssetRegistry& registry)
            {
                EXPECT_TRUE(registry.IsAssetRegistered(never));
                const auto project = registry.ProjectSourcePinned();
                EXPECT_EQ(project->Cache->GetMutationCount(), project->SnapshotLoadTimeMutationCount)
                    << "the start wrote a row of the cache";
            });
    EXPECT_EQ(fs::last_write_time(SnapshotFile()), m_OldTime) << "a close wrote the snapshot again";
}

TEST_F(FolderWithoutAssets, AFileInAFolderThatGaveNoTimeIsFoundAtTheNextStart)
{
    const fs::path deep = m_New / "Deep";
    fs::create_directories(deep);
    std::error_code noTime;
    RunSession(
        [&](AssetRegistry&)
        {
            GiveChangedFoldersAnOldTime();
            // Now a listing of New still names Deep, and a question for the time of Deep fails.
            fs::permissions(m_New, fs::perms::owner_read);
            (void)fs::last_write_time(deep, noTime);
        });
    fs::permissions(m_New, fs::perms::owner_all);
    if (!noTime)
        GTEST_SKIP() << "this system, or this user, gets the time of a folder without the right to it";
    ExpectTheNextStartFindsAFileIn(deep);
}

// The last list names Deep. New has the time of that list, so it stays proven and is not read.
TEST_F(FolderWithoutAssets, AFileInAKnownFolderThatGaveNoTimeIsFoundAtTheNextStart)
{
    const fs::path deep = m_New / "Deep";
    fs::create_directories(deep);
    CloseTheProjectAfter([](AssetRegistry&) {});
    std::error_code noTime;
    std::optional<TestUtils::UnreadableFolder> lockedDeep;
    std::optional<TestUtils::UnreadableFolder> lockedNew;
    RunSession(
        [&](AssetRegistry& registry)
        {
            const fs::path seen = m_Root.Path() / "Seen.txt"; // A close writes a list only after a change.
            WriteTextFile(seen, "seen");
            ASSERT_TRUE(registry.RegisterAsset(seen));
            GiveChangedFoldersAnOldTime();
            lockedDeep.emplace(deep);
            lockedNew.emplace(m_New);
            (void)fs::last_write_time(deep, noTime);
        });
    lockedNew.reset();
    lockedDeep.reset();
    if (!noTime)
        GTEST_SKIP() << "this user gets the time of a folder without the right to it";
    EXPECT_TRUE(FoldersOfTheLastClose().contains("Textures/New/Deep"));
    ExpectTheNextStartFindsAFileIn(deep);
}

TEST_F(FolderWithoutAssets, TheListOfACloseHasNoFolderThatIsAFileNow)
{
    WriteTextFile(m_New / "Last.txt", "last");
    CloseTheProjectAfter([](AssetRegistry&) {});
    CloseTheProjectAfter(
        [this](AssetRegistry& registry)
        {
            fs::remove_all(m_New);
            WriteTextFile(m_New, "a file with the name of the folder");
            WriteTextFile(m_Textures / "Second.txt", "second");
            ASSERT_TRUE(registry.RegisterAsset(m_Textures / "Second.txt"));
        });
    EXPECT_EQ(FoldersOfTheLastClose(), (std::set<std::string>{"Textures"}));
}

// A file below a link can have a row, because an open or a file event gives it one.
TEST_F(FolderWithoutAssets, TheListOfACloseHasNoFolderBelowALink)
{
    const TestUtils::ScopedTempDir elsewhere{TestUtils::MakeUniqueTempDirectory("ge_folder_behind_a_link")};
    WriteTextFile(elsewhere.Path() / "Inside" / "Far.txt", "far");
    std::error_code error;
    fs::create_directory_symlink(elsewhere.Path(), m_Textures / "Linked", error);
    if (error)
        GTEST_SKIP() << "this user cannot make a link: " << error.message();
    CloseTheProjectAfter([this](AssetRegistry& registry)
                         { ASSERT_TRUE(registry.RegisterAsset(m_Textures / "Linked" / "Inside" / "Far.txt")); });
    EXPECT_EQ(FoldersOfTheLastClose(), (std::set<std::string>{"Textures"}));
}

TEST_F(FolderWithoutAssets, TheListOfACloseHasNoFolderThatTheScanIgnores)
{
    fs::create_directories(m_New);
    fs::create_directories(m_Textures / "node_modules" / "Inside");
    CloseTheProjectAfter([](AssetRegistry&) {});
    EXPECT_EQ(FoldersOfTheLastClose(), (std::set<std::string>{"Textures", "Textures/New"}));
}

// The save at the close joins the table with the file. A checkout just before it can take the row of a file that stays,
// and the folder of that file does not change.
TEST_F(FolderWithoutAssets, AFileThatLosesItsRowAtTheCloseIsFoundAtTheNextStart)
{
    const fs::path stays = m_Textures / "Stays.txt", known = m_Textures / "Known.txt";
    WriteTextFile(stays, "a file that stays");
    CloseTheProjectAfter([](AssetRegistry&) {});
    const fs::file_time_type folderTime = fs::last_write_time(m_Textures);
    RunSession(
        [&](AssetRegistry& registry)
        {
            ASSERT_TRUE(registry.SaveToFile({}));
            ASSERT_NO_FATAL_FAILURE(TakeTheRowOutOfTheTable(stays));
            ASSERT_TRUE(registry.SetMetaValue(known, "step", "1")) << "without a change the close saves no table";
        });
    ASSERT_EQ(fs::last_write_time(m_Textures), folderTime) << "the start walks the folder for its own time";

    RunSession(
        [&](AssetRegistry& registry)
        {
            ASSERT_TRUE(registry.ProjectSourcePinned()->SnapshotDirMtimeByPath.contains("Textures"))
                << "without the list of the last close the start walks every folder";
            EXPECT_TRUE(registry.IsAssetRegistered(stays)) << "the start did not find " << stays.string();
        });
}
