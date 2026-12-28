// BuildHost: which targets each editor host compiles itself, and the refusal
// that tells the user how to build the others from that host.

#include "Engine/Build/BuildHost.h"

#include <gtest/gtest.h>

#include <string_view>

using GameEngine::BuildHost;
using GameEngine::BuildHostCompilesTarget;
using GameEngine::FileSafeGameName;
using GameEngine::TargetExecutableFiles;
using GameEngine::UnsupportedBuildTargetMessage;

namespace
{

bool Mentions(std::string_view message, std::string_view text)
{
    return message.find(text) != std::string_view::npos;
}

} // namespace

TEST(BuildHostTests, EachHostCompilesOnlyItsNativeTargets)
{
    EXPECT_TRUE(BuildHostCompilesTarget(BuildHost::Windows, "Windows"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Windows, "Linux"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Windows, "Steam"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Windows, "Mac"));

    EXPECT_TRUE(BuildHostCompilesTarget(BuildHost::Mac, "Mac"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Mac, "Windows"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Mac, "Linux"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Mac, "Steam"));

    EXPECT_TRUE(BuildHostCompilesTarget(BuildHost::Linux, "Linux"));
    EXPECT_TRUE(BuildHostCompilesTarget(BuildHost::Linux, "Steam"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Linux, "Windows"));
    EXPECT_FALSE(BuildHostCompilesTarget(BuildHost::Linux, "Mac"));
}

// The target decides the file names of the compiled Player and of the packaged game:
// Windows adds .exe and a .pdb; Linux and Steam Deck keep the base name and their symbols inside.
TEST(BuildHostTests, ExecutablesTakeTheTargetPlatformsFileNames)
{
    EXPECT_EQ(TargetExecutableFiles("Windows", "Player").Executable, "Player.exe");
    EXPECT_EQ(TargetExecutableFiles("Windows", "Player").Symbols, "Player.pdb");
    EXPECT_EQ(TargetExecutableFiles("Linux", "Player").Executable, "Player");
    EXPECT_EQ(TargetExecutableFiles("Linux", "Player").Symbols, "");
    EXPECT_EQ(TargetExecutableFiles("Steam", "My Game").Executable, "My Game");
    EXPECT_EQ(TargetExecutableFiles("Steam", "My Game").Symbols, "");
}

// The export copies the Player to these names in its staging folder: a game name as typed must not
// name a device or a path out of that folder, and the symbols file keeps the executable's name.
TEST(BuildHostTests, ThePackagedGameFilesTakeTheFileSafeGameName)
{
    EXPECT_EQ(TargetExecutableFiles("Windows", "con").Executable, "con_.exe");
    EXPECT_EQ(TargetExecutableFiles("Windows", "con").Symbols, "con_.pdb");
    EXPECT_EQ(TargetExecutableFiles("Windows", "../x").Executable, "_x.exe");
    EXPECT_EQ(TargetExecutableFiles("Windows", "Dark: Rise?").Symbols, "Dark_ Rise_.pdb");
    EXPECT_EQ(TargetExecutableFiles("Linux", "../x").Executable, "_x");
    EXPECT_EQ(TargetExecutableFiles("Linux", "").Executable, "Game");
}

// The packaged game's files take a name that no host opens as a device or reads as a path out of the
// output folder. Leading dots and spaces go before the device check.
TEST(BuildHostTests, AGameNameBecomesAFileNameEveryHostCanHave)
{
    EXPECT_EQ(FileSafeGameName("My Game"), "My Game");
    EXPECT_EQ(FileSafeGameName(".con"), "con_");
    EXPECT_EQ(FileSafeGameName(" .con"), "con_");
    EXPECT_EQ(FileSafeGameName(". con"), "con_");
    EXPECT_EQ(FileSafeGameName(".Hidden Game"), "Hidden Game");
    EXPECT_EQ(FileSafeGameName("../x"), "_x");
    EXPECT_EQ(FileSafeGameName("a/b"), "a_b");
    EXPECT_EQ(FileSafeGameName("con"), "con_");
    EXPECT_EQ(FileSafeGameName("..."), "Game");
    EXPECT_EQ(FileSafeGameName(""), "Game");
}

// Windows has no runtime-template path, so its message must not send the user
// looking for one; it names the Linux editor and the WSL2 Deck build instead.
TEST(BuildHostTests, WindowsRefusalNamesFixesAvailableOnWindows)
{
    const std::string_view message = UnsupportedBuildTargetMessage(BuildHost::Windows);
    EXPECT_TRUE(Mentions(message, "Linux x64 editor"));
    EXPECT_TRUE(Mentions(message, "build_deck.py"));
    // The editor may run without an engine checkout; no repository path.
    EXPECT_FALSE(Mentions(message, "Tools/Scripts"));
    EXPECT_TRUE(Mentions(message, "WSL2"));
    EXPECT_TRUE(Mentions(message, "macOS editor"));
    EXPECT_FALSE(Mentions(message, "template"));
}

TEST(BuildHostTests, MacRefusalNamesTheOtherEditors)
{
    const std::string_view message = UnsupportedBuildTargetMessage(BuildHost::Mac);
    EXPECT_TRUE(Mentions(message, "runtime template"));
    EXPECT_TRUE(Mentions(message, "Windows editor"));
    EXPECT_TRUE(Mentions(message, "Linux x64 editor"));
}

TEST(BuildHostTests, LinuxRefusalNamesTheOtherEditors)
{
    const std::string_view message = UnsupportedBuildTargetMessage(BuildHost::Linux);
    EXPECT_TRUE(Mentions(message, "Windows editor"));
    EXPECT_TRUE(Mentions(message, "macOS editor"));
    EXPECT_FALSE(Mentions(message, "template"));
}
