#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

namespace GameEngine::TestUtils
{

/// The start of the skip message of a test that needs a link to a file.
inline constexpr const char* kCannotMakeFileLink = "This process cannot make a symbolic link to a file: ";

/// Makes a folder link at `link` to the folder `target`, an absolute path: a junction on Windows (mklink /J), which
/// needs no right that a plain process lacks; a symbolic link elsewhere. `target` can be missing.
inline bool MakeFolderLink(const std::filesystem::path& link, const std::filesystem::path& target)
{
#if defined(_WIN32)
    const std::wstring command = L"cmd.exe /C mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\" >NUL";
    return _wsystem(command.c_str()) == 0;
#else
    std::error_code error;
    std::filesystem::create_directory_symlink(target, link, error);
    return !error;
#endif
}

/// What the link at `path` points at; empty when no link is there. The answer does not come from the engine's code.
inline std::filesystem::path LinkTargetOf(const std::filesystem::path& path)
{
    std::error_code error;
    std::filesystem::path target = std::filesystem::read_symlink(path, error);
    return error ? std::filesystem::path() : target;
}

} // namespace GameEngine::TestUtils
