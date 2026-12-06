#pragma once

#include <cstdio>
#include <filesystem>
#include <system_error>

namespace GameEngine::PageStreaming
{

/// How a page-streaming file is opened.
enum class NonInheritedFileMode
{
    CreateReadWrite, ///< create or truncate, read and write ("w+b")
    OpenReadWrite,   ///< an existing file, read and write ("r+b")
    CreateWrite,     ///< create or truncate, write only ("wb")
};

/// Opens `path`, of any length (FileSystem::SystemPathOf), with a handle that no child process inherits: a child that
/// holds a store's temporary file makes the publishing rename fail with a sharing violation.
/// Null when the file cannot be opened, with the system's reason in `error`.
std::FILE* OpenNonInheritedFile(const std::filesystem::path& path, NonInheritedFileMode mode, std::error_code& error);

} // namespace GameEngine::PageStreaming
