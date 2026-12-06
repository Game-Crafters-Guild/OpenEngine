#include "Components/Rendering/PostProcessEffects/HeightFogEffectPresets.h"

#include "Components/Rendering/SkyDayKeys.h"
#include "Mathematics/Interpolation.h"

namespace GameEngine::Components {
namespace {

constexpr SkyScalarDayKeys kDefaultDayKeyTimes{0.0f, 6.0f, 12.0f, 18.0f};

void LerpFloat3(const float* a, const float* b, float t, float* out)
{
    out[0] = Math::Lerp(a[0], b[0], t);
    out[1] = Math::Lerp(a[1], b[1], t);
    out[2] = Math::Lerp(a[2], b[2], t);
}

void SampleDayFloat3(float timeOfDayHours, const SkyScalarDayKeys& dayKeyTimesHours,
                     const float* midnight, const float* dawn, const float* midday, const float* sunset,
                     float* out)
{
    out[0] = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, midnight[0], dawn[0], midday[0], sunset[0]);
    out[1] = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, midnight[1], dawn[1], midday[1], sunset[1]);
    out[2] = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, midnight[2], dawn[2], midday[2], sunset[2]);
}

} // namespace

void ApplyHeightFogPreset(HeightFogEffect& effect, HeightFogPreset preset)
{
    if (preset == HeightFogPreset::Custom)
    {
        effect.Preset = HeightFogPreset::Custom;
        return;
    }

    // A preset is a shape and a fixed-colour look; where the colour comes from stays the user's choice.
    const HeightFogColorMode colorMode = effect.ColorMode;
    effect = HeightFogEffect{};
    effect.ColorMode = colorMode;
    effect.Preset = preset;
    effect.Enabled = true;
    effect.TrackDirectionalLight = true;
    effect.DistanceFogEnabled = true;
    effect.HeightFogEnabled = true;
    effect.UseTimeOfDay = false;

    switch (preset)
    {
    case HeightFogPreset::MorningHaze:
        effect.Intensity = 0.78f;
        effect.Density = 0.34f;
        effect.MaxOpacity = 0.58f;
        effect.MinDistance = 8.0f;
        effect.SmoothLength = 95.0f;
        effect.MaxDistance = 900.0f;
        effect.LayerMode = HeightFogLayerMode::Dominant;
        effect.BaseHeight = 4.0f;
        effect.TransitionLength = 145.0f;
        effect.HorizonHeightOffset = 18.0f;
        effect.HorizonHeightBlendStart = 360.0f;
        effect.HorizonHeightBlendEnd = 900.0f;
        effect.Emissive[0] = 0.58f;
        effect.Emissive[1] = 0.61f;
        effect.Emissive[2] = 0.66f;
        effect.GradientMode = HeightFogGradientMode::MainLight;
        effect.GradientStrength = 0.42f;
        effect.GradientLowColor[0] = 0.50f;
        effect.GradientLowColor[1] = 0.55f;
        effect.GradientLowColor[2] = 0.62f;
        effect.GradientHighColor[0] = 0.92f;
        effect.GradientHighColor[1] = 0.78f;
        effect.GradientHighColor[2] = 0.55f;
        effect.SunColor[0] = 1.0f;
        effect.SunColor[1] = 0.78f;
        effect.SunColor[2] = 0.48f;
        effect.SunIntensity = 1.1f;
        effect.SunIntensityScale = 0.85f;
        effect.Phase = -0.25f;
        effect.NoiseEnabled = true;
        effect.NoiseScale = 140.0f;
        effect.NoiseStrength = 0.12f;
        effect.NoiseContrast = 1.1f;
        effect.NoiseMin = 0.18f;
        effect.NoiseMax = 0.92f;
        effect.NoiseFadeStart = 280.0f;
        effect.NoiseFadeEnd = 760.0f;
        effect.SkyEnabled = true;
        effect.SkyPower = 1.15f;
        effect.SkyFillStart = 0.0f;
        effect.SkyFillEnd = 0.78f;
        effect.SkyHorizonOffset = 0.04f;
        break;
    case HeightFogPreset::GroundMist:
        effect.Intensity = 0.88f;
        effect.Density = 0.58f;
        effect.MaxOpacity = 0.70f;
        effect.MinDistance = 0.0f;
        effect.SmoothLength = 45.0f;
        effect.MaxDistance = 360.0f;
        effect.LayerMode = HeightFogLayerMode::Additive;
        effect.BaseHeight = -2.0f;
        effect.TransitionLength = 42.0f;
        effect.Emissive[0] = 0.62f;
        effect.Emissive[1] = 0.67f;
        effect.Emissive[2] = 0.72f;
        effect.GradientMode = HeightFogGradientMode::Height;
        effect.GradientStrength = 0.62f;
        effect.GradientLowColor[0] = 0.72f;
        effect.GradientLowColor[1] = 0.76f;
        effect.GradientLowColor[2] = 0.80f;
        effect.GradientHighColor[0] = 0.38f;
        effect.GradientHighColor[1] = 0.46f;
        effect.GradientHighColor[2] = 0.55f;
        effect.SunIntensity = 0.35f;
        effect.SunIntensityScale = 0.45f;
        effect.Phase = -0.15f;
        effect.NoiseEnabled = true;
        effect.NoiseScale = 70.0f;
        effect.NoiseStrength = 0.30f;
        effect.NoiseContrast = 1.45f;
        effect.NoiseMin = 0.12f;
        effect.NoiseMax = 0.82f;
        effect.NoiseFadeStart = 120.0f;
        effect.NoiseFadeEnd = 340.0f;
        effect.NoiseVelocity[0] = 0.012f;
        effect.NoiseVelocity[1] = 0.025f;
        effect.NoiseVelocity[2] = 0.0f;
        effect.SkyEnabled = true;
        effect.SkyFillStart = 0.0f;
        effect.SkyFillEnd = 0.48f;
        effect.SkyBottomStrength = 0.08f;
        break;
    case HeightFogPreset::MountainValley:
        effect.Intensity = 0.70f;
        effect.Density = 0.30f;
        effect.MaxOpacity = 0.55f;
        effect.MinDistance = 25.0f;
        effect.SmoothLength = 180.0f;
        effect.MaxDistance = 1600.0f;
        effect.LayerMode = HeightFogLayerMode::Dominant;
        effect.BaseHeight = 40.0f;
        effect.TransitionLength = 220.0f;
        effect.HorizonHeightOffset = 80.0f;
        effect.HorizonHeightBlendStart = 700.0f;
        effect.HorizonHeightBlendEnd = 1600.0f;
        effect.Emissive[0] = 0.42f;
        effect.Emissive[1] = 0.50f;
        effect.Emissive[2] = 0.58f;
        effect.GradientMode = HeightFogGradientMode::Distance;
        effect.GradientStrength = 0.38f;
        effect.GradientLowColor[0] = 0.36f;
        effect.GradientLowColor[1] = 0.44f;
        effect.GradientLowColor[2] = 0.52f;
        effect.GradientHighColor[0] = 0.70f;
        effect.GradientHighColor[1] = 0.77f;
        effect.GradientHighColor[2] = 0.84f;
        effect.SunColor[0] = 0.92f;
        effect.SunColor[1] = 0.86f;
        effect.SunColor[2] = 0.72f;
        effect.SunIntensityScale = 0.75f;
        effect.Phase = -0.40f;
        effect.SkyEnabled = true;
        effect.SkyPower = 1.45f;
        effect.SkyFillStart = 0.05f;
        effect.SkyFillEnd = 0.88f;
        effect.SkyHorizonOffset = 0.03f;
        break;
    case HeightFogPreset::HorizonPollution:
        effect.Intensity = 0.72f;
        effect.Density = 0.40f;
        effect.MaxOpacity = 0.60f;
        effect.MinDistance = 12.0f;
        effect.SmoothLength = 140.0f;
        effect.MaxDistance = 1100.0f;
        effect.LayerMode = HeightFogLayerMode::Additive;
        effect.BaseHeight = 0.0f;
        effect.TransitionLength = 150.0f;
        effect.HorizonHeightOffset = 35.0f;
        effect.HorizonHeightBlendStart = 420.0f;
        effect.HorizonHeightBlendEnd = 1100.0f;
        effect.Emissive[0] = 0.50f;
        effect.Emissive[1] = 0.47f;
        effect.Emissive[2] = 0.42f;
        effect.GradientMode = HeightFogGradientMode::MainLight;
        effect.GradientStrength = 0.70f;
        effect.GradientLowColor[0] = 0.42f;
        effect.GradientLowColor[1] = 0.39f;
        effect.GradientLowColor[2] = 0.36f;
        effect.GradientHighColor[0] = 0.95f;
        effect.GradientHighColor[1] = 0.62f;
        effect.GradientHighColor[2] = 0.38f;
        effect.SunColor[0] = 1.0f;
        effect.SunColor[1] = 0.55f;
        effect.SunColor[2] = 0.32f;
        effect.SunIntensity = 0.75f;
        effect.SunIntensityScale = 0.65f;
        effect.Phase = 0.18f;
        effect.SkyEnabled = true;
        effect.SkyPower = 0.95f;
        effect.SkyFillStart = 0.0f;
        effect.SkyFillEnd = 0.68f;
        effect.SkyHorizonOffset = 0.06f;
        break;
    case HeightFogPreset::Day:
        effect.Intensity = 0.52f;
        effect.Density = 0.20f;
        effect.MaxOpacity = 0.38f;
        effect.MinDistance = 20.0f;
        effect.SmoothLength = 190.0f;
        effect.MaxDistance = 1400.0f;
        effect.LayerMode = HeightFogLayerMode::Dominant;
        effect.BaseHeight = 8.0f;
        effect.TransitionLength = 180.0f;
        effect.HorizonHeightOffset = 25.0f;
        effect.HorizonHeightBlendStart = 650.0f;
        effect.HorizonHeightBlendEnd = 1400.0f;
        effect.Emissive[0] = 0.50f;
        effect.Emissive[1] = 0.58f;
        effect.Emissive[2] = 0.68f;
        effect.GradientMode = HeightFogGradientMode::Distance;
        effect.GradientStrength = 0.18f;
        effect.GradientLowColor[0] = 0.48f;
        effect.GradientLowColor[1] = 0.56f;
        effect.GradientLowColor[2] = 0.66f;
        effect.GradientHighColor[0] = 0.72f;
        effect.GradientHighColor[1] = 0.80f;
        effect.GradientHighColor[2] = 0.92f;
        effect.SunColor[0] = 1.0f;
        effect.SunColor[1] = 0.88f;
        effect.SunColor[2] = 0.62f;
        effect.SunIntensity = 0.85f;
        effect.SunIntensityScale = 0.55f;
        effect.Phase = -0.32f;
        effect.SkyEnabled = true;
        effect.SkyPower = 0.75f;
        effect.SkyFillStart = 0.05f;
        effect.SkyFillEnd = 0.82f;
        effect.SkyHorizonOffset = 0.02f;
        break;
    case HeightFogPreset::Night:
        effect.Intensity = 0.50f;
        effect.Density = 0.24f;
        effect.MaxOpacity = 0.48f;
        effect.MinDistance = 10.0f;
        effect.SmoothLength = 130.0f;
        effect.MaxDistance = 900.0f;
        effect.LayerMode = HeightFogLayerMode::Dominant;
        effect.BaseHeight = 0.0f;
        effect.TransitionLength = 120.0f;
        effect.Emissive[0] = 0.12f;
        effect.Emissive[1] = 0.16f;
        effect.Emissive[2] = 0.24f;
        effect.GradientMode = HeightFogGradientMode::Height;
        effect.GradientStrength = 0.35f;
        effect.GradientLowColor[0] = 0.08f;
        effect.GradientLowColor[1] = 0.12f;
        effect.GradientLowColor[2] = 0.20f;
        effect.GradientHighColor[0] = 0.18f;
        effect.GradientHighColor[1] = 0.23f;
        effect.GradientHighColor[2] = 0.34f;
        effect.SunColor[0] = 0.35f;
        effect.SunColor[1] = 0.42f;
        effect.SunColor[2] = 0.58f;
        effect.SunIntensity = 0.20f;
        effect.SunIntensityScale = 0.35f;
        effect.Phase = -0.2f;
        effect.NoiseEnabled = true;
        effect.NoiseScale = 180.0f;
        effect.NoiseStrength = 0.08f;
        effect.NoiseContrast = 1.05f;
        effect.NoiseMin = 0.10f;
        effect.NoiseMax = 0.95f;
        effect.NoiseFadeStart = 300.0f;
        effect.NoiseFadeEnd = 850.0f;
        effect.SkyEnabled = true;
        effect.SkyPower = 1.0f;
        effect.SkyFillStart = 0.0f;
        effect.SkyFillEnd = 0.65f;
        effect.SkyBottomStrength = 0.05f;
        break;
    default:
        break;
    }
}

