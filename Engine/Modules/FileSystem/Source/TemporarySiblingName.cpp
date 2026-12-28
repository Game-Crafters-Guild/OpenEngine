#include "TemporarySiblingName.h"

#include "FileSystem/FileSystem.h"

#include "Platform/Process.h"
#include "Types/ParseNumber.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <limits>
#include <string>

namespace GameEngine::FileSystem
{
namespace
{
// The name is <target>.ge-<process>-<thread>-<counter>.tmp, with three decimal numbers. Without the mark a copy that a
// person named with a date, such as "Camp.scene.2026-12-26.tmp", has the same form, and a sweep deletes it.
constexpr std::string_view kMark = ".ge-";
constexpr std::string_view kExtension = ".tmp";
constexpr char kSeparator = '-';

// The id of a process or a thread: the whole of `text`, a decimal number of at most 32 bits.
std::optional<std::uint32_t> ParseId(std::string_view text)
{
    const std::optional<std::uint64_t> number = ParseUnsigned(text);
    if (!number || *number > std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
    return static_cast<std::uint32_t>(*number);
}
} // namespace

std::filesystem::path MakeTemporarySiblingPath(const std::filesystem::path& target)
{
    static std::atomic<std::uint64_t> counter{0};
    // Each library of a process has a counter of its own, so two can give one name. Each thread of each library has a
    // `threadMark` of its own, and its address keeps them apart. 32 bits of the hash keep the name short: a file name
    // has at most 255 characters.
    thread_local char threadMark = 0;
    const auto thread = static_cast<std::uint32_t>(std::hash<const void*>{}(&threadMark));
    std::string ending(kMark);
    ending += std::to_string(Platform::GetCurrentProcessId()) + kSeparator + std::to_string(thread) + kSeparator +
              std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
    ending += kExtension;
    std::filesystem::path fileName = target.filename();
    fileName += ending;
    return target.parent_path() / fileName;
}

std::optional<TemporarySiblingName> ReadTemporarySiblingName(std::string_view fileName)
{
    const std::size_t mark = fileName.rfind(kMark);
    if (mark == std::string_view::npos || mark == 0 || !fileName.ends_with(kExtension))
        return std::nullopt;
    std::string_view numbers = fileName.substr(mark + kMark.size());
    numbers.remove_suffix(kExtension.size());
    const std::size_t first = numbers.find(kSeparator);
    const std::size_t last = numbers.rfind(kSeparator);
    if (first == last)
        return std::nullopt; // One separator, or none.
    const std::optional<std::uint32_t> process = ParseId(numbers.substr(0, first));
    const std::optional<std::uint32_t> thread = ParseId(numbers.substr(first + 1, last - first - 1));
    const std::optional<std::uint64_t> counter = ParseUnsigned(numbers.substr(last + 1));
    if (!process || !thread || !counter)
        return std::nullopt;
    return TemporarySiblingName{.Target = fileName.substr(0, mark), .Process = *process};
}

bool IsTemporarySiblingName(std::string_view fileName)
{
    return ReadTemporarySiblingName(fileName).has_value();
}

std::string_view TemporarySiblingTarget(std::string_view fileName)
{
    const std::optional<TemporarySiblingName> name = ReadTemporarySiblingName(fileName);
    return name ? name->Target : std::string_view{};
}

} // namespace GameEngine::FileSystem
