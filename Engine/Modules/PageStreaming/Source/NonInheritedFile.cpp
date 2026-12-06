#include "NonInheritedFile.h"

#include "FileSystem/FileSystem.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#endif

namespace GameEngine::PageStreaming
{

std::FILE* OpenNonInheritedFile(const std::filesystem::path& path, NonInheritedFileMode mode, std::error_code& error)
{
    error.clear();
#ifdef _WIN32
    // "N": the CRT opens the handle non-inheritable.
    const wchar_t* flags = mode == NonInheritedFileMode::CreateReadWrite ? L"w+bN"
                           : mode == NonInheritedFileMode::OpenReadWrite ? L"r+bN"
                                                                         : L"wbN";
    std::FILE* file = nullptr;
    std::filesystem::path extendedPath;
    ::SetLastError(ERROR_SUCCESS);
    const errno_t result = _wfopen_s(&file, FileSystem::SystemPathOf(path, extendedPath).c_str(), flags);
    if (result == 0)
        return file;
    // The system's code is more exact than the errno that the CRT maps it to. A refusal of the CRT itself (no free
    // stream) makes no system call, so the system's code stays 0.
    const DWORD systemError = ::GetLastError();
    if (systemError != ERROR_SUCCESS)
        error.assign(static_cast<int>(systemError), std::system_category());
    else
        error.assign(result, std::generic_category());
    return nullptr;
#else
    // "e": O_CLOEXEC, so an exec'd child does not keep the descriptor.
    const char* flags = mode == NonInheritedFileMode::CreateReadWrite ? "w+be"
                        : mode == NonInheritedFileMode::OpenReadWrite ? "r+be"
                                                                      : "wbe";
    std::FILE* file = std::fopen(path.c_str(), flags);
    if (!file)
        error.assign(errno, std::generic_category());
    return file;
#endif
}

} // namespace GameEngine::PageStreaming