float ComputeHeightFogNightBlend(float timeOfDayHours)
{
    return SampleSkyScalarKeyframeCurve(timeOfDayHours, kDefaultDayKeyTimes, 1.0f, 0.25f, 0.0f, 0.30f);
}

void LerpHeightFogEffect(const HeightFogEffect& a, const HeightFogEffect& b, float t, HeightFogEffect& out)
{
    const float u = Math::Clamp01(t);
    out = a;
    out.Intensity = Math::Lerp(a.Intensity, b.Intensity, u);
    out.Density = Math::Lerp(a.Density, b.Density, u);
    out.MaxOpacity = Math::Lerp(a.MaxOpacity, b.MaxOpacity, u);
    out.MinDistance = Math::Lerp(a.MinDistance, b.MinDistance, u);
    out.SmoothLength = Math::Lerp(a.SmoothLength, b.SmoothLength, u);
    out.MaxDistance = Math::Lerp(a.MaxDistance, b.MaxDistance, u);
    out.HorizonHeightOffset = Math::Lerp(a.HorizonHeightOffset, b.HorizonHeightOffset, u);
    out.HorizonHeightBlendStart = Math::Lerp(a.HorizonHeightBlendStart, b.HorizonHeightBlendStart, u);
    out.HorizonHeightBlendEnd = Math::Lerp(a.HorizonHeightBlendEnd, b.HorizonHeightBlendEnd, u);
    out.BaseHeight = Math::Lerp(a.BaseHeight, b.BaseHeight, u);
    out.TransitionLength = Math::Lerp(a.TransitionLength, b.TransitionLength, u);
    LerpFloat3(a.Emissive, b.Emissive, u, out.Emissive);
    out.GradientStrength = Math::Lerp(a.GradientStrength, b.GradientStrength, u);
    LerpFloat3(a.GradientLowColor, b.GradientLowColor, u, out.GradientLowColor);
    LerpFloat3(a.GradientHighColor, b.GradientHighColor, u, out.GradientHighColor);
    LerpFloat3(a.SunDirection, b.SunDirection, u, out.SunDirection);
    LerpFloat3(a.SunColor, b.SunColor, u, out.SunColor);
    out.SunIntensity = Math::Lerp(a.SunIntensity, b.SunIntensity, u);
    out.SunIntensityScale = Math::Lerp(a.SunIntensityScale, b.SunIntensityScale, u);
    out.Phase = Math::Lerp(a.Phase, b.Phase, u);
    out.PhaseWeight0 = Math::Lerp(a.PhaseWeight0, b.PhaseWeight0, u);
    out.PhaseWeight1 = Math::Lerp(a.PhaseWeight1, b.PhaseWeight1, u);
    out.NoiseScale = Math::Lerp(a.NoiseScale, b.NoiseScale, u);
    out.NoiseStrength = Math::Lerp(a.NoiseStrength, b.NoiseStrength, u);
    LerpFloat3(a.NoiseVelocity, b.NoiseVelocity, u, out.NoiseVelocity);
    out.NoiseContrast = Math::Lerp(a.NoiseContrast, b.NoiseContrast, u);
    out.NoiseMin = Math::Lerp(a.NoiseMin, b.NoiseMin, u);
    out.NoiseMax = Math::Lerp(a.NoiseMax, b.NoiseMax, u);
    out.NoiseFadeStart = Math::Lerp(a.NoiseFadeStart, b.NoiseFadeStart, u);
    out.NoiseFadeEnd = Math::Lerp(a.NoiseFadeEnd, b.NoiseFadeEnd, u);
    out.SkyPower = Math::Lerp(a.SkyPower, b.SkyPower, u);
    out.SkyFillStart = Math::Lerp(a.SkyFillStart, b.SkyFillStart, u);
    out.SkyFillEnd = Math::Lerp(a.SkyFillEnd, b.SkyFillEnd, u);
    out.SkyHorizonOffset = Math::Lerp(a.SkyHorizonOffset, b.SkyHorizonOffset, u);
    out.SkyBottomStrength = Math::Lerp(a.SkyBottomStrength, b.SkyBottomStrength, u);

    if (u >= 0.5f)
    {
        out.DistanceFogEnabled = b.DistanceFogEnabled;
        out.HeightFogEnabled = b.HeightFogEnabled;
        out.LayerMode = b.LayerMode;
        out.AxisMode = b.AxisMode;
        out.GradientMode = b.GradientMode;
        out.TrackDirectionalLight = b.TrackDirectionalLight;
        out.NoiseEnabled = b.NoiseEnabled;
        out.SkyEnabled = b.SkyEnabled;
    }
    out.Preset = HeightFogPreset::Custom;
}

