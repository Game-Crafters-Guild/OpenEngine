#include <gtest/gtest.h>

#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileRestorePoint.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "FileSystem/RenameWithRetry.h"
#include "FileSystem/ScopedFileLock.h"
#include "FileSystem/SharedFileRead.h"
#include "FileSystem/TreeRemoval.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace
{
using GameEngine::FileSystem::NoFileIoScope;

class NoFileIoScopeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // A death test re-runs this binary for its statement, so no thread of the parent is copied into it.
        GTEST_FLAG_SET(death_test_style, "threadsafe");
        m_File = std::filesystem::temp_directory_path() /
                 ("GE-NoFileIoScope-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::ofstream(m_File, std::ios::binary) << "bytes";
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove(m_File, error);
    }

    std::filesystem::path m_File;
};

#ifdef NDEBUG
#define GE_SKIP_WITHOUT_ASSERTS() GTEST_SKIP() << "the mark asserts only where assert is live"
#else
#define GE_SKIP_WITHOUT_ASSERTS() (void)0
#endif

TEST_F(NoFileIoScopeTest, TheMarkNestsAndEndsWithItsScope)
{
    EXPECT_FALSE(NoFileIoScope::IsOn());
    {
        const NoFileIoScope outer;
        {
            const NoFileIoScope inner;
            EXPECT_TRUE(NoFileIoScope::IsOn());
        }
        EXPECT_TRUE(NoFileIoScope::IsOn());
    }
    EXPECT_FALSE(NoFileIoScope::IsOn());
    // Outside the mark every helper reaches the disk.
    EXPECT_TRUE(GameEngine::FileSystem::ReadFileFacts(m_File).has_value());
    GameEngine::SharedFileReader reader;
    EXPECT_TRUE(reader.Open(m_File));
}

TEST_F(NoFileIoScopeTest, AFileOpenInsideTheMarkAsserts)
{
    GE_SKIP_WITHOUT_ASSERTS();
    EXPECT_DEATH(
        {
            const NoFileIoScope mark;
            GameEngine::SharedFileReader reader;
            (void)reader.Open(m_File);
        },
        "SharedFileReader::Open opens a file inside a NoFileIoScope mark");
}

TEST_F(NoFileIoScopeTest, APositionReadOfAnOpenFileInsideTheMarkAsserts)
{
    GE_SKIP_WITHOUT_ASSERTS();
    GameEngine::SharedFileReader reader;
    ASSERT_TRUE(reader.Open(m_File));
    EXPECT_DEATH(
        {
            const NoFileIoScope mark;
            char byte = 0;
            (void)reader.ReadAt(0, &byte, 1);
        },
        "SharedFileReader::ReadAt reads a file inside a NoFileIoScope mark");
}

TEST_F(NoFileIoScopeTest, AFactsReadInsideTheMarkAsserts)
{
    GE_SKIP_WITHOUT_ASSERTS();
    EXPECT_DEATH(
        {
            const NoFileIoScope mark;
            (void)GameEngine::FileSystem::ReadFileFacts(m_File);
        },
        "ReadFileFacts reads a file's facts inside a NoFileIoScope mark");
}

TEST_F(NoFileIoScopeTest, AnIdentityReadInsideTheMarkAsserts)
{
    GE_SKIP_WITHOUT_ASSERTS();
    EXPECT_DEATH(
        {
            const NoFileIoScope mark;
            (void)GameEngine::ReadFileIdentity(m_File);
        },
        "ReadFileIdentity opens a file inside a NoFileIoScope mark");
}

TEST_F(NoFileIoScopeTest, ALinkWalkInsideTheMarkAsserts)
{
    GE_SKIP_WITHOUT_ASSERTS();
    EXPECT_DEATH(
        {
            const NoFileIoScope mark;
            (void)GameEngine::FileSystem::PathAsOnDisk(m_File);
        },
        "PathAsOnDisk walks the disk inside a NoFileIoScope mark");
}

