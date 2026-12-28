#include "Logger/LogSink.h"
#include "Logger/Logger.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <span>
#include <string_view>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef FormatMessage // Avoid conflict with Windows API
#include "Types/Utf16Text.h"
#else
#include <unistd.h>
#endif

namespace Logger
{

namespace
{

// Appends "hh:mm:ss.mmm" in local time to `out`, caching the local-time conversion per second.
// A failed local-time call writes 00:00:00. On Windows, localtime_s fails for every time before the epoch.
void AppendTimestamp(std::string& out, const TimePoint& timestamp)
{
    thread_local bool hasCachedTime = false;
    thread_local std::time_t cachedTimeT = 0;
    thread_local std::tm cachedTm = {};

    const auto flooredSeconds = std::chrono::floor<std::chrono::seconds>(timestamp);
    const std::time_t timeT = std::chrono::system_clock::to_time_t(
        std::chrono::time_point_cast<std::chrono::system_clock::duration>(flooredSeconds));

    std::tm localTm = {};
    if (hasCachedTime && timeT == cachedTimeT)
    {
        localTm = cachedTm;
    }
    else
    {
        std::tm converted = {};
#if defined(_WIN32)
        const bool ok = localtime_s(&converted, &timeT) == 0;
#else
        const bool ok = localtime_r(&timeT, &converted) != nullptr;
#endif
        if (ok)
        {
            cachedTimeT = timeT;
            cachedTm = converted;
            hasCachedTime = true;
            localTm = converted;
        }
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(timestamp - flooredSeconds).count();

    char text[16];
    const int written = std::snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d",
                                      localTm.tm_hour, localTm.tm_min, localTm.tm_sec,
                                      static_cast<int>(ms));
    if (written > 0)
    {
        const size_t length = std::min(static_cast<size_t>(written), sizeof(text) - 1);
        out.append(text, length);
    }
}

#if defined(_WIN32)

struct ConsoleTarget
{
    HANDLE Handle = nullptr;
    DWORD Mode = 0;
};

// The handle and mode of a standard stream when it is a console, else a null handle.
// _dup2 can change the handle at any time, so a caller asks again for each line.
ConsoleTarget ConsoleHandle(DWORD standardStream)
{
    const HANDLE handle = GetStdHandle(standardStream);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
        return {};
    DWORD mode = 0;
    if (!GetConsoleMode(handle, &mode))
        return {};
    return {handle, mode};
}

// Enables ANSI escape processing on `console` when needed and returns whether it is active.
bool EnableVirtualTerminalProcessing(ConsoleTarget console)
{
    if ((console.Mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0)
        return true;
    return SetConsoleMode(console.Handle, console.Mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
}

// Writes UTF-8 text to a console as UTF-16. A console shows written bytes in its own code page, which is not UTF-8,
// so text outside ASCII goes through WriteConsoleW. The units go through a fixed buffer on the stack: no allocation.
class ConsoleTextWriter
{
  public:
    explicit ConsoleTextWriter(HANDLE console)
        : m_Console(console)
    {
    }

    void Append(std::string_view utf8)
    {
        while (!utf8.empty())
        {
            const GameEngine::Utf16Conversion done =
                GameEngine::Utf8ToUtf16Into(utf8, std::span<wchar_t>(m_Units).subspan(m_Count));
            m_Count += done.UnitsWritten;
            utf8.remove_prefix(done.BytesRead);
            // The conversion stops before a character that does not fit, so the buffer goes out before the rest.
            if (!utf8.empty())
                Flush();
        }
    }

    void Flush()
    {
        DWORD written = 0;
        if (m_Count > 0)
            WriteConsoleW(m_Console, m_Units, static_cast<DWORD>(m_Count), &written, nullptr);
        m_Count = 0;
    }

  private:
    static constexpr size_t kCapacity = 1024;
    // A character takes at most two units, so an empty buffer always takes the next character.
    static_assert(kCapacity >= 2);

    HANDLE m_Console;
    wchar_t m_Units[kCapacity];
    size_t m_Count = 0;
};

#else

bool IsTerminalStream(FILE* stream)
{
    if (stream == nullptr)
        return false;
    const int fd = fileno(stream);
    return fd >= 0 && isatty(fd) != 0;
}

#endif

} // namespace

std::string_view LogSink::FormatMessage(const LogMessage& message,
                                        bool includeTimestamp,
                                        bool includeLevel,
                                        bool includeSource) const
{
    // Reuse a thread_local buffer to avoid per-call allocation.
    // The drain thread is the primary caller, so this buffer stabilizes quickly.
    thread_local std::string result;
    result.clear();

#if LOGGER_ENABLE_TIMESTAMPS
    if (includeTimestamp)
    {
        result += '[';
        AppendTimestamp(result, message.Timestamp);
        result += "] ";
    }
#endif

    if (includeLevel)
    {
        result += '[';
        result += LogLevelToString(message.Level);
        result += "] ";
    }

    if (message.Channel != CoreLog().Index)
    {
        result += '[';
        result += Log::GetChannelName(message.Channel);
        result += "] ";
    }

    if (message.ThreadId[0] != '\0')
    {
        result += "[T:";
        result.append(message.ThreadId, std::min(std::strlen(message.ThreadId), size_t(6)));
        result += "] ";
    }

#if LOGGER_ENABLE_SOURCE_LOCATION
    if (includeSource && !message.SourceFile.empty())
    {
        const char* path = message.SourceFile.c_str();
        const char* lastSlash = std::strrchr(path, '/');
        const char* lastBackslash = std::strrchr(path, '\\');
        const char* filename = path;
        if (lastSlash && lastSlash > filename)
            filename = lastSlash + 1;
        if (lastBackslash && lastBackslash > filename)
            filename = lastBackslash + 1;

        result += '[';
        result += filename;
        result += ':';
        char lineBuf[12];
        std::snprintf(lineBuf, sizeof(lineBuf), "%d", message.SourceLine);
        result += lineBuf;
        if (!message.Function.empty())
        {
            result += " in ";
            result += message.Function;
        }
        result += "] ";
    }
#endif

    result += message.Message;
    return result;
}

std::string FormatTimestamp(const TimePoint& timestamp)
{
    std::string text;
    AppendTimestamp(text, timestamp);
    return text;
}

// ========================================
// ConsoleSink Implementation
// ========================================

ConsoleSink::ConsoleSink(const Config& config)
    : m_Config(config)
{
}

void ConsoleSink::Write(const LogMessage& message)
{
    if (!ShouldLog(message.Level))
        return;

    const std::string_view formattedMessage = FormatMessage(message,
                                                            m_Config.IncludeTimestamp,
                                                            true,
                                                            m_Config.IncludeSource);

    const bool useStderr = m_Config.UseStderr && (message.Level >= LogLevel::Warning);
    std::ostream* output = useStderr ? &std::cerr : &std::cout;

#if defined(_WIN32)
    if (const ConsoleTarget console = ConsoleHandle(useStderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
        console.Handle != nullptr)
    {
        // Text that the stream holds goes out first, so the lines keep their order.
        output->flush();
        const bool useColor = m_Config.UseColors && EnableVirtualTerminalProcessing(console);
        ConsoleTextWriter writer(console.Handle);
        if (useColor)
            writer.Append(LogLevelToColorCode(message.Level));
        writer.Append(formattedMessage);
        if (useColor)
            writer.Append(GetColorReset());
        writer.Append("\n");
        writer.Flush();
        return;
    }

    *output << formattedMessage << '\n';
#else
    const bool useColor = m_Config.UseColors && IsTerminalStream(useStderr ? stderr : stdout);

    if (useColor)
    {
        *output << LogLevelToColorCode(message.Level);
    }

    *output << formattedMessage;

    if (useColor)
    {
        *output << GetColorReset();
    }

    *output << '\n';
#endif

    if (message.Level >= LogLevel::Error)
    {
        output->flush();
    }
}

void ConsoleSink::Flush()
{
    std::cout.flush();
    std::cerr.flush();
}

bool ConsoleSink::ShouldLog(LogLevel level) const
{
    return level >= m_Config.MinLevel;
}

bool ConsoleSink::IsAvailable() const
{
    return true;
}

} // namespace Logger
