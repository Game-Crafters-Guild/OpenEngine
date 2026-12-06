#include <gtest/gtest.h>

#include "FileSystem/FileIdentity.h"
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
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::CopyFileContents(m_File, copy); }), "CopyFileContents copies a file");
    EXPECT_DEATH(UnderTheMark([&] { return FileSystem::CopyTree(m_File, copy); }), "CopyTree copies a tree");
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

} // namespace
