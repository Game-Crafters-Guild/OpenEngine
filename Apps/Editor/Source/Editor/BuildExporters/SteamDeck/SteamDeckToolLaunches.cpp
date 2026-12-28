#include "Editor/BuildExporters/SteamDeck/SteamDeckToolLaunches.h"

#include "Engine/Build/BuildHost.h"
#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <fstream>

namespace GameEngine::Editor {

namespace {

constexpr std::string_view kDesktopEntryFileName = "gameengine-player.desktop";
constexpr std::string_view kLauncherScript = "#!/usr/bin/env bash\nexec \"$(dirname \"$0\")/launch.sh\" \"$@\"\n";

bool IsPackageEntry(const std::string& name, const std::vector<std::string>& packageEntries)
{
    const std::string lowerName = ToLowerAscii(name);
    return std::ranges::any_of(packageEntries,
                               [&lowerName](const std::string& entry) { return ToLowerAscii(entry) == lowerName; });
}

// True when `path` is a file whose whole content is the launcher's script. The file is closed on return.
bool IsSteamDeckLauncher(const std::filesystem::path& path)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || std::filesystem::file_size(path, ec) != kLauncherScript.size() ||
        ec)
        return false;
    std::string content(kLauncherScript.size(), '\0');
    std::ifstream file(path, std::ios::binary);
    file.read(content.data(), static_cast<std::streamsize>(content.size()));
    return file && content == kLauncherScript;
}

bool WriteSteamDeckPackageFile(const std::filesystem::path& path, std::string_view text)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    if (file)
        return true;
    Logger::Log::Error("Build: Steam Deck package file not written: {}", PathToUtf8(path));
    return false;
}

} // namespace

std::string SteamDeckDesktopEntry(std::string_view launcherFileName)
{
    std::string entry = "[Desktop Entry]\n"
                        "Type=Application\n"
                        "Version=1.0\n"
                        "Name=__APP_NAME__\n"
                        "Comment=Open Engine Player\n"
                        "Exec=\"__INSTALL_DIR__/";
    entry += launcherFileName;
    entry += "\"\n"
             "Path=__INSTALL_DIR__\n"
             "Icon=__INSTALL_DIR__/icon.png\n"
             "Terminal=false\n"
             "Categories=Game;\n"
             "StartupWMClass=Player\n";
    return entry;
}

std::string SteamDeckLauncherFileName(std::string_view gameName, const std::vector<std::string>& packageEntries)
{
    const std::string fileSafeName = FileSafeGameName(gameName);
    if (!IsPackageEntry(fileSafeName, packageEntries))
        return fileSafeName;
    std::string name = fileSafeName + " game";
    for (int number = 2; IsPackageEntry(name, packageEntries); ++number)
        name = fileSafeName + " game " + std::to_string(number);
    return name;
}

std::string WriteSteamDeckDesktopEntryAndLauncher(const std::filesystem::path& packageDirectory,
                                                  std::string_view gameName)
{
    std::vector<std::filesystem::path> earlierLaunchers;
    std::vector<std::string> packageEntries{"icon.png", std::string(kDesktopEntryFileName)};
    std::error_code ec;
    for (std::filesystem::directory_iterator it(packageDirectory, ec), end; !ec && it != end; it.increment(ec))
    {
        if (IsSteamDeckLauncher(it->path()))
            earlierLaunchers.push_back(it->path());
        else
            packageEntries.push_back(PathToUtf8(it->path().filename()));
    }
    if (ec)
    {
        Logger::Log::Error("Build: Steam Deck package folder not read: {}: {}", PathToUtf8(packageDirectory),
                           ec.message());
        return {};
    }
    for (const std::filesystem::path& launcher : earlierLaunchers)
    {
        if (!std::filesystem::remove(launcher, ec) && ec)
        {
            Logger::Log::Error("Build: Steam Deck package file not removed: {}: {}", PathToUtf8(launcher),
                               ec.message());
            return {};
        }
    }

    std::string launcherName = SteamDeckLauncherFileName(gameName, packageEntries);
    if (!WriteSteamDeckPackageFile(packageDirectory / PathFromUtf8(kDesktopEntryFileName),
                                   SteamDeckDesktopEntry(launcherName)) ||
        !WriteSteamDeckPackageFile(packageDirectory / PathFromUtf8(launcherName), kLauncherScript))
        return {};
    return launcherName;
}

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
