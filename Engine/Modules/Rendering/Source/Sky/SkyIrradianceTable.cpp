#include "Rendering/Sky/SkyIrradianceTable.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/VectorOps.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <cmath>

namespace GameEngine {
namespace Rendering {

SkyIrradianceTable SkyLightIrradianceTable(const SkyIrradianceTable& table, const ColorLinear& sunRadiance)
{
    const float inversePi = 1.0f / Mathematics::Pi;
    SkyIrradianceTable irradiance{};
    for (uint32_t i = 0; i < kSkyIrradianceTableCells; ++i)
    {
        const ColorLinear& e = table[i];
        irradiance[i] = ColorLinear(e.r * sunRadiance.r * inversePi, e.g * sunRadiance.g * inversePi,
                                    e.b * sunRadiance.b * inversePi);
    }
    return irradiance;
}

SkyIrradianceColumn SkyIrradianceColumnAt(const SkyIrradianceTable& table, float sunCosine)
{
    constexpr uint32_t kLast = kSkyIrradianceTableEntries - 1u;
    const float sunRoot = std::copysign(std::sqrt(std::abs(sunCosine)), sunCosine);
    const float position =
        Math::Clamp01((sunRoot + kSkyIrradianceSunCosineFloorRoot) / (1.0f + kSkyIrradianceSunCosineFloorRoot)) *
        static_cast<float>(kLast);
    const uint32_t lower = std::min(static_cast<uint32_t>(position), kLast - 1u);
    const float fraction = position - static_cast<float>(lower);
    SkyIrradianceColumn column{};
    for (uint32_t row = 0; row < kSkyIrradianceTableHeights; ++row)
    {
        const ColorLinear& below = table[row * kSkyIrradianceTableEntries + lower];
        const ColorLinear& above = table[row * kSkyIrradianceTableEntries + lower + 1u];
        column[row] = ColorLinear(Math::Lerp(below.r, above.r, fraction), Math::Lerp(below.g, above.g, fraction),
                                  Math::Lerp(below.b, above.b, fraction));
    }
    return column;
}

float SkyLightCubeFloorLuminance(const SkyIrradianceTable& irradiance)
{
    return kSkyLightCubeFloor * ColorUtils::LinearRec709Luminance(irradiance[kSkyIrradianceTableEntries - 1u]);
}

} // namespace Rendering
} // namespace GameEngine
