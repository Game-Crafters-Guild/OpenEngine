// A folder that goes or comes in one step (cut and paste, a move to the trash). Windows then reports only the folder,
// not its contents (the documentation of .NET's FileSystemWatcher, "Copy and move folders"). These tests report the
// changes to the watcher in that form on every platform.

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "ReportedFileChangesFixture.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{

class FileWatcherFolderEventsTest : public FileWatcherLostEventsTest
{
  protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(FileWatcherLostEventsTest::SetUp());
        m_Outside = TestUtils::MakeUniqueTempDirectory("ge_fw_outside");
    }

    void TearDown() override
    {
        FileWatcherLostEventsTest::TearDown();
        std::error_code ec;
        std::filesystem::remove_all(m_Outside, ec);
    }

    // Props with a file, a nested file, and files that the watcher ignores.
    void WriteProps()
    {
        std::filesystem::create_directories(m_Root / "Props" / "Rocks");
        std::filesystem::create_directories(m_Root / "Props" / "build");
        Write("Props/crate.bin", "crate");
        Write("Props/Rocks/boulder.bin", "boulder");
        Write("Props/Rocks/.hidden", "hidden");
        Write("Props/build/output.bin", "output");
    }

    void MoveOut(const char* folder) { std::filesystem::rename(m_Root / folder, m_Outside / folder); }
    void MoveIn(const char* folder) { std::filesystem::rename(m_Outside / folder, m_Root / folder); }

    std::filesystem::path m_Outside;
};

TEST_F(FileWatcherFolderEventsTest, EachFileOfAFolderThatGoesIsDeleted)
{
    WriteProps();
    std::filesystem::create_directories(m_Root / "Propshop");
    Write("Propshop/sign.bin", "sign");
    Snapshot();

    MoveOut("Props");
    Report(FileChangeType::Deleted, "Props");
    FireHeldEvents();
    const std::vector<std::string> expected = {"Deleted Props", "Deleted Props/Rocks/boulder.bin",
                                               "Deleted Props/crate.bin"};
    EXPECT_EQ(Heard(), expected);

    LoseEvents();
    FireHeldEvents();
    EXPECT_EQ(Heard(), expected) << "a later rescan reports a file again";
}

TEST_F(FileWatcherFolderEventsTest, EachFileOfAFolderThatComesIsCreated)
{
    WriteProps();
    MoveOut("Props");
    Snapshot();

    MoveIn("Props");
    Report(FileChangeType::Created, "Props");
    const std::vector<std::string> expected = {"Created Props", "Created Props/Rocks/boulder.bin",
                                               "Created Props/crate.bin"};
    EXPECT_EQ(Heard(), expected);

    LoseEvents();
    FireHeldEvents();
    EXPECT_EQ(Heard(), expected) << "a later rescan reports a file again";
}

// What comes while the watcher takes its first snapshot can be in the snapshot and in an event.
TEST_F(FileWatcherFolderEventsTest, WhatComesDuringTheFirstSnapshotIsHeard)
{
    WriteProps();
    Write("lamp.bin", "lamp");
    Snapshot();
    for (const char* name : {"lamp.bin", "Props", "Props/crate.bin"})
        Report(FileChangeType::Created, name);
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created Props", "Created Props/Rocks/boulder.bin",
                                                 "Created Props/crate.bin", "Created lamp.bin"}));
}

// The events of the old path are handled after the folder has its new one.
TEST_F(FileWatcherFolderEventsTest, EachFileOfAFolderThatIsRenamedRightAfterItCameIsCreated)
{
    Snapshot();
    WriteProps();
    Rename("Props", "Scenery");
    Report(FileChangeType::Created, "Props");
    Report(FileChangeType::Created, "Props/crate.bin");
    m_Events.clear();
    Report(FileChangeType::Renamed, "Scenery", "Props");
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created Scenery/Rocks/boulder.bin", "Created Scenery/crate.bin",
                                                 "Renamed Props -> Scenery"}));
}

// A copied folder is reported with an event for each file too. The files are there when the folder's event is handled.
TEST_F(FileWatcherFolderEventsTest, TheEventsOfTheFilesOfACopiedFolderAddNothing)
{
    Snapshot();
    WriteProps();
    for (const char* name : {"Props", "Props/crate.bin", "Props/Rocks", "Props/Rocks/boulder.bin"})
        Report(FileChangeType::Created, name);

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created Props", "Created Props/Rocks",
                                                 "Created Props/Rocks/boulder.bin", "Created Props/crate.bin"}));
}

