// Child fixture for ConsoleSinkTests. It logs an Info and a Warning line of kConsoleSinkProbeText and one long line
// through a ConsoleSink. With a file argument, it then writes each row of its console's screen buffer to that file as
// UTF-16: the first cell's attribute in decimal, a space, the row's text.

#include "ConsoleSinkProbe.h"

#include "Logger/LogSink.h"

#include <fcntl.h>
#include <fstream>
#include <io.h>
#include <string>
#include <string_view>
#include <sys/stat.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace
{

constexpr int kStandardOutputDescriptor = 1;
constexpr int kStandardErrorDescriptor = 2;

bool IsConsole(DWORD standardStream)
{
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(standardStream), &mode) != 0;
}

int WriteScreenRows(const wchar_t* path, DWORD standardStream = STD_OUTPUT_HANDLE)
{
    const HANDLE output = GetStdHandle(standardStream);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!GetConsoleScreenBufferInfo(output, &info))
        return kConsoleSinkProbeNoConsole;

    std::wstring screen;
    std::wstring row(static_cast<size_t>(info.dwSize.X), L' ');
    for (SHORT y = 0; y <= info.dwCursorPosition.Y; ++y)
    {
        DWORD read = 0;
        ReadConsoleOutputCharacterW(output, row.data(), static_cast<DWORD>(row.size()), COORD{0, y}, &read);
        WORD attribute = 0;
        DWORD attributesRead = 0;
        ReadConsoleOutputAttribute(output, &attribute, 1, COORD{0, y}, &attributesRead);

        const std::wstring_view text = std::wstring_view(row).substr(0, read);
        screen += std::to_wstring(attribute);
        screen += L' ';
        screen += text.substr(0, text.find_last_not_of(L' ') + 1);
        screen += L'\n';
    }

    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(screen.data()),
               static_cast<std::streamsize>(screen.size() * sizeof(wchar_t)));
    return file ? 0 : kConsoleSinkProbeNoScreenFile;
}