// Runs `call` inside a mark.
template <class Call>
void UnderTheMark(const Call& call)
{
    const NoFileIoScope mark;
    (void)call();
}

// Every other FileSystem call that reads, lists or writes the disk asserts inside the mark too.
TEST_F(NoFileIoScopeTest, TheListingCopyWriteAndLockCallsAssertInsideTheMark)
{
    GE_SKIP_WITHOUT_ASSERTS();
    namespace FileSystem = GameEngine::FileSystem;
    const std::filesystem::path folder = m_File.parent_path();
    const std::filesystem::path copy = m_File.string() + ".copy";
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::ListDirectories(folder); }), "ListDirectories lists a folder");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::ListFilesUnder(folder); }), "ListFilesUnder walks a folder");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::RemoveOrphanedTemporaryFiles(folder, ".none"); }),
                 "RemoveOrphanedTemporaryFiles lists a folder");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::IsNameTaken(m_File); }), "IsNameTaken stats a path");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::CopyFileContents(m_File, copy); }), "CopyFileContents copies a file");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::CopyTree(m_File, copy); }), "CopyTree copies a tree");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::FindNotCopied(m_File, copy); }), "FindNotCopied walks a tree");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::RemoveCopied({}); }), "RemoveCopied removes a copy");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::IsLink(m_File); }), "IsLink reads the disk");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::IsEntryOnDisk(m_File); }), "IsEntryOnDisk reads the disk");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::EntryAsOnDisk(m_File); }), "EntryAsOnDisk walks the disk");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::RenameWouldReplace(copy, m_File); }),
                 "RenameWouldReplace reads the disk");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::RenameToFreeName(copy, m_File); }),
                 "RenameToFreeName renames an item");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::PublishFile(copy, m_File); }), "PublishFile writes a file");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::ReplaceFileContents(copy, "bytes"); }),
                 "ReplaceFileContents writes a file");
    EXPECT_DEATH(UnderTheMark(
                     [&]
                     {
                         std::error_code error;
                         return FileSystem::RenameWithRetry(copy, m_File, [] { return false; }, error);
                     }),
                 "RenameWithRetry renames a file");
    EXPECT_DEATH(UnderTheMark(
                     [&]
                     {
                         std::string reason;
                         return FileSystem::FileRestorePoint().Capture(m_File, reason);
                     }),
                 "FileRestorePoint::Capture reads the disk");
    EXPECT_DEATH(UnderTheMark(
                     []
                     {
                         std::error_code error;
                         return FileSystem::FileRestorePoint().Restore(error);
                     }),
                 "FileRestorePoint::Restore writes a file");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::ScopedFileLock(m_File.string() + ".lock").IsLocked(); }),
                 "ScopedFileLock opens a lock file");
    EXPECT_DEATH(
        {
            ::JobSystem::WorkStealingThreadPool pool(0);
            FileSystem::TreeRemoval removal(pool);
            const NoFileIoScope mark;
            removal.Remove(folder / "no-such-tree");
        },
        "TreeRemoval::Remove removes a tree");
}

// The content's disk probes assert inside the mark: the disk arm of each form, and Find's stat under a folder source.
TEST_F(NoFileIoScopeTest, TheContentProbesAssertInsideTheMark)
{
    GE_SKIP_WITHOUT_ASSERTS();
    namespace FileSystem = GameEngine::FileSystem;
    FileSystem::ContentSources sources;
    sources.AddFolder(m_File.parent_path());
    EXPECT_DEATH(UnderTheMark([&] { return sources.Find(m_File); }), "ContentSources::Find stats a file");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::ContentOrDiskHasFile(m_File); }),
                 "ContentOrDiskHasFile stats a file");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::ContentOrDiskHasFolder(m_File.parent_path()); }),
                 "ContentOrDiskHasFolder stats a folder");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::ContentOrDiskHasEntry(m_File); }),
                 "ContentOrDiskHasEntry stats a path");
}

} // namespace
