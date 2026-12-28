#include "Types/Utf8CommandLine.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#ifdef _WIN32

using namespace GameEngine;

namespace
{
std::vector<std::string> Entries(Utf8CommandLine& commandLine)
{
    return std::vector<std::string>(commandLine.Values(), commandLine.Values() + commandLine.Count());
}
} // namespace

// A narrow main gets the program name first, every argument as UTF-8, and a null entry at the end. Letters of two
// scripts (Greek and Hebrew) that no single code page holds keep their UTF-8 form.
TEST(Utf8CommandLineTests, TheProgramNameAndTheArgumentsBecomeUtf8WithANullEntryAtTheEnd)
{
    std::wstring program = L"C:\\\u03A9\u05D0\\Tool.exe";
    std::wstring flag = L"--project";
    std::wstring folder = L"C:\\\u03A9\u05D0\\Game";
    wchar_t* argv[] = {program.data(), flag.data(), folder.data()};

    Utf8CommandLine commandLine(3, argv);

    ASSERT_EQ(commandLine.Count(), 3);
    EXPECT_EQ(Entries(commandLine), (std::vector<std::string>{"C:\\\xCE\xA9\xD7\x90\\Tool.exe", "--project",
                                                             "C:\\\xCE\xA9\xD7\x90\\Game"}));
    EXPECT_EQ(commandLine.Values()[3], nullptr);
}

// With no program name the entry is empty, so a parser that skips entry 0 still reads no argument.
TEST(Utf8CommandLineTests, AnEmptyCommandLineGivesOneEmptyProgramName)
{
    Utf8CommandLine commandLine(0, nullptr);

    ASSERT_EQ(commandLine.Count(), 1);
    EXPECT_EQ(std::string(commandLine.Values()[0]), "");
    EXPECT_EQ(commandLine.Values()[1], nullptr);
}

#endif
