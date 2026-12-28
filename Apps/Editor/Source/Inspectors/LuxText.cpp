#include "Inspectors/LuxText.h"

#include "Types/StringUtils.h"

#include <cmath>
#include <cstdio>

namespace GameEngine
{
namespace
{
std::string FormatLightValue(float value, const char* unit)
{
    char text[32];
    if (value >= 100.0f)
    {
        // Three significant figures: the inspectors read these as prose, not as a meter, and more
        // digits than the model is good for read as precision it does not have.
        constexpr int kSignificantFigures = 3;
        const int magnitude = static_cast<int>(std::floor(std::log10(value)));
        const double step = std::pow(10.0, magnitude + 1 - kSignificantFigures);
        const long long rounded = std::llround(std::round(static_cast<double>(value) / step) * step);
        return FormatGroupedInteger(static_cast<unsigned long long>(rounded)) + kNoBreakSpace + unit;
    }
    if (value >= 1.0f)
        std::snprintf(text, sizeof(text), "%.1f", value);
    else
        std::snprintf(text, sizeof(text), "%.2f", value);
    return std::string(text) + kNoBreakSpace + unit;
}
} // namespace

std::string FormatLux(float lux)
{
    return FormatLightValue(lux, "lx");
}

std::string FormatNits(float nits)
{
    return FormatLightValue(nits, "nits");
}

} // namespace GameEngine
