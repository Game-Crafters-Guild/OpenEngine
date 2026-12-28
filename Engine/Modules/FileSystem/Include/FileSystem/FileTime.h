#pragma once

#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <string>

namespace GameEngine::FileSystem
{

/// The system-clock time of a file time, for a date that a person reads. The conversion goes through the offset of the
/// two clocks now, because std::chrono::clock_cast is not in every C++ library that the engine builds with. Exact to
/// the time between the two reads of now.
inline std::chrono::system_clock::time_point ToSystemTime(std::filesystem::file_time_type fileTime)
{
    return std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        fileTime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
}

namespace Detail
{
// `timePoint` in local time as the std::strftime `format` writes it, at most 31 characters. Empty when the platform
// cannot convert the time to local time.
inline std::string LocalTimeText(std::chrono::system_clock::time_point timePoint, const char* format)
{
    const std::time_t time = std::chrono::system_clock::to_time_t(timePoint);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &time) != 0)
        return {};
#else
    if (localtime_r(&time, &local) == nullptr)
        return {};
#endif
    char text[32];
    const std::size_t length = std::strftime(text, sizeof(text), format, &local);
    return std::string(text, length);
}
} // namespace Detail

/// A file time as the editor shows it to a person: the local date and time, "10 Dec 2026 14:09". Empty when the
/// platform cannot convert the time to local time.
inline std::string LocalFileTimeText(std::filesystem::file_time_type fileTime)
{
    return Detail::LocalTimeText(ToSystemTime(fileTime), "%d %b %Y %H:%M");
}

/// A time as the part of a file name: the local date and time to the second, "2026-12-10-140931", so the names sort
/// by time. Empty when the platform cannot convert the time to local time.
inline std::string LocalTimeForFileName(std::chrono::system_clock::time_point time)
{
    return Detail::LocalTimeText(time, "%Y-%m-%d-%H%M%S");
}

/// A file time as a tool or a log reads it: ISO 8601 in UTC to the second, "2026-12-10T13:09:31Z".
inline std::string UtcFileTimeText(std::filesystem::file_time_type fileTime)
{
    return std::format("{:%Y-%m-%dT%H:%M:%SZ}", std::chrono::floor<std::chrono::seconds>(ToSystemTime(fileTime)));
}

} // namespace GameEngine::FileSystem
