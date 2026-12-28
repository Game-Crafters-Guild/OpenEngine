// The seed project of the web editor is copied to the library when no project has its place. A copy that an earlier
// start did not finish is no project.

#include <gtest/gtest.h>

#include "FileSystem/MarkedCopy.h"
#include "Platform/UnfinishedCopyMarker.h"
#include "ScopedAccessDenied.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;
using GameEngine::FileSystem::CopyMarker;
using GameEngine::FileSystem::CopySeedProject;
using GameEngine::FileSystem::ReadCopyMarker;
using GameEngine::FileSystem::SeedProjectCopy;
namespace TestUtils = GameEngine::TestUtils;

namespace
{

void WriteText(const fs::path& file, const std::string& text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::string ReadText(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

class SeedProjectTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        WriteText(m_Seed / "Assets" / "Main.scene", "seed scene");
        WriteText(m_Seed / "AssetDatabase.assetdb", "seed table");
    }

    void ExpectWholeCopy() const
    {
        EXPECT_EQ(ReadText(m_Project / "Assets" / "Main.scene"), "seed scene");
        EXPECT_EQ(ReadText(m_Project / "AssetDatabase.assetdb"), "seed table");
        EXPECT_EQ(ReadCopyMarker(m_Project), CopyMarker::None);
    }

    const TestUtils::ScopedTempDir m_Dir{TestUtils::MakeUniqueTempDirectory("ge_seed_project")};
    const fs::path m_Seed = m_Dir.Path() / "SeedProject";
    const fs::path m_Project = m_Dir.Path() / "Library" / "Sample";
};

} // namespace

TEST_F(SeedProjectTests, ACopyKeepsTheProjectOfTheUserUntilAReplaceIsAskedFor)
{
    ASSERT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ false), SeedProjectCopy::Copied);
    ExpectWholeCopy();
    WriteText(m_Project / "Assets" / "Main.scene", "edited scene");
    WriteText(m_Project / "Assets" / "Mine.scene", "scene of the user");

    EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ false), SeedProjectCopy::Kept);
    EXPECT_EQ(ReadText(m_Project / "Assets" / "Main.scene"), "edited scene");

    EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ true), SeedProjectCopy::Copied);
    ExpectWholeCopy();
    EXPECT_FALSE(fs::exists(m_Project / "Assets" / "Mine.scene"));
}

// A page that closed in the middle of the first copy leaves a part of the project and the marker. When it closed before
// the marker was whole, it leaves a folder with no file of a project.
TEST_F(SeedProjectTests, ACopyThatAnEarlierStartDidNotFinishIsMadeAgain)
{
    WriteText(m_Project / GameEngine::Platform::kUnfinishedCopyMarker, GameEngine::Platform::kUnfinishedCopyText);
    WriteText(m_Project / "Assets" / "Main.scene", "seed");
    WriteText(m_Project / "Assets" / "Left.over", "part");
    EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ false), SeedProjectCopy::Copied);
    ExpectWholeCopy();
    EXPECT_FALSE(fs::exists(m_Project / "Assets" / "Left.over"));

    fs::remove_all(m_Project);
    fs::create_directories(m_Project);
    EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ false), SeedProjectCopy::Copied);
    ExpectWholeCopy();

    fs::remove_all(m_Project);
    WriteText(m_Project / GameEngine::Platform::kUnfinishedCopyMarker, "");
    EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ false), SeedProjectCopy::Copied);
    ExpectWholeCopy();
}

// The storage did not take the marker of a replacement whole, so nothing of the project was deleted. A marker that is
// empty or cut must not give the project to the next start.
TEST_F(SeedProjectTests, AMarkerThatIsNotWholeKeepsTheProjectOfTheUser)
{
    const std::string whole = GameEngine::Platform::kUnfinishedCopyText;
    WriteText(m_Project / "Assets" / "Main.scene", "edited scene");
    for (const std::string& text : {std::string(), whole.substr(0, whole.size() - 1)})
    {
        SCOPED_TRACE(text);
        WriteText(m_Project / GameEngine::Platform::kUnfinishedCopyMarker, text);
        EXPECT_EQ(ReadCopyMarker(m_Project), CopyMarker::None);
        EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ false), SeedProjectCopy::Kept);
        EXPECT_EQ(ReadText(m_Project / "Assets" / "Main.scene"), "edited scene");
    }
}

// The system does not give the text of the marker, so the folder can be an unfinished copy or a project of the user.
// Nothing in it changes, also when a replacement is asked for.
TEST_F(SeedProjectTests, AMarkerThatCannotBeReadKeepsTheFolderAsItIs)
{
    const fs::path marker = m_Project / GameEngine::Platform::kUnfinishedCopyMarker;
    WriteText(marker, GameEngine::Platform::kUnfinishedCopyText);
    WriteText(m_Project / "Assets" / "Main.scene", "scene");
    {
        const ScopedAccessDenied unread(marker, kReadOfFile);
        ASSERT_TRUE(unread.IsDenied());
        EXPECT_EQ(ReadCopyMarker(m_Project), CopyMarker::Unreadable);
        for (const bool replace : {false, true})
            EXPECT_EQ(CopySeedProject(m_Seed, m_Project, replace), SeedProjectCopy::Failed);
        EXPECT_EQ(ReadText(m_Project / "Assets" / "Main.scene"), "scene");
    }
    EXPECT_EQ(ReadCopyMarker(m_Project), CopyMarker::Whole);
}

// The marker is there before the first file goes, and it stays while the system holds a file: the next start knows the
// rest as unfinished. On Windows an open file is not deleted; elsewhere its folder refuses the change.
TEST_F(SeedProjectTests, ACopyThatStopsWhileItDeletesTheOldProjectStaysMarked)
{
    const fs::path held = m_Project / "Assets" / "Held.bin";
    WriteText(held, "old");
    {
#if defined(_WIN32)
        const std::ifstream holder(held, std::ios::binary);
        ASSERT_TRUE(holder.is_open());
#else
        const ScopedAccessDenied holder(held.parent_path(), fs::perms::owner_write);
        ASSERT_TRUE(holder.IsDenied());
#endif
        EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ true), SeedProjectCopy::Failed);
        EXPECT_TRUE(fs::exists(held));
        EXPECT_EQ(ReadCopyMarker(m_Project), CopyMarker::Whole);
    }
    EXPECT_EQ(CopySeedProject(m_Seed, m_Project, /*replace*/ false), SeedProjectCopy::Copied);
    ExpectWholeCopy();
    EXPECT_FALSE(fs::exists(held));
}

// The next start then has a free place, not half a project.
TEST_F(SeedProjectTests, ACopyThatFailsLeavesNoFolder)
{
    EXPECT_EQ(CopySeedProject(m_Dir.Path() / "Absent", m_Project, /*replace*/ false), SeedProjectCopy::Failed);
    EXPECT_FALSE(fs::exists(m_Project));
}
