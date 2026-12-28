// Child fixture for the Platform::LaunchDetached and Platform::ChildProcess tests. On Windows it is a program of the
// windows subsystem, so a start opens no window. It writes one mark file, detached-start-mark.txt, into the folder that
// holds this program: the argument count on the first line, then each argument on a line of its own in UTF-8. Then it
// exits.

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>

#  include "Types/PathUtils.h"
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace {
#if defined(_WIN32)
std::filesystem::path OwnFolder()
{
    std::wstring path(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD length = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length < path.size())
        {
            path.resize(length);
            return std::filesystem::path(path).parent_path();
        }
        path.resize(path.size() * 2);
    }
}
#else
std::filesystem::path OwnFolder()
{
#  if defined(__APPLE__)
    uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);
    if (size == 0)
        return {};
    std::string buffer(size, '\0');
    if (::_NSGetExecutablePath(buffer.data(), &size) != 0)
        return {};
    return std::filesystem::path(buffer.c_str()).parent_path();
#  else
    std::error_code error;
    const std::filesystem::path executable = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::filesystem::path{} : executable.parent_path();
#  endif
}
#endif

int WriteMarkAndExit(const std::vector<std::string>& arguments)
{
    const std::filesystem::path folder = OwnFolder();
    if (folder.empty())
        return EXIT_FAILURE;
    // The mark gets its final name only when it is whole, so the test never reads a part of it.
    const std::filesystem::path partial = folder / "detached-start-mark.partial";
    {
        std::ofstream mark(partial, std::ios::binary | std::ios::trunc);
        if (!mark)
            return EXIT_FAILURE;
        mark << arguments.size() << '\n';
        for (const std::string& argument : arguments)
            mark << argument << '\n';
    }
    std::error_code error;
    std::filesystem::rename(partial, folder / "detached-start-mark.txt", error);
    return error ? EXIT_FAILURE : EXIT_SUCCESS;
}
} // namespace

#if defined(_WIN32)
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    return WriteMarkAndExit(GameEngine::Utf8Arguments(__argc, __wargv));
}
#else
int main(int argc, char** argv)
{
    std::vector<std::string> arguments;
    if (argc > 1)
    {
        arguments.reserve(static_cast<std::size_t>(argc - 1));
        for (int index = 1; index < argc; ++index)
            arguments.emplace_back(argv[index]);
    }
    return WriteMarkAndExit(arguments);
}
#endif
