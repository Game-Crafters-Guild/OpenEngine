#pragma once

#if defined(_WIN32)

#include <filesystem>
#include <string_view>

namespace GameEngine {
namespace Platform {

/// The program that a detached or code editor start runs for `executable`, or empty with the cause logged: a bare name
/// is the first native program in a PATH folder, never the current folder's; a full path is the file that it names,
/// only when that file is a native program or an app alias. A relative path or any other file starts nothing.
std::filesystem::path ProgramToLaunch(const std::filesystem::path& executable);

/// The full path of `fileName` in the Windows folder that all users share, or empty when the system gives no folder;
/// it checks no file. Start a program of that folder by this path: the search for a bare name reads the current folder.
std::filesystem::path WindowsFolderProgram(std::wstring_view fileName);

} // namespace Platform
} // namespace GameEngine

#endif // _WIN32