// A copy can be in progress when the folder's event is handled.
TEST_F(FileWatcherFolderEventsTest, AFileThatIsWrittenAfterItsFolderWasReadIsHeard)
{
    Snapshot();
    WriteProps();
    Report(FileChangeType::Created, "Props");
    m_Events.clear();

    Rewrite("Props/crate.bin", "the whole crate");
    Write("Props/Rocks/pebble.bin", "pebble");
    Report(FileChangeType::Created, "Props/crate.bin");
    Report(FileChangeType::Created, "Props/Rocks/pebble.bin");
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created Props/Rocks/pebble.bin", "Modified Props/crate.bin"}));
}

TEST_F(FileWatcherFolderEventsTest, TheEventsOfTheFilesOfADeletedFolderAddNothing)
{
    const std::array orders = {std::array{"Props/crate.bin", "Props/Rocks/boulder.bin", "Props/Rocks", "Props"},
                               std::array{"Props", "Props/Rocks", "Props/Rocks/boulder.bin", "Props/crate.bin"}};
    for (const std::array<const char*, 4>& order : orders)
    {
        SCOPED_TRACE(order.front());
        WriteProps();
        Snapshot();
        std::filesystem::remove_all(m_Root / "Props");
        for (const char* name : order)
            Report(FileChangeType::Deleted, name);
        FireHeldEvents();
        EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted Props", "Deleted Props/Rocks",
                                                     "Deleted Props/Rocks/boulder.bin", "Deleted Props/crate.bin"}));
        m_Events.clear();
    }
}

// The platform reports a move to another parent folder as a folder that goes and one that comes.
TEST_F(FileWatcherFolderEventsTest, EachFileOfAFolderThatMovesToAnotherFolderIsRenamed)
{
    WriteProps();
    Snapshot();

    Rename("Props", "sub/Props");
    Report(FileChangeType::Deleted, "Props");
    // An event for a file after the one for its folder does not hide which file went.
    Report(FileChangeType::Deleted, "Props/crate.bin");
    Report(FileChangeType::Created, "sub/Props");
    FireHeldEvents();
    LoseEvents();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created sub/Props", "Deleted Props",
                                                 "Renamed Props/Rocks/boulder.bin -> sub/Props/Rocks/boulder.bin",
                                                 "Renamed Props/crate.bin -> sub/Props/crate.bin"}));
}

// The new path of a large folder can come in a later report. A file whose hold ends before that gets a new GUID.
TEST_F(FileWatcherFolderEventsTest, NoHoldOfAFolderThatGoesStartsBeforeEachFileIsHeld)
{
    WriteProps();
    Write("lamp.bin", "lamp");
    Snapshot();

    MoveOut("Props");
    Report(FileChangeType::Deleted, "lamp.bin");
    Report(FileChangeType::Deleted, "Props");
    const auto lastHeld =
        std::max(TimeOfLastEvent("Props/crate.bin"), TimeOfLastEvent("Props/Rocks/boulder.bin"));
    for (const char* name : {"lamp.bin", "Props/crate.bin", "Props/Rocks/boulder.bin"})
        EXPECT_GE(StartOfHold(name), lastHeld) << name;
}

// A folder is there, is renamed at once, and comes back later under its first name.
TEST_F(FileWatcherFolderEventsTest, EachFileOfAFolderThatWasGoneAtOnceBeforeIsDeleted)
{
    Snapshot();
    Report(FileChangeType::Created, "Props");
    WriteProps();
    Report(FileChangeType::Created, "Props");
    m_Events.clear();

    MoveOut("Props");
    Report(FileChangeType::Deleted, "Props");
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted Props", "Deleted Props/Rocks/boulder.bin",
                                                 "Deleted Props/crate.bin"}));
}

