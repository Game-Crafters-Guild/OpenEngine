#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{

// Base class for executing VCS commands with common execution patterns
class VCSCommandExecutor
{
public:
    struct Result
    {
        bool success = false;
        std::string output;
        std::string error;
        int exitCode = -1;
    };

    // Variables set in the child's environment on top of the editor's own, as
    // (name, value) pairs.
    using Environment = std::vector<std::pair<std::string, std::string>>;

    /// Runs a VCS command with no shell in between: each entry of `args` reaches the child as exactly one argv entry,
    /// so spaces, quotes and shell metacharacters in paths or commit messages need no escaping.
    /// Safe to call from several threads at once: the status polls call it from their own threads.
    /// @param executable The VCS executable (git, svn, etc.). On Windows a name without a folder starts the first
    ///   native program in a PATH folder, a full path only the native program or the app execution alias that it
    ///   names; any other value starts nothing, Result::error states the cause and the fix, and the first refusal of a
    ///   value in this process logs one warning with the same text.
    /// @param workingDir The working directory of the command.
    /// @param args The command's arguments, without the executable name.
    /// @param captureOutput Whether to capture stdout and stderr.
    /// @param environment Variables added to or replaced in the inherited environment.
    static Result Execute(const std::filesystem::path& executable,
                         const std::filesystem::path& workingDir,
                         const std::vector<std::string>& args,
                         bool captureOutput = true,
                         const Environment& environment = {});
};

} // namespace GameEngine
