#include "FileSystem/ConflictMarkers.h"

#include <utility>

namespace GameEngine
{
namespace
{
constexpr std::string_view kStart = "<<<<<<<";
constexpr std::string_view kBase = "|||||||"; // before the text that both sides changed
constexpr std::string_view kSecondSide = "=======";
constexpr std::string_view kEnd = ">>>>>>>";

// Takes the first line, with its line break, from `rest`.
std::string_view TakeLine(std::string_view& rest)
{
    const std::size_t lineBreak = rest.find('\n');
    const std::string_view line = rest.substr(0, lineBreak == std::string_view::npos ? rest.size() : lineBreak + 1);
    rest.remove_prefix(line.size());
    return line;
}
} // namespace

bool IsConflictMarker(std::string_view line)
{
    return line.starts_with(kStart) || line.starts_with(kBase) || line.starts_with(kSecondSide) ||
           line.starts_with(kEnd);
}

std::size_t FirstConflictMarkerLine(std::string_view text)
{
    for (std::size_t number = 1; !text.empty(); ++number)
        if (IsConflictMarker(TakeLine(text)))
            return number;
    return 0;
}

std::optional<std::string> FirstSideOfConflicts(std::string_view text)
{
    std::string side;
    bool isInConflict = false;
    bool isInFirstSide = true;
    while (!text.empty())
    {
        const std::string_view line = TakeLine(text);
        if (!IsConflictMarker(line))
        {
            if (isInFirstSide)
                side += line;
            continue;
        }
        const bool isStart = line.starts_with(kStart);
        if (isStart == isInConflict)
            return std::nullopt;
        isInConflict = !line.starts_with(kEnd);
        isInFirstSide = isStart || !isInConflict;
    }
    return isInConflict ? std::nullopt : std::optional(std::move(side));
}

} // namespace GameEngine