// The first event is handled when the file has left its new name too.
TEST_F(FileWatcherFolderEventsTest, AFileThatMovesTwiceAtOnceIsRenamed)
{
    for (const char* name : {"renamed.bin", "renamed and moved.bin", "moved and renamed.bin"})
        Write(name, name);
    Snapshot();

    Rename("renamed.bin", "sub/1.bin");
    Report(FileChangeType::Renamed, "between.bin", "renamed.bin");
    Report(FileChangeType::Renamed, "sub/1.bin", "between.bin");

    Rename("renamed and moved.bin", "sub/2.bin");
    Report(FileChangeType::Renamed, "2.bin", "renamed and moved.bin");
    Report(FileChangeType::Deleted, "2.bin");
    Report(FileChangeType::Created, "sub/2.bin");

    Rename("moved and renamed.bin", "sub/3.bin");
    Report(FileChangeType::Deleted, "moved and renamed.bin");
    Report(FileChangeType::Created, "sub/moved and renamed.bin");
    Report(FileChangeType::Renamed, "sub/3.bin", "sub/moved and renamed.bin");

    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created sub/moved and renamed.bin", "Renamed 2.bin -> sub/2.bin",
                                                 "Renamed between.bin -> sub/1.bin",
                                                 "Renamed moved and renamed.bin -> sub/3.bin",
                                                 "Renamed renamed and moved.bin -> 2.bin",
                                                 "Renamed renamed.bin -> between.bin"}));
}

// A scan does not follow a link to a folder.
TEST_F(FileWatcherFolderEventsTest, ALinkToAFolderReportsNoFile)
{
    WriteProps();
    MoveOut("Props");
    Snapshot();
    std::error_code error;
    std::filesystem::create_directory_symlink(m_Outside / "Props", m_Root / "Props", error);
    if (error)
        GTEST_SKIP() << "this user cannot make a link: " << error.message();
    Report(FileChangeType::Created, "Props");
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created Props"}));
}

// As a file that goes and returns to its path.
TEST_F(FileWatcherFolderEventsTest, AFolderThatIsBackAtOnceLosesNoFile)
{
    WriteProps();
    Snapshot();

    Report(FileChangeType::Deleted, "Props");
    Report(FileChangeType::Created, "Props");
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created Props", "Created Props/Rocks/boulder.bin",
                                                 "Created Props/crate.bin"}));
}

TEST_F(FileWatcherFolderEventsTest, ARenamedFolderIsOneEvent)
{
    WriteProps();
    Snapshot();

    Rename("Props", "Scenery");
    Report(FileChangeType::Renamed, "Scenery", "Props");
    LoseEvents();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Renamed Props -> Scenery"}));
}

TEST_F(FileWatcherFolderEventsTest, AWatcherOfOneFolderReportsNoFileOfASubfolder)
{
    WatchWithoutSubfolders();
    Snapshot();
    WriteProps();
    Report(FileChangeType::Created, "Props");
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created Props"}));
}

// The rescan that the watcher owes reports the files.
TEST_F(FileWatcherFolderEventsTest, AFolderThatCannotBeReadIsReadLater)
{
    std::filesystem::remove(m_Root / "sub");
    Snapshot();
    std::filesystem::create_directory(m_Root / "sub");
    Write("sub/nested.bin", "nested");
    SetReadable("sub", false);
    if (CanList("sub"))
        GTEST_SKIP() << "this user can list an unreadable directory";
    Report(FileChangeType::Created, "sub");
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created sub"}));
    EXPECT_TRUE(RescanOwed());

    SetReadable("sub", true);
    QuietSpanEndsAPollIntervalLater();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created sub", "Created sub/nested.bin"}));
}

// An open project that hears what the watcher reports.
class FolderEventsOfAProjectTest : public FileWatcherFolderEventsTest
{
  protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(FileWatcherFolderEventsTest::SetUp());
        WriteProps();
        // The GUID of a renamed file is not the one that its path gives, so a new registration cannot find it.
        Rename("Props/Rocks/boulder.bin", "Props/Rocks/stone.bin");
        // A removal takes the row out only in a project that had its asset table when it opened.
        ASSERT_NO_FATAL_FAILURE(OpenProject());
        ASSERT_TRUE(m_Assets->GetRegistry().SaveToFile({}));
        ASSERT_NO_FATAL_FAILURE(OpenProject());
        Rename("Props/Rocks/stone.bin", "Props/Rocks/boulder.bin");
        ASSERT_TRUE(m_Assets->RenameAssetPath(m_Root / "Props/Rocks/stone.bin", m_Root / "Props/Rocks/boulder.bin"));
        Snapshot();

