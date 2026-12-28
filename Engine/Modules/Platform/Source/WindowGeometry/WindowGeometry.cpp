#include "Platform/WindowGeometry.h"

#include "Types/ParseNumber.h"

#include <cstdint>
#include <limits>

namespace GameEngine::Platform
{
namespace
{
std::optional<std::int32_t> ParseInt32(std::string_view text)
{
    const std::optional<std::int64_t> parsed = ParseInt(text);
    if (!parsed || *parsed < std::numeric_limits<std::int32_t>::min() ||
        *parsed > std::numeric_limits<std::int32_t>::max())
        return std::nullopt;
    return static_cast<std::int32_t>(*parsed);
}
} // namespace

std::optional<WindowGeometry> ParseWindowGeometry(std::string_view text)
{
    const std::size_t plus = text.find('+');
    const std::string_view size = text.substr(0, plus);
    const std::size_t times = size.find('x');
    if (times == std::string_view::npos)
        return std::nullopt;
    const std::optional<std::int32_t> width = ParseInt32(size.substr(0, times));
    const std::optional<std::int32_t> height = ParseInt32(size.substr(times + 1));
    if (!width || !height || *width <= 0 || *height <= 0)
        return std::nullopt;

    WindowGeometry geometry;
    geometry.Rect = {.Width = *width, .Height = *height};
    if (plus == std::string_view::npos)
        return geometry;

    const std::string_view position = text.substr(plus + 1);
    const std::size_t secondPlus = position.find('+');
    if (secondPlus == std::string_view::npos)
        return std::nullopt;
    const std::optional<std::int32_t> x = ParseInt32(position.substr(0, secondPlus));
    const std::optional<std::int32_t> y = ParseInt32(position.substr(secondPlus + 1));
    if (!x || !y)
        return std::nullopt;
    geometry.Rect.X = *x;
    geometry.Rect.Y = *y;
    geometry.HasPosition = true;
    return geometry;
}

std::string WindowGeometryRefusal(std::string_view value)
{
    return "--window '" + std::string(value) +
           "' is not valid: use --window <width>x<height>[+<x>+<y>], for example --window 1920x1080+40+40";
}

} // namespace GameEngine::Platform
