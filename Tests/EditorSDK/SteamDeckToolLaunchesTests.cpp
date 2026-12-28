#include "Editor/BuildExporters/SteamDeck/SteamDeckToolLaunches.h"

#include "Engine/Build/BuildPipeline.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"

#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Editor;

namespace
{

// Each word holds what a shell or cmd would read: quotes, $( ), a backtick, &, %OS% and a backslash.
const std::string kHostileName = "Tower $5 'a$(touch x)b' & x & %OS% \"q\" `touch x` \\";
const std::filesystem::path kHostileFolder = "/Out 'q' $(x) & y & %OS%";

std::vector<std::pair<std::string, std::string>> EnvironmentOf(const ProcessLaunch& launch)
{
    std::vector<std::pair<std::string, std::string>> pairs;
    for (const Platform::EnvironmentEdit& edit : launch.Environment)
        pairs.emplace_back(edit.Name, edit.Value.value_or("<removed>"));
    return pairs;
}

SteamDeckInstallSettings HostileInstall()
{
    SteamDeckInstallSettings install;
    install.SshHost = "[fe80::1%en0]";
    install.SshUser = "deck";
    install.SshKeyPath = kHostileFolder / "key";
    install.RemoteDirectory = "~/Games/" + kHostileName;
    install.SteamShortcut = false;
    return install;
}

std::vector<std::string> SortedFileNames(const std::filesystem::path& folder)
{
    std::vector<std::string> names;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
        names.push_back(PathToUtf8(entry.path().filename()));
    std::ranges::sort(names);
    return names;
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

} // namespace

TEST(SteamDeckToolLaunches, EachPathAndNameIsOneArgumentAsWritten)
{
    const std::filesystem::path tools = kHostileFolder / "tools";
    const std::filesystem::path staging = kHostileFolder / ".steamdeck-export-staging";

    const ProcessLaunch verify = SteamDeckTemplateVerifyLaunch("/usr/bin/python3", tools, kHostileName, kHostileFolder);
    EXPECT_EQ(verify.Executable, "/usr/bin/python3");
    EXPECT_EQ(verify.Arguments, (std::vector<std::string>{PathToUtf8(tools / "deck_template.py"), "verify",
                                                          "--identity", kHostileName, "--package",
                                                          PathToUtf8(kHostileFolder)}));

    const ProcessLaunch archive = SteamDeckArchiveLaunch(staging);
    EXPECT_EQ(archive.Executable, "tar");
    EXPECT_EQ(archive.Arguments,
              (std::vector<std::string>{"-czf", PathToUtf8(staging / "steamdeck-player.tar.gz"), "-C",
                                        PathToUtf8(staging), "steamdeck-player"}));

    const ProcessLaunch promote = SteamDeckPromoteLaunch("/usr/bin/python3", tools, staging, kHostileFolder);
    EXPECT_EQ(promote.Arguments, (std::vector<std::string>{PathToUtf8(tools / "build_deck.py"), "--promote",
                                                           PathToUtf8(staging), "--output",
                                                           PathToUtf8(kHostileFolder)}));

    const SteamDeckInstallSettings install = HostileInstall();
    const ProcessLaunch deploy = SteamDeckInstallLaunch(tools / "deploy-steamdeck.sh", kHostileFolder / "steamdeck-player",
                                                        install, kHostileName, "/opt/homebrew/bin:/usr/bin");
    EXPECT_EQ(deploy.Executable, PathToUtf8(tools / "deploy-steamdeck.sh"));
    EXPECT_EQ(deploy.Arguments,
              (std::vector<std::string>{"--source", PathToUtf8(kHostileFolder / "steamdeck-player"), "--host",
                                        "[fe80::1%en0]", "--user", "deck", "--ssh-key",
                                        PathToUtf8(install.SshKeyPath), "--remote-dir",
                                        PathToUtf8(install.RemoteDirectory), "--app-name", kHostileName,
                                        "--no-shortcut"}));
    EXPECT_EQ(EnvironmentOf(deploy),
              (std::vector<std::pair<std::string, std::string>>{{"PATH", "/opt/homebrew/bin:/usr/bin"}}));

    SteamDeckDockerBuildInputs inputs;
    inputs.ProjectRoot = kHostileFolder;
    inputs.HostDistDirectory = kHostileFolder / "dist";
    inputs.ContainerDistDirectory = "/dist";
    inputs.StartupScene = "Scenes/" + kHostileName + ".scene";
    inputs.RenderPipeline = "Forward";
    inputs.GameName = kHostileName;
    const ProcessLaunch docker = SteamDeckDockerBuildLaunch(tools / "build-steamdeck-docker.sh", kHostileFolder,
                                                            inputs, "/usr/bin");
    EXPECT_EQ(docker.Executable, PathToUtf8(tools / "build-steamdeck-docker.sh"));
    EXPECT_TRUE(docker.Arguments.empty());
    EXPECT_EQ(docker.WorkingDirectory, kHostileFolder);
    EXPECT_EQ(EnvironmentOf(docker), (std::vector<std::pair<std::string, std::string>>{
                                         {"PATH", "/usr/bin"},
                                         {"GE_STEAMDECK_PROJECT_ROOT", PathToUtf8(kHostileFolder)},
                                         {"GE_STEAMDECK_HOST_DIST_DIR", PathToUtf8(kHostileFolder / "dist")},
                                         {"GE_STEAMDECK_CONTAINER_DIST_DIR", "/dist"},
                                         {"GE_STEAMDECK_ASSET_ROOT", ""},
                                         {"GE_STEAMDECK_STARTUP_SCENE", inputs.StartupScene},
                                         {"GE_STEAMDECK_RENDER_PIPELINE", "Forward"},
                                         {"GE_STEAMDECK_GAME_NAME", kHostileName}}));

    // The install script fills the name on the Deck by the Desktop Entry rules: the package's entry holds no name. The
    // Exec= line names the package's launcher as its file is named.
    const std::string entry = SteamDeckDesktopEntry("Tower $5 & %OS%");
    EXPECT_NE(entry.find("\nName=__APP_NAME__\n"), std::string::npos);
    EXPECT_NE(entry.find("\nExec=\"__INSTALL_DIR__/Tower $5 & %OS%\"\n"), std::string::npos);
}

// The launcher takes the file-safe game name, apart from each file of the package also where only letter case differs.
TEST(SteamDeckToolLaunches, TheLauncherTakesAFileSafeNameThatNoFileOfThePackageHas)
{
    const std::vector<std::string> package = {"Player", "launch.sh", "game.config", "Assets", "icon.png",
                                              "gameengine-player.desktop"};
    EXPECT_EQ(SteamDeckLauncherFileName("Rogue's Tower", package), "Rogue's Tower");
    EXPECT_EQ(SteamDeckLauncherFileName("Player", package), "Player game");
    EXPECT_EQ(SteamDeckLauncherFileName("player", package), "player game");
    EXPECT_EQ(SteamDeckLauncherFileName("launch.sh", package), "launch.sh game");
    EXPECT_EQ(SteamDeckLauncherFileName("Game.Config", package), "Game.Config game");
    EXPECT_EQ(SteamDeckLauncherFileName("../x", package), "_x");
    EXPECT_EQ(SteamDeckLauncherFileName("a/b", package), "a_b");

    std::vector<std::string> withSuffixTaken = package;
    withSuffixTaken.push_back("PLAYER GAME");
    EXPECT_EQ(SteamDeckLauncherFileName("Player", withSuffixTaken), "Player game 2");
}

// A package made from an earlier package holds the earlier launcher: the new launcher replaces it under the wanted
// name. A file of the game that only has the wanted name stays as it is.
TEST(SteamDeckToolLaunches, ALauncherFromAnEarlierPackageIsReplacedNotKeptBesideTheNewOne)
{
    TestUtils::ScopedTempDir package(TestUtils::MakeUniqueTempDirectory("SteamDeckLauncher"));
    const std::filesystem::path& folder = package.Path();
    const std::vector<std::string> towerPackage = {"Tower", "gameengine-player.desktop"};
    ASSERT_EQ(WriteSteamDeckDesktopEntryAndLauncher(folder, "Tower"), "Tower");
    const std::string launcher = ReadText(folder / "Tower");
    EXPECT_EQ(WriteSteamDeckDesktopEntryAndLauncher(folder, "Tower"), "Tower");
    EXPECT_EQ(SortedFileNames(folder), towerPackage);
    EXPECT_EQ(ReadText(folder / "Tower"), launcher);

    const std::vector<std::string> castlePackage = {"Castle", "gameengine-player.desktop"};
    EXPECT_EQ(WriteSteamDeckDesktopEntryAndLauncher(folder, "Castle"), "Castle");
    EXPECT_EQ(SortedFileNames(folder), castlePackage);
    EXPECT_NE(ReadText(folder / "gameengine-player.desktop").find("\nExec=\"__INSTALL_DIR__/Castle\"\n"),
              std::string::npos);

    std::filesystem::remove(folder / "Castle");
    {
        std::ofstream gameFile(folder / "Castle", std::ios::binary);
        gameFile << "game data\n";
    }
    const std::vector<std::string> clashPackage = {"Castle", "Castle game", "gameengine-player.desktop"};
    EXPECT_EQ(WriteSteamDeckDesktopEntryAndLauncher(folder, "Castle"), "Castle game");
    EXPECT_EQ(WriteSteamDeckDesktopEntryAndLauncher(folder, "Castle"), "Castle game");
    EXPECT_EQ(SortedFileNames(folder), clashPackage);
    EXPECT_EQ(ReadText(folder / "Castle"), "game data\n");
    EXPECT_EQ(ReadText(folder / "Castle game"), launcher);
}

#if !defined(_WIN32)
// The install starts the script itself: each argument reaches it as written, and no shell runs a part of a name.
TEST(SteamDeckToolLaunches, TheInstallScriptGetsEachArgumentAsWritten)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SteamDeckInstallLaunch"));
    const std::filesystem::path script = root.Path() / "deploy-steamdeck.sh";
    const std::filesystem::path record = root.Path() / "arguments";
    {
        std::ofstream out(script, std::ios::binary);
        out << "#!/bin/sh\nprintf '%s\\n' \"$PATH\" \"$@\" > '" << PathToUtf8(record) << "'\n";
    }
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);

    ProcessLaunch launch = SteamDeckInstallLaunch(script, root.Path() / "steamdeck-player", HostileInstall(),
                                                  kHostileName, "/usr/bin:/bin");
    // A shell that ran the name's `touch x` would make x here.
    launch.WorkingDirectory = root.Path();
    BuildPipeline pipeline(nullptr);
    const ShellProcessResult result = pipeline.RunProcess(launch);
    ASSERT_EQ(result.exitCode, 0) << result.output;

    std::ifstream in(record, std::ios::binary);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);)
        lines.push_back(line);
    std::vector<std::string> expected{"/usr/bin:/bin"};
    expected.insert(expected.end(), launch.Arguments.begin(), launch.Arguments.end());
    EXPECT_EQ(lines, expected);
    EXPECT_FALSE(std::filesystem::exists(root.Path() / "x")) << "a shell ran a part of the name";
}
#endif