        for (size_t index = 0; index < kFiles.size(); ++index)
        {
            m_Guids[index] = GuidIn("Props", kFiles[index]);
            ASSERT_FALSE(m_Guids[index].IsNull());
            ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(m_Root / "Props" / kFiles[index], kTags, kFiles[index]));
        }
    }

    void OpenProject()
    {
        m_Assets.reset();
        m_Assets = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Assets->Initialize(m_Root, nullptr, m_Root / "AssetDatabase.assetdb", m_Root / ".Cache"));
        m_Assets->WaitForStartupScan(kAssetSourceAliasProject);
    }

    GUID GuidIn(const char* folder, const char* file)
    {
        return m_Assets->GetRegistry().GetAssetGUID(m_Root / folder / file);
    }

    void TearDown() override
    {
        // Closes the files under m_Root.
        m_Assets.reset();
        FileWatcherFolderEventsTest::TearDown();
    }

    // What the project does with each event that the watcher reported.
    void ApplyEvents()
    {
        FireHeldEvents();
        for (const FileChangeEvent& event : std::exchange(m_Events, {}))
        {
            if (event.Type == FileChangeType::Deleted)
                m_Assets->UnregisterAssetPath(event.Path);
            else if (event.Type == FileChangeType::Renamed && m_Assets->RenameAssetPath(event.OldPath, event.Path))
                continue;
            else if (std::filesystem::is_regular_file(event.Path))
                EXPECT_TRUE(m_Assets->GetRegistry().RegisterAsset(event.Path, kAssetSourceAliasProject)) << event.Path;
        }
    }

    void ExpectEachRowIn(const char* folder)
    {
        for (size_t index = 0; index < kFiles.size(); ++index)
            ExpectRow(m_Root / folder / kFiles[index], index);
    }

    // `path` has the file that was kFiles[index] in Props.
    void ExpectRow(const std::filesystem::path& path, size_t index)
    {
        SCOPED_TRACE(path);
        EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(path), m_Guids[index]);
        std::string value;
        EXPECT_TRUE(m_Assets->GetRegistry().TryGetMetaValue(path, kTags, value));
        EXPECT_EQ(value, kFiles[index]) << "the import settings are not those of the file";
    }

    static constexpr const char* kTags = "tags";
    static constexpr std::array kFiles = {"crate.bin", "Rocks/boulder.bin"};
    std::unique_ptr<AssetManager> m_Assets;
    std::array<GUID, kFiles.size()> m_Guids;
};

TEST_F(FolderEventsOfAProjectTest, AFolderThatGoesAndComesBackKeepsTheRowOfEachFile)
{
    MoveOut("Props");
    Report(FileChangeType::Deleted, "Props");
    ApplyEvents();
    for (const char* file : kFiles)
        EXPECT_TRUE(GuidIn("Props", file).IsNull()) << file << " went with its folder and is still an asset";
    ASSERT_TRUE(m_Assets->GetRegistry().SaveToFile({}));

    MoveIn("Props");
    Report(FileChangeType::Created, "Props");
    ApplyEvents();
    ExpectEachRowIn("Props");
}

TEST_F(FolderEventsOfAProjectTest, AFolderThatMovesToAnotherFolderKeepsTheRowOfEachFile)
{
    Rename("Props", "sub/Props");
    Report(FileChangeType::Deleted, "Props");
    Report(FileChangeType::Created, "sub/Props");
    ApplyEvents();
    ExpectEachRowIn("sub/Props");
    EXPECT_TRUE(GuidIn("Props", kFiles.front()).IsNull());
}

// The events are handled after both steps.
TEST_F(FolderEventsOfAProjectTest, AFolderThatIsRenamedAndMovedAtOnceKeepsTheRowOfEachFile)
{
    Rename("Props", "sub/Scenery");
    Report(FileChangeType::Renamed, "Scenery", "Props");
    Report(FileChangeType::Deleted, "Scenery");
    Report(FileChangeType::Created, "sub/Scenery");
    ApplyEvents();
    ExpectEachRowIn("sub/Scenery");
}

