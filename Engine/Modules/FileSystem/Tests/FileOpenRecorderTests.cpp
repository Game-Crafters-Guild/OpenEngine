// The file-open record: each file that SharedFileReader opens while the record is on is listed once, with
// its opens and the bytes read, sorted by path. A file that is not read is not listed, and nothing is
// listed while the record is off.

#include "FileSystem/FileOpenRecorder.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using GameEngine::ByteBuffer;
using GameEngine::FileOpenRecorder;
using GameEngine::RecordedFileOpen;
using GameEngine::ReadFileBytesShared;
using GameEngine::SharedFileReader;

namespace
{
// A folder of its own for each test, removed at the end; the record is ended so no test sees another's.
class FileOpenRecorderTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_Folder = std::filesystem::temp_directory_path() / (std::string("FileOpenRecorderTests-") + info->name());
        std::filesystem::remove_all(m_Folder);
        std::filesystem::create_directories(m_Folder);
    }

    void TearDown() override
    {
        (void)FileOpenRecorder::Stop();
        std::error_code ec;
        std::filesystem::remove_all(m_Folder, ec);
    }

    std::filesystem::path WriteFile(const std::string& name, const std::string& text) const
    {
        const std::filesystem::path path = m_Folder / name;
        std::ofstream(path, std::ios::binary) << text;
        return path;
    }

    std::filesystem::path m_Folder;
};

void ReadWhole(const std::filesystem::path& path)
{
    ByteBuffer bytes;
    ASSERT_TRUE(ReadFileBytesShared(path, bytes));
}
} // namespace

TEST_F(FileOpenRecorderTest, AReadFileIsListedWithItsOpensAndBytes)
{
    const std::filesystem::path read = WriteFile("read.bin", "0123456789");
    const std::filesystem::path unread = WriteFile("unread.bin", "abc");

    FileOpenRecorder::Start();
    ReadWhole(read);
    ReadWhole(read);
    const std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();

    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].Path, GameEngine::PathToUtf8(read));
    EXPECT_EQ(files[0].Opens, 2u);
    EXPECT_EQ(files[0].BytesRead, 20u);
}

// On Windows the active code page (for example 1252) has no character for this name.
TEST_F(FileOpenRecorderTest, ANameOutsideTheActiveCodePageIsListedAsUtf8)
{
    const std::filesystem::path read = m_Folder / std::filesystem::path(u8"中文.bin");
    std::ofstream(read, std::ios::binary) << "0123";

    FileOpenRecorder::Start();
    ReadWhole(read);
    const std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();

    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].Path, GameEngine::PathToUtf8(read));
    EXPECT_EQ(files[0].BytesRead, 4u);
}

TEST_F(FileOpenRecorderTest, FilesAreSortedByPath)
{
    const std::filesystem::path b = WriteFile("b.txt", "b");
    const std::filesystem::path a = WriteFile("a.txt", "a");
    const std::filesystem::path c = WriteFile("c.txt", "c");

    FileOpenRecorder::Start();
    ReadWhole(c);
    ReadWhole(a);
    ReadWhole(b);
    const std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();

    ASSERT_EQ(files.size(), 3u);
    EXPECT_EQ(files[0].Path, GameEngine::PathToUtf8(a));
    EXPECT_EQ(files[1].Path, GameEngine::PathToUtf8(b));
    EXPECT_EQ(files[2].Path, GameEngine::PathToUtf8(c));
}

TEST_F(FileOpenRecorderTest, NothingIsRecordedWhileTheRecordIsOff)
{
    const std::filesystem::path path = WriteFile("off.txt", "off");
    ReadWhole(path);
    EXPECT_TRUE(FileOpenRecorder::Stop().empty());

    FileOpenRecorder::Start();
    EXPECT_TRUE(FileOpenRecorder::Stop().empty());
    ReadWhole(path);
    EXPECT_TRUE(FileOpenRecorder::Stop().empty()) << "Stop ends the record";
}

// A relative open is recorded as the absolute file it opened, so a reader of the record never guesses the folder.
TEST_F(FileOpenRecorderTest, ARelativeOpenIsRecordedAsTheAbsolutePath)
{
    // The file is in the working folder and is opened by its bare name, so the test holds when temp is on another drive.
    const std::filesystem::path name = "FileOpenRecorderTests-relative.txt";
    const std::filesystem::path path = std::filesystem::current_path() / name;
    std::ofstream(path, std::ios::binary) << "rel";

    FileOpenRecorder::Start();
    ReadWhole(name);
    const std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();
    std::error_code ec;
    const bool samePath =
        files.size() == 1 && std::filesystem::equivalent(GameEngine::PathFromUtf8(files[0].Path), path, ec);
    std::filesystem::remove(path, ec);
    ASSERT_EQ(files.size(), 1u);
    EXPECT_TRUE(GameEngine::PathFromUtf8(files[0].Path).is_absolute()) << files[0].Path;
    EXPECT_TRUE(samePath) << files[0].Path;
}

// A reader opened in an earlier record, or moved to another object, adds its bytes to the right file.
TEST_F(FileOpenRecorderTest, BytesFollowAMovedReaderAndNotAnEndedRecord)
{
    const std::filesystem::path path = WriteFile("moved.bin", "12345678");

    FileOpenRecorder::Start();
    SharedFileReader opened(path);
    SharedFileReader moved = std::move(opened);
    char buffer[8] = {};
    EXPECT_EQ(opened.Read(buffer, 4), -1);
    EXPECT_EQ(moved.Read(buffer, 4), 4);
    std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].Opens, 1u);
    EXPECT_EQ(files[0].BytesRead, 4u);

    // The new record's first file has the index that the ended record gave `moved`.
    const std::filesystem::path other = WriteFile("other.bin", "ab");
    FileOpenRecorder::Start();
    ReadWhole(other);
    EXPECT_EQ(moved.Read(buffer, 4), 4);
    files = FileOpenRecorder::Stop();
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].Path, GameEngine::PathToUtf8(other));
    EXPECT_EQ(files[0].BytesRead, 2u) << "a reader from an ended record adds nothing to a new record";
}

// Reads happen on job threads: opens from many threads at once are all counted.
TEST_F(FileOpenRecorderTest, OpensFromManyThreadsAreAllCounted)
{
    const std::filesystem::path path = WriteFile("shared.txt", "xy");
    constexpr int kThreads = 8;
    constexpr int kReadsPerThread = 50;

    FileOpenRecorder::Start();
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&path] {
            for (int i = 0; i < kReadsPerThread; ++i)
                ReadWhole(path);
        });
    }
    for (std::thread& thread : threads)
        thread.join();
    const std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();

    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].Opens, static_cast<uint64_t>(kThreads * kReadsPerThread));
    EXPECT_EQ(files[0].BytesRead, static_cast<uint64_t>(kThreads * kReadsPerThread * 2));
}
