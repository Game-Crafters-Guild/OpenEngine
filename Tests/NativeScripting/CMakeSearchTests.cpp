// The engine's one cmake search (NativeScripting::ResolveCMakeExecutable). The files hold text, and the search
// starts nothing.

#include "NativeScripting/SdkManifest.h"

#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

using namespace GameEngine;

// The recorded path is UTF-8 text: a folder name with letters outside the code page names the same file.
TEST(CMakeSearch, ARecordedPathWithLettersOutsideTheCodePageComesBackAsGiven)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("CMakeSearchRecorded"));
    const std::filesystem::path folder = root.Path() / PathFromUtf8("\xE5\xB7\xA5\xE5\x85\xB7");
    std::filesystem::create_directories(folder);
    const std::filesystem::path recorded = folder / "ge-stand-in-4c7e.exe";
    std::ofstream(recorded) << "not a real program";

    EXPECT_EQ(PathToUtf8(NativeScripting::ResolveCMakeExecutable(PathToUtf8(recorded))), PathToUtf8(recorded));
}

// A recorded value that is not UTF-8 names no file, and the search goes on as with no recorded value. It makes no file.
TEST(CMakeSearch, ARecordedValueThatIsNotUtf8NamesNoFile)
{
    EXPECT_EQ(NativeScripting::ResolveCMakeExecutable("\xFF\xFEge-stand-in-4c7e"),
              NativeScripting::ResolveCMakeExecutable({}));
}