// Points the C runtime's `descriptor` at a new file at `path`. _dup2 also sets the process's standard handle.
bool RedirectDescriptor(const wchar_t* path, int descriptor)
{
    const int file = _wopen(path, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (file < 0)
        return false;
    const bool redirected = _dup2(file, descriptor) == 0;
    _close(file);
    return redirected;
}

// The kConsoleSinkProbeRedirectFlag case: the sink starts on the console, then _dup2 points standard output and
// standard error at the two files, and the sink writes one line of each level.
int WriteEachLevelAfterRedirect(const wchar_t* outputPath, const wchar_t* errorPath)
{
    if (!IsConsole(STD_OUTPUT_HANDLE) || !IsConsole(STD_ERROR_HANDLE))
        return kConsoleSinkProbeNoConsole;

    Logger::ConsoleSink::Config config;
    config.IncludeTimestamp = false;
    config.MinLevel = Logger::LogLevel::Trace;
    Logger::ConsoleSink sink(config);
    if (!RedirectDescriptor(outputPath, kStandardOutputDescriptor) ||
        !RedirectDescriptor(errorPath, kStandardErrorDescriptor))
        return kConsoleSinkProbeNoRedirect;

    for (const Logger::LogLevel level : {Logger::LogLevel::Trace, Logger::LogLevel::Debug, Logger::LogLevel::Info,
                                         Logger::LogLevel::Warning, Logger::LogLevel::Error,
                                         Logger::LogLevel::Critical})
        sink.Write(Logger::LogMessage(level, kConsoleSinkProbeText));
    sink.Flush();
    return 0;
}

int WriteWithStderrRedirected(const wchar_t* errorPath, const wchar_t* screenPath)
{
    if (!IsConsole(STD_OUTPUT_HANDLE) || !IsConsole(STD_ERROR_HANDLE))
        return kConsoleSinkProbeNoConsole;

    if (!RedirectDescriptor(errorPath, kStandardErrorDescriptor))
        return kConsoleSinkProbeNoRedirect;

    Logger::ConsoleSink::Config config;
    config.IncludeTimestamp = false;
    config.UseColors = true;
    config.UseStderr = true;
    Logger::ConsoleSink sink(config);
    sink.Write(Logger::LogMessage(Logger::LogLevel::Info, kConsoleSinkProbeText));
    sink.Write(Logger::LogMessage(Logger::LogLevel::Warning, kConsoleSinkProbeText));
    sink.Flush();
    return WriteScreenRows(screenPath, STD_OUTPUT_HANDLE);
}

int WriteWithStdoutRedirected(const wchar_t* outputPath, const wchar_t* screenPath)
{
    if (!IsConsole(STD_OUTPUT_HANDLE) || !IsConsole(STD_ERROR_HANDLE))
        return kConsoleSinkProbeNoConsole;

    if (!RedirectDescriptor(outputPath, kStandardOutputDescriptor))
        return kConsoleSinkProbeNoRedirect;

    Logger::ConsoleSink::Config config;
    config.IncludeTimestamp = false;
    config.UseColors = true;
    config.UseStderr = true;
    Logger::ConsoleSink sink(config);
    sink.Write(Logger::LogMessage(Logger::LogLevel::Info, kConsoleSinkProbeText));
    sink.Write(Logger::LogMessage(Logger::LogLevel::Warning, kConsoleSinkProbeText));
    sink.Flush();
    return WriteScreenRows(screenPath, STD_ERROR_HANDLE);
}

int WriteWithToggledColors(const wchar_t* screenPath)
{
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(output, &mode))
        return kConsoleSinkProbeNoConsole;

    // Clear VT processing before constructing the sink so enabling colors via SetConfig exercises lazy VT activation.
    SetConsoleMode(output, mode & ~static_cast<DWORD>(ENABLE_VIRTUAL_TERMINAL_PROCESSING));

    Logger::ConsoleSink::Config config;
    config.IncludeTimestamp = false;
    config.UseColors = false;
    Logger::ConsoleSink sink(config);
    sink.Write(Logger::LogMessage(Logger::LogLevel::Info, "plain-before"));

    config.UseColors = true;
    sink.SetConfig(config);
    sink.Write(Logger::LogMessage(Logger::LogLevel::Info, "colored-middle"));

    config.UseColors = false;
    sink.SetConfig(config);
    sink.Write(Logger::LogMessage(Logger::LogLevel::Info, "plain-after"));
    sink.Flush();
    return WriteScreenRows(screenPath, STD_OUTPUT_HANDLE);
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc == 4 && std::wstring_view(argv[1]) == kConsoleSinkProbeRedirectFlag)
        return WriteEachLevelAfterRedirect(argv[2], argv[3]);
    if (argc == 4 && std::wstring_view(argv[1]) == kConsoleSinkProbeRedirectStderrFlag)
        return WriteWithStderrRedirected(argv[2], argv[3]);
    if (argc == 4 && std::wstring_view(argv[1]) == kConsoleSinkProbeRedirectStdoutFlag)
        return WriteWithStdoutRedirected(argv[2], argv[3]);
    if (argc == 3 && std::wstring_view(argv[1]) == kConsoleSinkProbeToggleColorsFlag)
        return WriteWithToggledColors(argv[2]);

    if (argc > 1 && !IsConsole(STD_OUTPUT_HANDLE))
        return kConsoleSinkProbeNoConsole;

    Logger::ConsoleSink::Config config;
    config.IncludeTimestamp = false;
    Logger::ConsoleSink sink(config);
    sink.Write(Logger::LogMessage(Logger::LogLevel::Info, kConsoleSinkProbeText));
    sink.Write(Logger::LogMessage(Logger::LogLevel::Warning, kConsoleSinkProbeText));
    std::string longLine = "-";
    for (int i = 0; i < kConsoleSinkProbeLongLineLetters; ++i)
        longLine += kConsoleSinkProbeLongLineLetter;
    sink.Write(Logger::LogMessage(Logger::LogLevel::Info, longLine));
    sink.Flush();

    return argc > 1 ? WriteScreenRows(argv[1]) : 0;
}
