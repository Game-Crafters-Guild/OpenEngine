#include "GitCommandExecutor.h"

#include "Platform/Process.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine
{

GitCommandExecutor::Result GitCommandExecutor::Execute(
    const std::filesystem::path& gitExecutable,
    const std::filesystem::path& workingDir,
    const std::vector<std::string>& args,
    bool captureOutput,
    std::optional<std::chrono::milliseconds> timeout,
    const std::atomic<bool>* cancelFlag)
{
    if (gitExecutable.empty() || !std::filesystem::exists(gitExecutable))
    {
        Result result;
        result.success = false;
        result.error = "Git was not found in a PATH folder or in its install folder. Install Git, put the folder of "
                       "git.exe on PATH, or set the full path of git.exe in the version control settings.";
        return result;
    }

    // Disable interactive credential prompts so git never blocks on a null stdin.
    const VCSCommandExecutor::Environment environment = {
        {"GIT_TERMINAL_PROMPT", "0"},
        {"GCM_INTERACTIVE", "never"},
    };
    return VCSCommandExecutor::Execute(gitExecutable, workingDir, args, captureOutput, environment, timeout, cancelFlag);
}

std::filesystem::path GitCommandExecutor::FindGitExecutable()
{
#ifdef _WIN32
    // A PATH folder first, never the current folder (the project root); then the install folders.
    if (std::filesystem::path found = Platform::FindNativeProgramOnPath("git"); !found.empty())
        return found;

    std::vector<std::filesystem::path> paths = {
        "C:\\Program Files\\Git\\cmd\\git.exe",
        "C:\\Program Files (x86)\\Git\\cmd\\git.exe",
    };

    for (const auto& path : paths)
    {
        if (std::filesystem::exists(path))
        {
            return path;
        }
    }
#else
    // Check common locations
    std::vector<std::filesystem::path> paths = {
        "/usr/bin/git",
        "/usr/local/bin/git",
        "/opt/homebrew/bin/git", // macOS Homebrew on Apple Silicon
    };

    for (const auto& path : paths)
    {
        if (std::filesystem::exists(path))
        {
            return path;
        }
    }

    // Check PATH using which
    FILE* pipe = popen("which git", "r");
    if (pipe)
    {
        char buffer[256];
        if (fgets(buffer, sizeof(buffer), pipe) != nullptr)
        {
            std::string path(buffer);
            // Remove trailing newline
            if (!path.empty() && path.back() == '\n')
            {
                path.pop_back();
            }
            if (!path.empty() && std::filesystem::exists(path))
            {
                pclose(pipe);
                return std::filesystem::path(path);
            }
        }
        pclose(pipe);
    }
#endif

    return std::filesystem::path();
}

} // namespace GameEngine
