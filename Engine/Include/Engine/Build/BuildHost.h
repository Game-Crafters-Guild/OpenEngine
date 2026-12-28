#pragma once

#include <string>
#include <string_view>

namespace GameEngine {

/// The operating system the editor runs on. It decides which targets
/// BuildPipeline compiles itself.
enum class BuildHost
{
    Windows,
    Mac,
    Linux,
};

/// The host this binary was compiled for.
BuildHost CurrentBuildHost();

/// Whether `host` compiles and packages the target `platformName` itself.
/// A build from a Linux runtime template (BuildSettings::prebuiltPlayerDirectory)
/// is checked separately and does not go through this table.
bool BuildHostCompilesTarget(BuildHost host, std::string_view platformName);

/// The game name `gameName` as one file name that every host can have: leading dots and spaces removed,
/// "Game" when nothing is left, then ApplicationPaths::SanitizeForFolderName (".con" gives "con_").
/// The display name (window title, Info.plist) keeps the name as typed.
std::string FileSafeGameName(std::string_view gameName);

/// The file names of an executable that is built for a target platform.
struct ExecutableFiles
{
    /// `<base name>.exe` on Windows; `<base name>` on Linux, Steam and Mac.
    std::string Executable;
    /// `<base name>.pdb` on Windows; empty where the executable holds its own symbols.
    std::string Symbols;
};

/// The file names of the executable `baseName` built for the target `platformName`. Both names start
/// with FileSafeGameName(baseName), so a game name as typed gives files that every host can have.
ExecutableFiles TargetExecutableFiles(std::string_view platformName, std::string_view baseName);

/// The error shown when `host` is asked for a target it cannot build: what the
/// editor on this host builds, and how to build the other targets.
std::string_view UnsupportedBuildTargetMessage(BuildHost host);

} // namespace GameEngine
