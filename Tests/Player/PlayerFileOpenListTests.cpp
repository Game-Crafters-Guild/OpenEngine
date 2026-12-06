// The Player's --file-open-list: the files that the engine's shared file reader opened during the run,
// written once when the run ends, sorted, with a path under the content root relative to it.

#include "PlayerFileOpenList.h"

#include "FileSystem/FileOpenRecorder.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using GameEngine::FileOpenRecorder;
using GameEngine::PlayerFileOpenList;
using GameEngine::RecordedFileOpen;

namespace
{
class PlayerFileOpenListTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_Root = std::filesystem::temp_directory_path() / (std::string("PlayerFileOpenListTests-") + info->name());
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root / "Assets");
    }

    void TearDown() override
    {
        (void)FileOpenRecorder::Stop();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    std::filesystem::path WriteFile(const std::filesystem::path& relative, const std::string& text) const
    {
        const std::filesystem::path path = m_Root / relative;
        std::ofstream(path, std::ios::binary) << text;
        return path;
    }

    std::optional<std::string> ReadList(const std::filesystem::path& path) const
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return std::nullopt;
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    }

    std::filesystem::path m_Root;
};

void ReadWhole(const std::filesystem::path& path)
{
    GameEngine::ByteBuffer bytes;
    ASSERT_TRUE(GameEngine::ReadFileBytesShared(path, bytes));
}
} // namespace

TEST_F(PlayerFileOpenListTest, TheListIsWrittenOnceWhenTheRunEndsWithTheReadFilesOnly)
{
    const std::filesystem::path listPath = m_Root / "opened.txt";
    const std::filesystem::path scene = WriteFile("Assets/b.scene", "scene");
    const std::filesystem::path texture = WriteFile("Assets/a.png", "png!");
    WriteFile("Assets/never.png", "never");
    {
        const std::optional<PlayerFileOpenList> list = PlayerFileOpenList::Start(listPath, m_Root);
        ASSERT_TRUE(list);
        ReadWhole(scene);
        ReadWhole(texture);
        ReadWhole(scene);
        EXPECT_EQ(ReadList(listPath), "") << "the file is created at the start and written at the end of the run";
    }
    EXPECT_EQ(ReadList(listPath), "# file-open list: 2 file(s) opened through the engine's shared file reader; "
                                  "a path under " +
                                      GameEngine::PathToUtf8(m_Root) +
                                      " is relative to it, any other path is absolute"
                                      "\n# opens\tbytes\tpath\n1\t4\tAssets/a.png\n2\t10\tAssets/b.scene\n");
}

TEST_F(PlayerFileOpenListTest, WithoutAPathNothingIsRecordedOrWritten)
{
    {
        const std::optional<PlayerFileOpenList> list = PlayerFileOpenList::Start({}, m_Root);
        ASSERT_TRUE(list);
        ReadWhole(WriteFile("Assets/a.png", "png"));
    }
    EXPECT_TRUE(FileOpenRecorder::Stop().empty()) << "no record was started";
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(m_Root), std::filesystem::directory_iterator()), 1)
        << "only the Assets folder: no list was written";
}

TEST_F(PlayerFileOpenListTest, APathInAFolderThatDoesNotExistIsRefusedAtTheStart)
{
    EXPECT_FALSE(PlayerFileOpenList::Start(m_Root / "missing" / "opened.txt", m_Root))
        << "the run must not start when its list cannot be written";
    ReadWhole(WriteFile("Assets/a.png", "png"));
    EXPECT_TRUE(FileOpenRecorder::Stop().empty()) << "no record was started";
}

TEST_F(PlayerFileOpenListTest, PathsOutsideTheRootStayAbsoluteAndSpellingsOfOneFileMerge)
{
    const std::vector<RecordedFileOpen> files = {
        {"/game/Contents/Resources/Assets/./x.png", 1, 3},
        {"/game/Contents/Resources/Assets/x.png", 2, 6},
        {"/user/cache/shader.bin", 1, 9},
    };
    EXPECT_EQ(PlayerFileOpenList::Format(files, "/game/Contents/Resources/"),
              "# file-open list: 2 file(s) opened through the engine's shared file reader; a path under "
              "/game/Contents/Resources is relative to it, any other path is absolute\n# opens\tbytes\tpath\n"
              "1\t9\t/user/cache/shader.bin\n3\t9\tAssets/x.png\n");
}

TEST_F(PlayerFileOpenListTest, ATabANewlineOrABackslashInAPathIsEscapedSoOneFileIsOneLine)
{
    const std::string header = "# file-open list: 1 file(s) opened through the engine's shared file reader; a path "
                               "under /root is relative to it, any other path is absolute\n# opens\tbytes\tpath\n";
    EXPECT_EQ(PlayerFileOpenList::Format({{"/root/a\tb\nc\re.png", 1, 2}}, "/root"),
              header + "1\t2\ta\\tb\\nc\\re.png\n");
#ifndef _WIN32
    // On Windows a backslash is a folder separator, not a character of a name.
    EXPECT_EQ(PlayerFileOpenList::Format({{"/root/c\\d.png", 1, 2}}, "/root"), header + "1\t2\tc\\\\d.png\n");
#endif
}