void ApplyHeightFogTimeOfDay(HeightFogEffect& effect, float timeOfDayHours)
{
    ApplyHeightFogTimeOfDay(effect, timeOfDayHours, kDefaultDayKeyTimes);
}

void ApplyHeightFogTimeOfDay(HeightFogEffect& effect, float timeOfDayHours, const SkyScalarDayKeys& dayKeyTimesHours)
{
    HeightFogEffect day{};
    HeightFogEffect night{};
    HeightFogEffect dawn{};
    HeightFogEffect sunset{};
    ApplyHeightFogPreset(day, HeightFogPreset::Day);
    ApplyHeightFogPreset(night, HeightFogPreset::Night);
    ApplyHeightFogPreset(dawn, HeightFogPreset::MorningHaze);
    ApplyHeightFogPreset(sunset, HeightFogPreset::HorizonPollution);

    // The keyframes are fixed-colour looks; a fog that takes its colour from the sky keeps doing so.
    const HeightFogColorMode colorMode = effect.ColorMode;
    effect = day;
    effect.ColorMode = colorMode;
    effect.Intensity = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.Intensity, dawn.Intensity, day.Intensity, sunset.Intensity);
    effect.Density = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.Density, dawn.Density, day.Density, sunset.Density);
    effect.MaxOpacity = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.MaxOpacity, dawn.MaxOpacity, day.MaxOpacity, sunset.MaxOpacity);
    effect.MinDistance = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.MinDistance, dawn.MinDistance, day.MinDistance, sunset.MinDistance);
    effect.SmoothLength = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SmoothLength, dawn.SmoothLength, day.SmoothLength, sunset.SmoothLength);
    effect.MaxDistance = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.MaxDistance, dawn.MaxDistance, day.MaxDistance, sunset.MaxDistance);
    effect.HorizonHeightOffset = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.HorizonHeightOffset, dawn.HorizonHeightOffset, day.HorizonHeightOffset, sunset.HorizonHeightOffset);
    effect.HorizonHeightBlendStart = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.HorizonHeightBlendStart, dawn.HorizonHeightBlendStart, day.HorizonHeightBlendStart, sunset.HorizonHeightBlendStart);
    effect.HorizonHeightBlendEnd = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.HorizonHeightBlendEnd, dawn.HorizonHeightBlendEnd, day.HorizonHeightBlendEnd, sunset.HorizonHeightBlendEnd);
    effect.BaseHeight = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.BaseHeight, dawn.BaseHeight, day.BaseHeight, sunset.BaseHeight);
    effect.TransitionLength = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.TransitionLength, dawn.TransitionLength, day.TransitionLength, sunset.TransitionLength);
    SampleDayFloat3(timeOfDayHours, dayKeyTimesHours, night.Emissive, dawn.Emissive, day.Emissive, sunset.Emissive, effect.Emissive);
    effect.GradientMode = HeightFogGradientMode::MainLight;
    effect.GradientStrength = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.GradientStrength, dawn.GradientStrength, day.GradientStrength, sunset.GradientStrength);
    SampleDayFloat3(timeOfDayHours, dayKeyTimesHours, night.GradientLowColor, dawn.GradientLowColor, day.GradientLowColor, sunset.GradientLowColor, effect.GradientLowColor);
    SampleDayFloat3(timeOfDayHours, dayKeyTimesHours, night.GradientHighColor, dawn.GradientHighColor, day.GradientHighColor, sunset.GradientHighColor, effect.GradientHighColor);
    SampleDayFloat3(timeOfDayHours, dayKeyTimesHours, night.SunDirection, dawn.SunDirection, day.SunDirection, sunset.SunDirection, effect.SunDirection);
    SampleDayFloat3(timeOfDayHours, dayKeyTimesHours, night.SunColor, dawn.SunColor, day.SunColor, sunset.SunColor, effect.SunColor);
    effect.SunIntensity = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SunIntensity, dawn.SunIntensity, day.SunIntensity, sunset.SunIntensity);
    effect.SunIntensityScale = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SunIntensityScale, dawn.SunIntensityScale, day.SunIntensityScale, sunset.SunIntensityScale);
    effect.Phase = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.Phase, dawn.Phase, day.Phase, sunset.Phase);
    effect.PhaseWeight0 = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.PhaseWeight0, dawn.PhaseWeight0, day.PhaseWeight0, sunset.PhaseWeight0);
    effect.PhaseWeight1 = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.PhaseWeight1, dawn.PhaseWeight1, day.PhaseWeight1, sunset.PhaseWeight1);
    effect.NoiseScale = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.NoiseScale, dawn.NoiseScale, day.NoiseScale, sunset.NoiseScale);
    effect.NoiseStrength = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.NoiseStrength, dawn.NoiseStrength, day.NoiseStrength, sunset.NoiseStrength);
    SampleDayFloat3(timeOfDayHours, dayKeyTimesHours, night.NoiseVelocity, dawn.NoiseVelocity, day.NoiseVelocity, sunset.NoiseVelocity, effect.NoiseVelocity);
    effect.NoiseContrast = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.NoiseContrast, dawn.NoiseContrast, day.NoiseContrast, sunset.NoiseContrast);
    effect.NoiseMin = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.NoiseMin, dawn.NoiseMin, day.NoiseMin, sunset.NoiseMin);
    effect.NoiseMax = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.NoiseMax, dawn.NoiseMax, day.NoiseMax, sunset.NoiseMax);
    effect.NoiseFadeStart = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.NoiseFadeStart, dawn.NoiseFadeStart, day.NoiseFadeStart, sunset.NoiseFadeStart);
    effect.NoiseFadeEnd = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.NoiseFadeEnd, dawn.NoiseFadeEnd, day.NoiseFadeEnd, sunset.NoiseFadeEnd);
    effect.SkyPower = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SkyPower, dawn.SkyPower, day.SkyPower, sunset.SkyPower);
    effect.SkyFillStart = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SkyFillStart, dawn.SkyFillStart, day.SkyFillStart, sunset.SkyFillStart);
    effect.SkyFillEnd = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SkyFillEnd, dawn.SkyFillEnd, day.SkyFillEnd, sunset.SkyFillEnd);
    effect.SkyHorizonOffset = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SkyHorizonOffset, dawn.SkyHorizonOffset, day.SkyHorizonOffset, sunset.SkyHorizonOffset);
    effect.SkyBottomStrength = SampleSkyScalarKeyframeCurve(timeOfDayHours, dayKeyTimesHours, night.SkyBottomStrength, dawn.SkyBottomStrength, day.SkyBottomStrength, sunset.SkyBottomStrength);
    effect.DistanceFogEnabled = true;
    effect.HeightFogEnabled = true;
    effect.LayerMode = HeightFogLayerMode::Dominant;
    effect.TrackDirectionalLight = true;
    effect.NoiseEnabled = effect.NoiseStrength > 0.01f;
    effect.SkyEnabled = true;
    effect.UseTimeOfDay = true;
    effect.Preset = HeightFogPreset::Custom;
}

} // namespace GameEngine::Components
