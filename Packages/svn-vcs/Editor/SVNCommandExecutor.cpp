#include "SVNCommandExecutor.h"
#include "VCSIntegration/VCSCommandExecutor.h"
#include "Platform/Process.h"

#include <cstdio>
#include <filesystem>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace GameEngine
{
SVNCommandExecutor::Result SVNCommandExecutor::Execute(
    const std::filesystem::path& svnExecutable,
    const std::filesystem::path& workingDir,
    const std::vector<std::string>& args,
    bool captureOutput,
    std::optional<std::chrono::milliseconds> timeout)
{
    if (svnExecutable.empty() || !std::filesystem::exists(svnExecutable))
    {
        Result result;
        result.success = false;
        result.error = "SVN was not found in a PATH folder or in its install folder. Install SVN, put the folder of "
                       "svn.exe on PATH, or set the full path of svn.exe in the version control settings.";
        return result;
    }

    return VCSCommandExecutor::Execute(svnExecutable, workingDir, args, captureOutput, {}, timeout);
}

std::filesystem::path SVNCommandExecutor::FindSVNExecutable()
{
#ifdef _WIN32
    // A PATH folder first, never the current folder (the project root); then the install folders.
    if (std::filesystem::path found = Platform::FindNativeProgramOnPath("svn"); !found.empty())
        return found;

    std::vector<std::filesystem::path> paths = {
        "C:\\Program Files\\TortoiseSVN\\bin\\svn.exe",
        "C:\\Program Files (x86)\\TortoiseSVN\\bin\\svn.exe",
        "C:\\Program Files\\CollabNet\\Subversion Client\\svn.exe",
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
        "/usr/bin/svn",
        "/usr/local/bin/svn",
        "/opt/homebrew/bin/svn", // macOS Homebrew on Apple Silicon
        "/opt/local/bin/svn",    // macOS MacPorts
    };

    for (const auto& path : paths)
    {
        if (std::filesystem::exists(path))
        {
            return path;
        }
    }

    // Check PATH using which
    FILE* pipe = popen("which svn", "r");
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
