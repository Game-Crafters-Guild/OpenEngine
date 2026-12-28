// What the undo of a step gives back in an asset's file that the step changed beside its own work.

#include "Assets/SourceFileChange.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

using namespace GameEngine;

namespace
{

void WriteText(const std::filesystem::path& file, const std::string& text)
{
    std::ofstream(file, std::ios::binary) << text;
}

std::string ReadText(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

TEST(SourceFileChange, AnUndoWritesOnlyWhereTheFileHoldsWhatTheStepLeft)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_source_file_change")};
    const std::filesystem::path file = directory.Path() / "Rocks.material";
    const struct
    {
        const char* Name;
        std::string OnDisk;
        bool IsBack;
        std::string After;
    } cases[] = {
        {"the file as the step left it", "ed\nited", true, "before"},
        {"a checkout wrote other line ends", "ed\r\nited", true, "before"},
        {"the file is back at the content of before", "before", true, "before"},
        {"another program wrote the file", "pulled", false, "pulled"},
    };
    for (const auto& step : cases)
    {
        SCOPED_TRACE(step.Name);
        WriteText(file, "before");
        Editor::SourceFileChange change;
        ASSERT_TRUE(change.Record(file, [&file] { return WriteText(file, "ed\nited"), true; }));
        WriteText(file, step.OnDisk);
        EXPECT_EQ(change.Undo(file), step.IsBack);
        EXPECT_EQ(ReadText(file), step.After);
    }
}

// A write that failed records nothing, so the undo leaves the file to the caller.
TEST(SourceFileChange, AWriteThatFailedIsNoChange)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_source_file_change")};
    const std::filesystem::path file = directory.Path() / "Rocks.material";
    WriteText(file, "before");
    Editor::SourceFileChange change;
    EXPECT_FALSE(change.Record(file, [] { return false; }));
    EXPECT_FALSE(change.Undo(file));
    EXPECT_EQ(change.MemoryBytes(), 0u);
}
