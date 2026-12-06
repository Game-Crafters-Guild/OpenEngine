#include "Inspectors/LuxText.h"

#include "Types/StringUtils.h"

#include <cmath>
#include <cstdio>

namespace GameEngine
{
std::string FormatLux(float lux)
{
    char text[32];
    if (lux >= 100.0f)
    {
        // Three significant figures: the inspectors read these as prose, not as a meter, and more
        // digits than the model is good for read as precision it does not have.
        constexpr int kSignificantFigures = 3;
        const int magnitude = static_cast<int>(std::floor(std::log10(lux)));
        const double step = std::pow(10.0, magnitude + 1 - kSignificantFigures);
        const long long rounded = std::llround(std::round(static_cast<double>(lux) / step) * step);
        return FormatGroupedInteger(static_cast<unsigned long long>(rounded)) + kNoBreakSpace + "lx";
    }
    if (lux >= 1.0f)
        std::snprintf(text, sizeof(text), "%.1f", lux);
    else
        std::snprintf(text, sizeof(text), "%.2f", lux);
    return std::string(text) + kNoBreakSpace + "lx";
}

} // namespace GameEngine
