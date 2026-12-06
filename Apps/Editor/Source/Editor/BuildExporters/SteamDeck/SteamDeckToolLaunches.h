#pragma once

#include "Engine/Build/CancellableShellProcess.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace GameEngine::Editor {

/// The "Steam Deck install" rows of the Steam Deck build settings page (build.platform.Steam.*), read when the build
/// starts so the values the page shows are the values the install uses.
struct SteamDeckInstallSettings
{
    bool AutoInstallAfterBuild = false;
    std::string SshHost;
    std::string SshUser = "deck";
    std::filesystem::path SshKeyPath;
    std::filesystem::path RemoteDirectory;
    bool SteamShortcut = true;
};

/// The values the Docker build script reads from its environment (Tools/Scripts/build-steamdeck-docker.sh).
struct SteamDeckDockerBuildInputs
{
    std::filesystem::path ProjectRoot;
    std::filesystem::path HostDistDirectory;
    std::string ContainerDistDirectory;
    std::string AssetRoot;
    std::string StartupScene;
    std::string RenderPipeline;
    std::string GameName;
};

/// The package's desktop entry. The install script (deploy-steamdeck.sh) replaces __APP_NAME__ and __INSTALL_DIR__ on
/// the Deck by the Desktop Entry rules, so the game name is escaped in one place. Version= is the version of the
/// Desktop Entry Specification, not of the game or the engine.
inline constexpr std::string_view kSteamDeckDesktopEntry = "[Desktop Entry]\n"
                                                           "Type=Application\n"
                                                           "Version=1.0\n"
                                                           "Name=__APP_NAME__\n"
                                                           "Comment=Open Engine Player\n"
                                                           "Exec=\"__INSTALL_DIR__/__APP_NAME__\"\n"
                                                           "Path=__INSTALL_DIR__\n"
                                                           "Icon=__INSTALL_DIR__/icon.png\n"
                                                           "Terminal=false\n"
                                                           "Categories=Game;\n"
                                                           "StartupWMClass=Player\n";

// The Steam Deck export's tool starts. Each word (a path, a game name, a host) is one argument, and no shell parses
// it. `childPath` is the PATH the tool gets (PathWithPackageManagerFolders).

/// deck_template.py verify: is `candidate` a runtime template built from the engine source `identity`?
ProcessLaunch SteamDeckTemplateVerifyLaunch(const std::filesystem::path& python,
                                            const std::filesystem::path& toolsDirectory, const std::string& identity,
                                            const std::filesystem::path& candidate);

/// tar: archives `stagingRoot`/steamdeck-player as `stagingRoot`/steamdeck-player.tar.gz.
ProcessLaunch SteamDeckArchiveLaunch(const std::filesystem::path& stagingRoot);

/// build_deck.py --promote: moves the staged package and its archive into `outputDirectory`.
ProcessLaunch SteamDeckPromoteLaunch(const std::filesystem::path& python, const std::filesystem::path& toolsDirectory,
                                     const std::filesystem::path& stagingRoot,
                                     const std::filesystem::path& outputDirectory);

/// deploy-steamdeck.sh: copies `packageDirectory` to the Deck that `install` names and installs it as `gameName`.
ProcessLaunch SteamDeckInstallLaunch(const std::filesystem::path& script, const std::filesystem::path& packageDirectory,
                                     const SteamDeckInstallSettings& install, const std::string& gameName,
                                     const std::string& childPath);

/// build-steamdeck-docker.sh, started in `repoRoot`: builds the Deck runtime in Docker.
ProcessLaunch SteamDeckDockerBuildLaunch(const std::filesystem::path& script, const std::filesystem::path& repoRoot,
                                         const SteamDeckDockerBuildInputs& inputs, const std::string& childPath);

} // namespace GameEngine::Editor
