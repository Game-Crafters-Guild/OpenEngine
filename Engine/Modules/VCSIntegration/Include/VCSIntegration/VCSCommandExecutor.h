#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{

// Base class for executing VCS commands with common execution patterns
class VCSCommandExecutor
{
public:
    enum class StopReason : std::uint8_t
    {
        None,
        Cancelled,
        TimedOut,
    };

    struct Result
    {
        bool success = false;
        std::string output;
        std::string error;
        int exitCode = -1;
        StopReason stopReason = StopReason::None;
    };

    // Variables set in the child's environment on top of the editor's own, as
    // (name, value) pairs.
    using Environment = std::vector<std::pair<std::string, std::string>>;

    /// Time limit for short read-only VCS queries (status polls, branch, ignore and lock reads); a caller passes it explicitly.
    static constexpr std::chrono::milliseconds kDefaultStatusTimeout{30000};

    /// Time limit for background remote VCS commands (such as periodic fetch); user-started remote operations pass no total deadline.
    static constexpr std::chrono::milliseconds kDefaultRemoteOperationTimeout{120000};

    /// Runs a VCS command with no shell in between: each entry of `args` reaches the child as exactly one argv entry,
    /// so spaces, quotes and shell metacharacters in paths or commit messages need no escaping. An entry that holds a
    /// NUL byte cannot reach the child whole, so such a command starts nothing and Result::error names the entry.
    /// Safe to call from several threads at once: the status polls call it from their own threads.
    /// Descendants are terminated on timeout or cancellation only, and survive a normal exit on both Windows and POSIX.
    /// @param executable The VCS executable (git, svn, etc.). On Windows a name without a folder starts the first
    ///   native program in a PATH folder, a full path only the native program or the app execution alias that it
    ///   names; any other value starts nothing, Result::error states the cause and the fix, and the first refusal of a
    ///   value in this process logs one warning with the same text.
    /// @param workingDir The working directory of the command.
    /// @param args The command's arguments in UTF-8, without the executable name.
    /// @param captureOutput Whether to capture stdout and stderr.
    /// @param environment Variables added to or replaced in the inherited environment.
    /// @param timeout Optional maximum run time before the child and its descendants are terminated
    ///   (Result::stopReason = StopReason::TimedOut). std::nullopt or a non-positive value sets no deadline so the
    ///   command runs until it exits or is cancelled.
    /// @param cancelFlag Optional external stop flag; when true, or when the current thread's VCSStatusPoller is
    ///   stopping, the child and its descendants are terminated at once (Result::stopReason = StopReason::Cancelled).
    static Result Execute(const std::filesystem::path& executable,
                         const std::filesystem::path& workingDir,
                         const std::vector<std::string>& args,
                         bool captureOutput = true,
                         const Environment& environment = {},
                         std::optional<std::chrono::milliseconds> timeout = std::nullopt,
                         const std::atomic<bool>* cancelFlag = nullptr);
};

namespace VCS
{

/// Writes `originalContent` to a new private scratch file and starts `externalDiffTool` with
/// (scratch file, workingFile). Returns false and removes the file when the write or the start fails.
bool OpenExternalDiff(const std::filesystem::path& externalDiffTool,
                      const std::filesystem::path& workingFile,
                      std::string_view originalContent);

} // namespace VCS

} // namespace GameEngine
