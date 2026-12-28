#include "Platform/Trash.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <cerrno>
#include <filesystem>
#include <system_error>

#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace GameEngine::Platform
{

namespace
{
// Runs gio (GLib), which has the trash of the desktop. An errno, or 0 when it ran. Its exit code is the same for each
// failure and does not name the file.
int RunGioTrash(std::span<const std::filesystem::path> paths)
{
    std::vector<char*> arguments{const_cast<char*>("gio"), const_cast<char*>("trash"), const_cast<char*>("--")};
    for (const std::filesystem::path& path : paths)
        arguments.push_back(const_cast<char*>(path.c_str()));
    arguments.push_back(nullptr);
    pid_t child = 0;
    if (const int error = posix_spawnp(&child, "gio", nullptr, nullptr, arguments.data(), environ))
        return error;
    int status = 0;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return errno;
    return 0;
}

// False when the user has no right to take `path` out of its folder. No trash gets it then, and no delete either.
bool CanLeaveItsFolder(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto isWritable = [](const std::filesystem::path& folder)
    { return access(folder.c_str(), W_OK | X_OK) == 0; };
    return isWritable(path.has_parent_path() ? path.parent_path() : ".") &&
           (!std::filesystem::is_directory(std::filesystem::symlink_status(path, ec)) || isWritable(path));
}
} // namespace

std::vector<TrashResult> MoveToTrash(std::span<const std::filesystem::path> paths)
{
    std::vector<TrashResult> results(paths.size(), TrashResult::Failed);
    if (paths.empty())
        return results;
    const int error = RunGioTrash(paths);
    for (std::size_t index = 0; index < paths.size(); ++index)
    {
        std::error_code ec;
        const std::filesystem::path& path = paths[index];
        if (std::filesystem::symlink_status(path, ec).type() == std::filesystem::file_type::not_found)
            results[index] = TrashResult::Moved;
        else if (error == ENOENT || (error == 0 && CanLeaveItsFolder(path)))
            results[index] = TrashResult::NoTrash;
        else
            Logger::Log::Warning("Platform: the trash did not take '{}'{}", PathToNativeUtf8(path),
                                 error == 0 ? std::string() : ": " + std::generic_category().message(error));
    }
    return results;
}

} // namespace GameEngine::Platform