// Files and folders change places through one or two other names. The events are handled after the last step. Each
// step stays in one folder, because Windows reports a move to another folder in another form.
TEST_F(FolderEventsOfAProjectTest, WhatChangesPlacesAtOnceKeepsItsGuidAndSettings)
{
    const auto swap = [this](const std::vector<std::pair<const char*, const char*>>& steps)
    {
        for (const auto& [from, to] : steps)
            Rename(from, to);
        for (const auto& [from, to] : steps)
            Report(FileChangeType::Renamed, to, from);
        ApplyEvents();
    };
    const auto moveToFolder = [this](const char* from, const char* to)
    {
        Rename(from, to);
        Report(FileChangeType::Deleted, from);
        Report(FileChangeType::Created, to);
        ApplyEvents();
    };
    const std::filesystem::path crate = m_Root / "Props/crate.bin";
    const std::filesystem::path boulder = m_Root / "Props/boulder.bin";
    moveToFolder("Props/Rocks/boulder.bin", "Props/boulder.bin");

    swap({{"Props/crate.bin", "Props/1.bin"},
          {"Props/boulder.bin", "Props/crate.bin"},
          {"Props/1.bin", "Props/boulder.bin"}});
    ExpectRow(boulder, 0);
    ExpectRow(crate, 1);

    swap({{"Props/crate.bin", "Props/1.bin"},
          {"Props/boulder.bin", "Props/2.bin"},
          {"Props/1.bin", "Props/boulder.bin"},
          {"Props/2.bin", "Props/crate.bin"}});
    ExpectRow(crate, 0);
    ExpectRow(boulder, 1);

    std::filesystem::create_directory(m_Root / "Scenery");
    moveToFolder("Props/crate.bin", "Scenery/crate.bin");
    swap({{"Props", "between"}, {"Scenery", "Props"}, {"between", "Scenery"}});
    ExpectRow(crate, 0);
    ExpectRow(m_Root / "Scenery/boulder.bin", 1);
}

TEST_F(FolderEventsOfAProjectTest, WhatIsRenamedAndGoesAtOnceComesBackWithItsSettings)
{
    Rename("Props", "Scenery");
    MoveOut("Scenery");
    Report(FileChangeType::Renamed, "Scenery", "Props");
    Report(FileChangeType::Deleted, "Scenery");
    ApplyEvents();
    for (const char* file : kFiles)
        EXPECT_TRUE(GuidIn("Scenery", file).IsNull() && GuidIn("Props", file).IsNull()) << file << " is still an asset";

    MoveIn("Scenery");
    Report(FileChangeType::Created, "Scenery");
    ApplyEvents();
    ExpectEachRowIn("Scenery");
}

// Two renames, one after the other: a file gets an ignored name, and an ignored file gets a watched one.
TEST_F(FolderEventsOfAProjectTest, AFileThatGetsAnIgnoredNameGivesItsGuidToNoOtherFile)
{
    Write("Props/barrel.tmp", "barrel");
    Rename("Props/crate.bin", "Props/crate.tmp");
    Rename("Props/barrel.tmp", "Props/barrel.bin");
    Request({{ChangeRecordAction::RenamedOldName, "Props/crate.bin"},
             {ChangeRecordAction::RenamedNewName, "Props/crate.tmp"},
             {ChangeRecordAction::RenamedOldName, "Props/barrel.tmp"},
             {ChangeRecordAction::RenamedNewName, "Props/barrel.bin"}});
    ApplyEvents();
    EXPECT_FALSE(GuidIn("Props", "barrel.bin").IsNull()) << "the file that came is no asset";
    EXPECT_NE(GuidIn("Props", "barrel.bin"), m_Guids[0]) << "a reference to the crate finds the barrel";
    EXPECT_TRUE(GuidIn("Props", "crate.bin").IsNull()) << "the file that went is still an asset";
}

TEST_F(FolderEventsOfAProjectTest, ARenamedFolderKeepsTheRowOfEachFile)
{
    Rename("Props", "Scenery");
    Report(FileChangeType::Renamed, "Scenery", "Props");
    ApplyEvents();
    ExpectEachRowIn("Scenery");
    EXPECT_TRUE(GuidIn("Props", kFiles.front()).IsNull());
}

} // namespace GameEngine
