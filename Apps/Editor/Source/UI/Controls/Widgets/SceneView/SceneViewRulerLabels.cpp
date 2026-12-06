#include "UI/Controls/Widgets/SceneView/SceneViewRulerLabels.h"

#include "Types/FormatNumber.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

namespace GameEngine
{
namespace
{
// A label's value reads 0 below this magnitude, and reads as a whole number within this fraction of one.
constexpr float kZeroLabelBelow = 1e-4f;
constexpr float kWholeLabelWithin = 1e-3f;

// The decimals a label shows for a value of `magnitude`: none from 100, then one more for each power of ten below.
int LabelDecimals(float magnitude)
{
    return magnitude >= 100.0f ? 0 : magnitude >= 10.0f ? 1 : magnitude >= 1.0f ? 2 : 3;
}

// The decimals of the corner readout for a value of `pixelsPerUnit`: two below 10, one below 100, none from 100.
int DecimalsForWholeDigits(double pixelsPerUnit)
{
    return pixelsPerUnit >= 100.0 ? 0 : pixelsPerUnit >= 10.0 ? 1 : 2;
}

// The readout's decimals follow its value after rounding, so 9.996 reads "10.0" and not "10.00". The text keeps its
// width while the count of its whole digits does not change.
int DecimalsForUnroundedReadout(float pixelsPerUnit)
{
    const double scale = std::pow(10.0, DecimalsForWholeDigits(pixelsPerUnit));
    return DecimalsForWholeDigits(std::round(pixelsPerUnit * scale) / scale);
}
} // namespace

std::string RulerLabel(float value)
{
    const float magnitude = std::abs(value);
    if (magnitude < kZeroLabelBelow)
        return "0";
    if (std::fabs(value - std::round(value)) < kWholeLabelWithin * std::max(1.0f, magnitude))
        return FormatFixed(std::round(value), 0);
    return FormatFixed(value, LabelDecimals(magnitude));
}

std::string MagnificationLabel(float worldPerPixel, std::optional<int> pixelPerfectScale)
{
    if (pixelPerfectScale)
    {
        constexpr int kMaxPixelScale = 64;
        return std::to_string(std::clamp(*pixelPerfectScale, 1, kMaxPixelScale)) + "x";
    }
    const float pixelsPerUnit = worldPerPixel > 0.0f ? 1.0f / worldPerPixel : 1.0f;
    return FormatFixedPlaces(pixelsPerUnit, DecimalsForUnroundedReadout(pixelsPerUnit)) + " px";
}

} // namespace GameEngine
