#include "Components/Rendering/SkySunDrive.h"

#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunPath.h"
#include "Mathematics/Interpolation.h"
#include "Rendering/Sky/AtmosphereTransmittance.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/SolarPath.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>

namespace GameEngine::Components::SkySunDrive
{
namespace
{
constexpr float kDayHours = 24.0f;
constexpr double kPi = 3.14159265358979323846;
constexpr double kDegreesToRadians = kPi / 180.0;

// Where the seed places its keys, in degrees of sun elevation, on either side of noon.
constexpr float kSeedElevationsDegrees[] = {-6.0f, -4.0f, -2.0f, -1.0f, 0.0f, 1.0f, 2.0f, 5.0f, 10.0f, 20.0f, 35.0f, 55.0f};
// Below this elevation a seeded segment is Linear in the log domain; above it, Smooth with Auto
// tangents. The keys placed at it read it back a hair either side, so it is compared with a margin.
constexpr float kSmoothAboveElevationDegrees = 5.0f - 0.01f;
// The seed is refined until it is within this many stops of the model...
constexpr float kSeedToleranceStops = 0.5f;
// ...wherever the model gives more than this, in lux.
constexpr float kSeedMinimumModelLux = 0.01f;
// The refinement compares the seed with the model once a minute.
constexpr int kSeedSamplesPerDay = 24 * 60;
// The preview samples the model every 15 minutes, both ends of the day included.
constexpr int kPreviewSamples = 24 * 4 + 1;

float ElevationAtHour(const Rendering::SolarFrame& frame, float hours)
{
    return Rendering::SolarPositionAtHour(frame, hours).ElevationDegrees;
}

// The two hours at which the sun's centre crosses `elevationDegrees` on the path, earlier first, or
// false when it never does (the whole day is above or below it).
bool HoursAtElevation(const Rendering::SolarPathAngles& angles, float elevationDegrees, float& morning, float& evening)
{
    const double sinPole = std::sin(angles.PoleAltitudeRadians);
    const double cosPole = std::cos(angles.PoleAltitudeRadians);
    const double sinDeclination = std::sin(angles.DeclinationRadians);
    const double cosDeclination = std::cos(angles.DeclinationRadians);
    const double denominator = cosPole * cosDeclination;
    if (std::abs(denominator) < 1e-9)
        return false;
    const double cosHourAngle =
        (std::sin(elevationDegrees * kDegreesToRadians) - sinPole * sinDeclination) / denominator;
    if (cosHourAngle <= -1.0 || cosHourAngle >= 1.0)
        return false;
    const double hoursFromNoon = std::acos(cosHourAngle) * 12.0 / kPi;
    morning = static_cast<float>(12.0 - hoursFromNoon);
    evening = static_cast<float>(12.0 + hoursFromNoon);
    return true;
}

// Three significant figures: a seed key an author reads and may retype ("97 700", "0.697"), far inside
// the seed's half-stop tolerance.
float ThreeSignificantFigures(float value)
{
    const double scale = std::pow(10.0, std::floor(std::log10(static_cast<double>(value))) - 2.0);
    return static_cast<float>(std::round(value / scale) * scale);
}

// A seed key: the model's value to three significant figures, held at the curve's floor where the
// model gives less, so a key at night reads 0.001 lx in the inspector and the scene file rather than a
// denormal.
Math::CurveKey SeedKey(float hours, float lux)
{
    Math::CurveKey key{};
    key.Time = hours;
    key.Value = lux > kCurveFloorLux ? ThreeSignificantFigures(lux) : kCurveFloorLux;
    key.Interp = Math::CurveInterp::Linear;
    key.TangentMode = Math::CurveTangentMode::Auto;
    return key;
}

// Smooth where the segment's two ends are both above kSmoothAboveElevationDegrees, Linear otherwise.
void AssignSeedInterpolation(Math::Curve& curve, const Rendering::SolarFrame& frame)
{
    for (uint8_t k = 0; k < curve.KeyCount; ++k)
    {
        const float start = ElevationAtHour(frame, curve.Keys[k].Time);
        const bool hasNext = k + 1 < curve.KeyCount;
        const float end = hasNext ? ElevationAtHour(frame, curve.Keys[k + 1].Time) : start;
        curve.Keys[k].Interp = (hasNext && start >= kSmoothAboveElevationDegrees && end >= kSmoothAboveElevationDegrees)
                                   ? Math::CurveInterp::Smooth
                                   : Math::CurveInterp::Linear;
    }
}

bool HasKeyAt(const Math::Curve& curve, float hours)
{
    for (uint8_t k = 0; k < curve.KeyCount; ++k)
        if (std::abs(curve.Keys[k].Time - hours) < 1e-3f)
            return true;
    return false;
}

// The curve's error against the model in stops, where the model gives light: the sample with the
// largest error, or -1 when every sample is within tolerance.
int WorstSample(const Math::Curve& curve, const std::array<float, kSeedSamplesPerDay>& model)
{
    int worst = -1;
    float worstStops = kSeedToleranceStops;
    for (int m = 0; m < kSeedSamplesPerDay; ++m)
    {
        if (model[m] <= kSeedMinimumModelLux)
            continue;
        const float hours = static_cast<float>(m) / 60.0f;
        const float curveLux = std::max(CurveIlluminanceLux(curve, hours), kCurveFloorLux);
        const float stops = std::abs(std::log2(curveLux / model[m]));
        if (stops > worstStops)
        {
            worstStops = stops;
            worst = m;
        }
    }
    return worst;
}

float LuminanceOfGround(const Rendering::AtmosphereParametersGPU& atmo, const ColorLinear& source, float upDot)
{
    return ColorUtils::LinearRec709Luminance(Rendering::EvaluateGroundLevelSunColor(atmo, source, upDot));
}

// The default sky's physical curve for a 100 000 lx sun (PhysicalSeedCurve at the component's
// defaults), recorded as literal keys: hours, lux, and the segment's interpolation (0 Linear,
// 1 Smooth).
constexpr float kDefaultSunIlluminanceKeys[][3] = {
    {0.0f, 0.001f, 0.0f},
    {5.82592058f, 0.001f, 0.0f},
    {5.86666679f, 0.0185f, 0.0f},
    {5.91296959f, 2.52f, 0.0f},
    {5.9333334f, 22.9f, 0.0f},
    {5.94999981f, 67.3f, 0.0f},
    {6.0f, 67.3f, 0.0f},
    {6.0333333f, 291.0f, 0.0f},
    {6.08703041f, 1190.0f, 0.0f},
    {6.17407942f, 4170.0f, 0.0f},
    {6.43552685f, 19000.0f, 1.0f},
    {6.87345219f, 42900.0f, 1.0f},
    {7.76785231f, 69800.0f, 1.0f},
    {9.23215294f, 86800.0f, 1.0f},
    {12.0f, 94300.0f, 1.0f},
    {14.7678471f, 86800.0f, 1.0f},
    {16.2321472f, 69800.0f, 1.0f},
    {17.1265488f, 42900.0f, 1.0f},
    {17.5644741f, 19000.0f, 0.0f},
    {17.8259201f, 4170.0f, 0.0f},
    {17.9129696f, 1190.0f, 0.0f},
    {17.9666672f, 291.0f, 0.0f},
    {18.0f, 67.3f, 0.0f},
    {18.0499992f, 67.3f, 0.0f},
    {18.0666676f, 22.9f, 0.0f},
    {18.0870304f, 2.52f, 0.0f},
    {18.1333332f, 0.0185f, 0.0f},
    {18.1740799f, 0.001f, 0.0f},
};

float ModelLux(const SkyEnvironment& sky, const Rendering::SolarFrame& frame, float sunLux, float hours)
{
    return SkySunPath::PhysicalSunIlluminanceLux(sky, ElevationAtHour(frame, hours), sunLux, hours);
}
} // namespace

float CurveIlluminanceLux(const Math::Curve& curve, float hours)
{
    float wrapped = std::fmod(hours, kDayHours);
    if (wrapped < 0.0f)
        wrapped += kDayHours;
    return Math::EvaluateCurveKeysLogarithmic(curve.Keys, curve.KeyCount, wrapped, kCurveFloorLux, kDayHours);
}

float PhysicalIlluminanceLux(const SkyEnvironment& sky, float sunLux, float hours)
{
    return ModelLux(sky, Rendering::MakeSolarFrame(SkySunPath::PathAngles(sky)), sunLux, hours);
}

bool SunOnlyHours(const SkyEnvironment& sky, float& outStart, float& outEnd)
{
    const Rendering::SolarPathAngles angles = SkySunPath::PathAngles(sky);
    const float threshold = static_cast<float>(std::asin(Rendering::SunOnlyUpDot(Rendering::SkySystemConfig{})) / kDegreesToRadians);
    if (HoursAtElevation(angles, threshold, outStart, outEnd))
        return true;
    outStart = 0.0f;
    outEnd = kDayHours;
    return Rendering::SolarNoonElevationDegrees(angles) >= threshold;
}

SkyEnvironment ClearDaySky(const SkyEnvironment& sky)
{
    SkyEnvironment clearDay = sky;
    clearDay.AerosolPreset = Rendering::SkyAerosolPreset::CrispDay;
    clearDay.AerosolOpticalDepth = Rendering::SkyAerosol::kCrispDayOpticalDepth;
    return clearDay;
}

std::vector<Math::CurveKey> PhysicalCurveSamples(const SkyEnvironment& sky, float sunLux)
{
    const Rendering::SolarFrame frame = Rendering::MakeSolarFrame(SkySunPath::PathAngles(sky));
    std::vector<Math::CurveKey> samples;
    samples.reserve(kPreviewSamples);
    for (int i = 0; i < kPreviewSamples; ++i)
    {
        const float hours = kDayHours * static_cast<float>(i) / static_cast<float>(kPreviewSamples - 1);
        samples.push_back(SeedKey(hours, ModelLux(sky, frame, sunLux, hours)));
    }
    return samples;
}

Math::Curve PhysicalSeedCurve(const SkyEnvironment& sky, float sunLux)
{
    const SkyEnvironment clearDay = ClearDaySky(sky);
    const Rendering::SolarPathAngles angles = SkySunPath::PathAngles(clearDay);
    const Rendering::SolarFrame frame = Rendering::MakeSolarFrame(angles);
    Math::Curve curve{};
    const float dayLength = Rendering::SolarDayLengthHours(angles);
    if (dayLength <= 0.0f || dayLength >= kDayHours)
    {
        for (int hour = 0; hour < static_cast<int>(kDayHours); ++hour)
            curve.TryInsert(SeedKey(static_cast<float>(hour), ModelLux(clearDay, frame, sunLux, static_cast<float>(hour))));
        AssignSeedInterpolation(curve, frame);
        return curve;
    }

    curve.TryInsert(SeedKey(0.0f, ModelLux(clearDay, frame, sunLux, 0.0f)));
    curve.TryInsert(SeedKey(12.0f, ModelLux(clearDay, frame, sunLux, 12.0f)));
    // A seed elevation whose light is already at the floor carries no shape: keep only the last
    // dark one before the light, which anchors where the rise begins, so the curve's key budget
    // goes to the rise itself.
    constexpr size_t kSeedElevationCount = std::size(kSeedElevationsDegrees);
    for (size_t e = 0; e < kSeedElevationCount; ++e)
    {
        float morning = 0.0f;
        float evening = 0.0f;
        if (!HoursAtElevation(angles, kSeedElevationsDegrees[e], morning, evening))
            continue;
        const float morningLux = ModelLux(clearDay, frame, sunLux, morning);
        const float eveningLux = ModelLux(clearDay, frame, sunLux, evening);
        float nextMorning = 0.0f;
        float nextEvening = 0.0f;
        const bool nextIsLit = e + 1 < kSeedElevationCount &&
                               HoursAtElevation(angles, kSeedElevationsDegrees[e + 1], nextMorning, nextEvening) &&
                               ModelLux(clearDay, frame, sunLux, nextMorning) > kSeedMinimumModelLux;
        if (morningLux <= kSeedMinimumModelLux && eveningLux <= kSeedMinimumModelLux && !nextIsLit)
            continue;
        curve.TryInsert(SeedKey(morning, morningLux));
        curve.TryInsert(SeedKey(evening, eveningLux));
    }
    AssignSeedInterpolation(curve, frame);

    std::array<float, kSeedSamplesPerDay> model{};
    for (int m = 0; m < kSeedSamplesPerDay; ++m)
        model[m] = ModelLux(clearDay, frame, sunLux, static_cast<float>(m) / 60.0f);
    while (curve.KeyCount < Math::Curve::Capacity)
    {
        const int worst = WorstSample(curve, model);
        if (worst < 0)
            break;
        const float hours = static_cast<float>(worst) / 60.0f;
        if (HasKeyAt(curve, hours))
            break;
        curve.TryInsert(SeedKey(hours, model[worst]));
        AssignSeedInterpolation(curve, frame);
    }
    return curve;
}

Math::Curve DefaultSunIlluminanceCurve()
{
    Math::Curve curve{};
    for (const auto& key : kDefaultSunIlluminanceKeys)
    {
        Math::CurveKey k = SeedKey(key[0], key[1]);
        k.Interp = static_cast<Math::CurveInterp>(static_cast<int>(key[2]));
        curve.TryInsert(k);
    }
    return curve;
}

bool IsDefaultSunIlluminanceCurve(const Math::Curve& curve)
{
    const Math::Curve defaults = DefaultSunIlluminanceCurve();
    return std::memcmp(&curve, &defaults, sizeof(Math::Curve)) == 0;
}

bool SeedCurveIfUnauthored(SkyEnvironment& sky, float sunLux)
{
    if (!IsDefaultSunIlluminanceCurve(sky.SunIlluminanceCurve))
        return false;
    sky.SunIlluminanceCurve = PhysicalSeedCurve(sky, sunLux);
    return true;
}

float SkySourceLux(const SkyEnvironment& sky, float hours)
{
    float sunStart = 0.0f;
    float sunEnd = 0.0f;
    if (!SunOnlyHours(sky, sunStart, sunEnd))
        return NoonReferenceLux(sky);
    float wrapped = std::fmod(hours, kDayHours);
    if (wrapped < 0.0f)
        wrapped += kDayHours;
    float sampled = wrapped;
    if (wrapped < sunStart || wrapped > sunEnd)
    {
        const float toStart = wrapped < sunStart ? sunStart - wrapped : sunStart + kDayHours - wrapped;
        const float fromEnd = wrapped > sunEnd ? wrapped - sunEnd : wrapped + kDayHours - sunEnd;
        sampled = toStart <= fromEnd ? sunStart : sunEnd;
    }
    const float model = PhysicalIlluminanceLux(ClearDaySky(sky), kClearNoonSunIlluminanceLux, sampled);
    if (model <= 0.0f)
        return NoonReferenceLux(sky);
    return kClearNoonSunIlluminanceLux * CurveIlluminanceLux(sky.SunIlluminanceCurve, sampled) / model;
}

float NoonReferenceLux(const SkyEnvironment& sky)
{
    const float noonElevation = Rendering::SolarNoonElevationDegrees(SkySunPath::PathAngles(sky));
    const Rendering::SkySystemConfig config{};
    const float noonUpDot = std::max(static_cast<float>(std::sin(noonElevation * kDegreesToRadians)),
                                     Rendering::SunOnlyUpDot(config));
    const Rendering::AtmosphereParametersGPU crispAtmo =
        Rendering::ScatteringAtmosphere(Rendering::SkyAerosol::CrispDay());
    return CurveIlluminanceLux(sky.SunIlluminanceCurve, 12.0f) /
           LuminanceOfGround(crispAtmo, ColorLinear(1.0f, 1.0f, 1.0f), noonUpDot);
}

float CurveAerosolAttenuation(const SkyEnvironment& sky, const ColorLinear& sunTint, float sunUpDot)
{
    const Rendering::SkyAerosol aerosol =
        Rendering::ResolveSkyAerosol(sky.AerosolPreset, sky.AerosolOpticalDepth);
    if (aerosol == Rendering::SkyAerosol::CrispDay())
        return 1.0f;
    const float clampedUpDot = Math::Clamp01(sunUpDot);
    const ColorLinear source =
        ColorUtils::LinearRec709Luminance(sunTint) > 0.0f ? sunTint : ColorLinear(1.0f, 1.0f, 1.0f);
    const float crispLuminance = LuminanceOfGround(
        Rendering::ScatteringAtmosphere(Rendering::SkyAerosol::CrispDay()), source, clampedUpDot);
    if (!(crispLuminance > 0.0f))
        return 1.0f;
    const float sceneLuminance =
        LuminanceOfGround(Rendering::ScatteringAtmosphere(aerosol), source, clampedUpDot);
    return std::max(0.0f, sceneLuminance) / crispLuminance;
}

float MoonlightLux(const SkyEnvironment& sky, float moonUpDot)
{
    if (!sky.ShowMoon)
        return 0.0f;
    const Rendering::SkySystemConfig config{};
    const Rendering::AtmosphereParametersGPU atmo = Rendering::ScatteringAtmosphere(
        Rendering::ResolveSkyAerosol(sky.AerosolPreset, sky.AerosolOpticalDepth));
    const ColorLinear moonGround = Rendering::EvaluateGroundLevelSunColor(atmo, config.moonColor, moonUpDot);
    return MoonlightLuxFromGround(sky, Rendering::MoonPhaseIlluminanceFraction(SanitisedMoonArcPosition(sky.MoonArcPosition)), moonGround);
}

float MoonlightLuxFromGround(const SkyEnvironment& sky, float moonPhaseFraction, const ColorLinear& moonGround)
{
    if (!sky.ShowMoon)
        return 0.0f;
    const Rendering::SkySystemConfig config{};
    return SanitisedMoonlightLux(sky.MoonlightIlluminance) * moonPhaseFraction *
           ColorUtils::LinearRec709Luminance(moonGround) /
           ColorUtils::LinearRec709Luminance(config.moonColor);
}

float MoonlightRatio(const SkyEnvironment& sky)
{
    return SanitisedMoonlightLux(sky.MoonlightIlluminance) / kDefaultMoonlightIlluminanceLux;
}

float SanitisedMoonlightLux(float lux)
{
    return std::isfinite(lux) ? std::clamp(lux, 0.0f, kMoonlightIlluminanceMaxLux) : kDefaultMoonlightIlluminanceLux;
}

float SanitisedMoonArcPosition(float arcPosition)
{
    return Math::Clamp01(arcPosition);
}

} // namespace GameEngine::Components::SkySunDrive
