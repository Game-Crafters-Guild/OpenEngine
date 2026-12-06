#include "Editor/BuildExporters/SteamDeck/SteamDeckToolLaunches.h"

#include "Platform/Process.h"
#include "Types/PathUtils.h"

namespace GameEngine::Editor {

ProcessLaunch SteamDeckTemplateVerifyLaunch(const std::filesystem::path& python,
                                            const std::filesystem::path& toolsDirectory, const std::string& identity,
                                            const std::filesystem::path& candidate)
{
    ProcessLaunch launch;
    launch.Executable = PathToUtf8(python);
    launch.Arguments = {PathToUtf8(toolsDirectory / "deck_template.py"), "verify", "--identity", identity, "--package",
                        PathToUtf8(candidate)};
    return launch;
}

ProcessLaunch SteamDeckArchiveLaunch(const std::filesystem::path& stagingRoot)
{
    ProcessLaunch launch;
    launch.Executable = "tar";
    launch.Arguments = {"-czf", PathToUtf8(stagingRoot / "steamdeck-player.tar.gz"), "-C", PathToUtf8(stagingRoot),
                        "steamdeck-player"};
    return launch;
}

ProcessLaunch SteamDeckPromoteLaunch(const std::filesystem::path& python, const std::filesystem::path& toolsDirectory,
                                     const std::filesystem::path& stagingRoot,
                                     const std::filesystem::path& outputDirectory)
{
    ProcessLaunch launch;
    launch.Executable = PathToUtf8(python);
    launch.Arguments = {PathToUtf8(toolsDirectory / "build_deck.py"), "--promote", PathToUtf8(stagingRoot), "--output",
                        PathToUtf8(outputDirectory)};
    return launch;
}

ProcessLaunch SteamDeckInstallLaunch(const std::filesystem::path& script, const std::filesystem::path& packageDirectory,
                                     const SteamDeckInstallSettings& install, const std::string& gameName,
                                     const std::string& childPath)
{
    ProcessLaunch launch;
    launch.Executable = PathToUtf8(script);
    launch.Arguments = {"--source", PathToUtf8(packageDirectory), "--host", install.SshHost};
    if (!install.SshUser.empty())
        launch.Arguments.insert(launch.Arguments.end(), {"--user", install.SshUser});
    if (!install.SshKeyPath.empty())
        launch.Arguments.insert(launch.Arguments.end(), {"--ssh-key", PathToUtf8(install.SshKeyPath)});
    if (!install.RemoteDirectory.empty())
        launch.Arguments.insert(launch.Arguments.end(), {"--remote-dir", PathToUtf8(install.RemoteDirectory)});
    if (!gameName.empty())
        launch.Arguments.insert(launch.Arguments.end(), {"--app-name", gameName});
    if (!install.SteamShortcut)
        launch.Arguments.push_back("--no-shortcut");
    launch.Environment.push_back({"PATH", childPath});
    return launch;
}

ProcessLaunch SteamDeckDockerBuildLaunch(const std::filesystem::path& script, const std::filesystem::path& repoRoot,
                                         const SteamDeckDockerBuildInputs& inputs, const std::string& childPath)
{
    ProcessLaunch launch;
    launch.Executable = PathToUtf8(script);
    launch.WorkingDirectory = repoRoot;
    // An empty value sets an empty variable; the script reads each one as a variable and never parses it.
    launch.Environment = {{"PATH", childPath},
                          {"GE_STEAMDECK_PROJECT_ROOT", PathToUtf8(inputs.ProjectRoot)},
                          {"GE_STEAMDECK_HOST_DIST_DIR", PathToUtf8(inputs.HostDistDirectory)},
                          {"GE_STEAMDECK_CONTAINER_DIST_DIR", inputs.ContainerDistDirectory},
                          {"GE_STEAMDECK_ASSET_ROOT", inputs.AssetRoot},
                          {"GE_STEAMDECK_STARTUP_SCENE", inputs.StartupScene},
                          {"GE_STEAMDECK_RENDER_PIPELINE", inputs.RenderPipeline},
                          {"GE_STEAMDECK_GAME_NAME", inputs.GameName}};
    return launch;
}

} // namespace GameEngine::Editor
