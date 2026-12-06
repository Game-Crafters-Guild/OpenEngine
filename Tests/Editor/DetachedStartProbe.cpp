// Child fixture for the Platform::LaunchDetached tests on Windows. It is a program of the windows subsystem, so a
// detached start opens no window. It writes one mark file, detached-start-mark.txt, into the folder that holds this
// program: the argument count on the first line, then each argument on a line of its own in UTF-8. Then it exits.

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace {
std::string ToUtf8(const wchar_t* text)
{
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1)
        return {};
    std::string utf8(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8.data(), length, nullptr, nullptr);
    utf8.resize(static_cast<std::size_t>(length) - 1);
    return utf8;
}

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
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    const std::filesystem::path folder = OwnFolder();
    // The mark gets its final name only when it is whole, so the test never reads a part of it.
    const std::filesystem::path partial = folder / L"detached-start-mark.partial";
    {
        std::ofstream mark(partial, std::ios::binary | std::ios::trunc);
        mark << (__argc - 1) << '\n';
        for (int index = 1; index < __argc; ++index)
            mark << ToUtf8(__wargv[index]) << '\n';
    }
    std::error_code error;
    std::filesystem::rename(partial, folder / L"detached-start-mark.txt", error);
    return error ? EXIT_FAILURE : EXIT_SUCCESS;
}
