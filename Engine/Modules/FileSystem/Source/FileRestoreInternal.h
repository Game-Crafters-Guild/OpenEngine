#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace GameEngine::FileSystem
{

// The file at the end of the chain of symbolic links that starts at `path`, or `path` when it is no link. A relative
// link reads against the folder of the link. Empty, with a warning and its cause in `reason` (when not null), when a
// link cannot be read or the chain loops.
std::filesystem::path FileBehindLinks(const std::filesystem::path& path, std::string* reason);

// Gives the file `from` the second name `to` (native), or copies it there. A copy that fails can leave a part.
// Both paths are in the form of SystemPathOf.
bool KeepFileAs(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error);

// Puts the file `from` in place of `to`. On a failure `from` stays whole, and native allocates no memory.
// Both paths are in the form of SystemPathOf.
bool MoveFileOver(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error);

} // namespace GameEngine::FileSystem
