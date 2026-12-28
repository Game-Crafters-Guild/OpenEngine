// The records that ReadDirectoryChangesW gives for a rename, with names that the watcher ignores (.tmp, for example).
// The records are given to the watcher in that form on every platform.

#include "FileWatcher/ChangeRecords.h"
#include "ReportedFileChangesFixture.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{

class FileWatcherChangeRecordsTest : public FileWatcherLostEventsTest
{
  protected:
    using enum ChangeRecordAction;
    using Lines = std::vector<std::string>;

    // The events of one request, in their order, before the watcher compares them with its files.
    static Lines EventsOf(const std::vector<ChangeRecord>& records)
    {
        const auto isWatched = [](const std::filesystem::path& path) { return path.extension() != ".tmp"; };
        Lines lines;
        for (const FileChangeEvent& event : EventsOfRecords(records, isWatched))
            lines.push_back(DescribeEvents({event}, {}).front());
        return lines;
    }
};

TEST_F(FileWatcherChangeRecordsTest, OnlyTheTwoNamesOfOneRenameArePaired)
{
    EXPECT_EQ(EventsOf({{RenamedOldName, "a"}, {RenamedNewName, "b"}}), (Lines{"Renamed a -> b"}));
    EXPECT_EQ(EventsOf({{RenamedOldName, "a"}, {RenamedNewName, "a.tmp"}}), (Lines{"Deleted a"}));
    EXPECT_EQ(EventsOf({{RenamedOldName, "b.tmp"}, {RenamedNewName, "b"}}), (Lines{"Renamed b"}));
    EXPECT_EQ(EventsOf({{RenamedOldName, "a.tmp"}, {RenamedNewName, "b.tmp"}}), (Lines{}));

    EXPECT_EQ(EventsOf({{RenamedOldName, "a"},
                        {RenamedNewName, "a.tmp"},
                        {RenamedOldName, "b.tmp"},
                        {RenamedNewName, "b"}}),
              (Lines{"Deleted a", "Renamed b"}))
        << "the names of two renames were paired";
    EXPECT_EQ(EventsOf({{RenamedOldName, "a"}, {RenamedOldName, "b"}, {RenamedNewName, "c"}}),
              (Lines{"Deleted a", "Renamed b -> c"}));
    EXPECT_EQ(EventsOf({{RenamedOldName, "a"}, {Modified, "c"}, {RenamedNewName, "b"}}),
              (Lines{"Deleted a", "Modified c", "Renamed b"}));
    EXPECT_EQ(EventsOf({{Added, "a"}, {RenamedOldName, "b"}}), (Lines{"Created a", "Deleted b"}))
        << "an old name waits for the records of another request";
}

// The watcher finds the file again by its identity when the records do not say it.
TEST_F(FileWatcherChangeRecordsTest, ARenameWhoseNamesComeInTwoRequestsIsARename)
{
    Write("old.bin", "old");
    Snapshot();
    Rename("old.bin", "new.bin");
    Request({{RenamedOldName, "old.bin"}});
    Request({{RenamedNewName, "new.bin"}});
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Renamed old.bin -> new.bin"}));
}

// The request with the new name can be lost, and the rescan can meet a folder that it cannot read yet.
TEST_F(FileWatcherChangeRecordsTest, ARenameWhoseNewNameIsLostIsARename)
{
    Write("old.bin", "old");
    Snapshot();
    Rename("old.bin", "new.bin");
    Request({{RenamedOldName, "old.bin"}});
    OweARescanThatJustWalked();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{})) << "the file counts as gone before the rescan has read the tree";

    QuietSpanEndsAPollIntervalLater();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Renamed old.bin -> new.bin"}));
}

TEST_F(FileWatcherChangeRecordsTest, AFileThatHadAnIgnoredNameIsCreatedOnce)
{
    Write("scene.tmp", "scene");
    Snapshot();
    Rename("scene.tmp", "scene.bin");
    Request({{RenamedOldName, "scene.tmp"}, {RenamedNewName, "scene.bin"}});
    EXPECT_EQ(Heard(), (Lines{"Created scene.bin"}));

    Write("other.tmp", "other");
    Rename("other.tmp", "other.bin");
    LoseEvents();
    Request({{RenamedOldName, "other.tmp"}, {RenamedNewName, "other.bin"}});
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Created other.bin", "Created scene.bin"})) << "a rescan found the file before";

    m_Events.clear();
    Write("last.tmp", "last");
    Rename("last.tmp", "last.bin");
    LoseEvents();
    Rewrite("last.bin", "last, with more text");
    Request({{RenamedNewName, "last.bin"}});
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Created last.bin", "Modified last.bin"})) << "a rescan found it before the last write";
}

// Three ways in which programs replace a file. The file was there before and after, so its content changed.
TEST_F(FileWatcherChangeRecordsTest, ASaveThroughAnIgnoredNameIsAModification)
{
    const auto save = [this](const char* text)
    {
        Write("scene.tmp", text);
        Rename("scene.tmp", "scene.bin");
        m_Events.clear();
    };
    Write("scene.bin", "first");
    Snapshot();

    save("second");
    Request({{Added, "scene.tmp"},
             {Removed, "scene.bin"},
             {RenamedOldName, "scene.tmp"},
             {RenamedNewName, "scene.bin"}});
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Modified scene.bin"})) << "a rename over the file";

    save("third");
    Request({{RenamedOldName, "scene.bin"}, {RenamedNewName, "scene.bin~1.tmp"}, {RenamedOldName, "scene.tmp"},
             {RenamedNewName, "scene.bin"}, {Removed, "scene.bin~1.tmp"}});
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Modified scene.bin"})) << "ReplaceFile with a backup";

    save("fourth");
    Request({{RenamedOldName, "scene.tmp"}, {RenamedNewName, "scene.bin"}});
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Modified scene.bin"})) << "a rename over the file without a record of its removal";
}

TEST_F(FileWatcherChangeRecordsTest, AFolderThatGetsAnIgnoredNameGoesAndComesBack)
{
    std::filesystem::create_directory(m_Root / "Props");
    Write("Props/crate.bin", "crate");
    Snapshot();

    Rename("Props", "obj");
    Request({{RenamedOldName, "Props"}, {RenamedNewName, "obj"}});
    FireHeldEvents();
    EXPECT_EQ(Heard(), (Lines{"Deleted Props", "Deleted Props/crate.bin"}));

    m_Events.clear();
    Rename("obj", "Props");
    Request({{RenamedOldName, "obj"}, {RenamedNewName, "Props"}});
    EXPECT_EQ(Heard(), (Lines{"Created Props", "Created Props/crate.bin"}));
}

} // namespace GameEngine
