// The record beside a scripts assembly: which change of the script files makes it differ, and which does not.

#include "../../Engine/Source/Scripting/ScriptBuildInputs.h"
#include "TestTempDir.h" // Tests/
#include "UnreadableFolder.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{
class ScriptBuildInputsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Project = TestUtils::MakeUniqueTempDirectory("GE_ScriptBuildInputs");
        m_Scripts = m_Project / "Assets";
        m_Assembly = m_Project / "ScriptAssemblies" / "GameEngine.Scripts.dll";
        fs::create_directories(m_Assembly.parent_path());
        m_Api = m_Project / "GameEngine.Scripting.ABI.dll";
        Write(m_Api, "api");
        Write(m_Scripts / "Ball.cs", "class Ball {}");
        Write(m_Scripts / "Enemies" / "Orc.cs", "class Orc {}");
        RecordBuildInputs(m_Assembly, Read());
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_Project, ec);
    }

    // Each file gets the same write time, older than the assembly, as a copy or an unpacked archive can leave it.
    void Write(const fs::path& file, const std::string& text)
    {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
        fs::last_write_time(file, m_Written);
    }

    ScriptBuildInputs Read(const std::vector<std::string>& defines = {}) const
    {
        return ReadScriptBuildInputs(m_Scripts, std::array{m_Api}, defines);
    }
    bool IsCurrent() const { return IsBuiltFrom(m_Assembly, Read()); }

    const fs::file_time_type m_Written = fs::file_time_type::clock::now() - std::chrono::hours(48);
    fs::path m_Project;
    fs::path m_Scripts;
    fs::path m_Assembly;
    fs::path m_Api;
};

TEST_F(ScriptBuildInputsTest, TheFilesOfTheLastBuildAreCurrent)
{
    EXPECT_TRUE(IsCurrent());
    EXPECT_EQ(Read().SourceCount, 2u);
}

TEST_F(ScriptBuildInputsTest, AnAssemblyWithoutARecordIsNotCurrent)
{
    EXPECT_FALSE(IsBuiltFrom(m_Project / "Other.dll", Read()));
}

TEST_F(ScriptBuildInputsTest, AScriptWithAnOldWriteTimeIsSeen)
{
    Write(m_Scripts / "Ball.cs", "class Ball { int Size; }");
    EXPECT_FALSE(IsCurrent());
}

TEST_F(ScriptBuildInputsTest, AChangeOfTheSameSizeIsSeenByItsTime)
{
    Write(m_Scripts / "Ball.cs", "class Bowl {}");
    ASSERT_TRUE(IsCurrent()) << "The content is not read: size and time are the same";
    fs::last_write_time(m_Scripts / "Ball.cs", m_Written - std::chrono::hours(1));
    EXPECT_FALSE(IsCurrent());
}

TEST_F(ScriptBuildInputsTest, AFileThatIsNewGoneOrMovedIsSeen)
{
    Write(m_Scripts / "Elf.cs", "class Elf {}");
    EXPECT_FALSE(IsCurrent()) << "new";
    fs::remove(m_Scripts / "Elf.cs");
    ASSERT_TRUE(IsCurrent());

    fs::rename(m_Scripts / "Ball.cs", m_Scripts / "Enemies" / "Ball.cs");
    EXPECT_FALSE(IsCurrent()) << "moved";
    fs::remove(m_Scripts / "Enemies" / "Ball.cs");
    EXPECT_FALSE(IsCurrent()) << "gone";
}

TEST_F(ScriptBuildInputsTest, AScriptsProjectAndTheScriptApiAreInputs)
{
    Write(m_Scripts / "Game.csproj", "<Project/>");
    EXPECT_FALSE(IsCurrent()) << "a scripts project";
    EXPECT_EQ(Read().SourceCount, 2u) << "a scripts project is no source";
    fs::remove(m_Scripts / "Game.csproj");
    ASSERT_TRUE(IsCurrent());

    Write(m_Api, "a newer api");
    EXPECT_FALSE(IsCurrent()) << "the script API";
}

TEST_F(ScriptBuildInputsTest, ADefineIsAnInput)
{
    EXPECT_FALSE(IsBuiltFrom(m_Assembly, Read({"GE_PACKAGE_OCEAN_PACK"})));
}

// The walk runs at each open, so an exception here would refuse Play in a project whose scripts are fine.
TEST_F(ScriptBuildInputsTest, AFolderThatCannotBeReadIsLeftOut)
{
    fs::create_directories(m_Scripts / "Locked");
    const TestUtils::UnreadableFolder locked(m_Scripts / "Locked");
    if (!locked.IsUnreadable())
        GTEST_SKIP() << "this user can read each folder";
    EXPECT_NO_THROW(EXPECT_TRUE(IsCurrent()));
}

TEST_F(ScriptBuildInputsTest, AFileThatNoCompileReadsIsNoInput)
{
    for (const char* file : {"obj/Debug/Ball.cs", "bin/Ball.cs", "ScriptAssemblies/Ball.cs", "Ball.g.cs",
                             "AssemblyInfo.cs", "Ball.txt", "Level.scene"})
        Write(m_Scripts / file, "class Generated {}");
    EXPECT_TRUE(IsCurrent());
}
} // namespace
