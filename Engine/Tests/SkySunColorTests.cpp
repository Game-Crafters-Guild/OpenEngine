// The sun's colour is the atmosphere's, and it is applied exactly once on each path.
//
// Two quantities, two consumers, and conflating them is the defect this suite exists to pin:
//   * ABOVE the atmosphere (SkySettings::primarySunColor) — what the sky-view LUT multiplies into
//     its in-scatter source term and what the sun disc scales. Both apply the transmittance LUT
//     themselves, so anything pre-reddened here is reddened twice.
//   * AT the ground (SkySettings::primarySunGroundColor) — what the linked directional light and
//     the fog sun carry, so a lit surface warms with the sky instead of drifting away from it.
//
// EvaluateGroundLevelSunColor is the CPU mirror of sky_transmittance_lut.comp: a light's colour is
// decided long before that LUT is sampled, so the model has to exist on both sides. The mirror is
// only worth having if it stays a mirror, which is what the analytic and contract tests below are
// for — the numeric ones pin the integral against closed form and against its own converged limit,
// and the source contract fails if the shader's integrand or quadrature moves out from under it.
//
// Reads the repo shader source via GE_RENDERER_REPO_ROOT, the same dev-only anchor
// SkyGroundBounceContractTests uses: the source file is the artifact under test, and a staged copy
// only refreshes when its staging target rebuilds, which a shader-only edit does not.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h" // ResolveLightColorIntensity
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h" // World::AddComponentImmediate/GetComponent definitions
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "Engine/Rendering/FogSunLightingResolver.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyEnvironmentSource.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Rendering/Sky/AtmosphereTransmittance.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySystem.h"
#include "Types/ColorUtils.h"

using namespace GameEngine;

namespace
{

constexpr ColorLinear kWhite{1.0f, 1.0f, 1.0f};

Rendering::AtmosphereParametersGPU DefaultAtmosphere()
{
    Rendering::AtmosphereParametersGPU atmo{};
    Rendering::SkyRenderer::FillAtmosphere(atmo, Rendering::SkyPlanet{}, Rendering::SkyAerosol::CrispDay());
    return atmo;
}

float MuForElevationDegrees(float degrees)
{
    return std::sin(degrees * 3.14159265358979323846f / 180.0f);
}

// Independent, converged reference for the optical depth the production code integrates: double
// precision, 128x the production step count, written out longhand rather than calling the
// production code so a change there cannot move the reference with it.
void ReferenceOpticalDepth(const Rendering::AtmosphereParametersGPU& atmo, double mu,
                           double outTau[3], int steps = 4096)
{
    outTau[0] = outTau[1] = outTau[2] = 0.0;
    const double r = atmo.planetRadius;
    auto intersect = [&](double sphereRadius) {
        const double b = 2.0 * r * mu;
        const double c = r * r - sphereRadius * sphereRadius;
        const double disc = b * b - 4.0 * c;
        if (disc <= 0.0)
            return 0.0;
        const double s = std::sqrt(disc);
        const double t0 = 0.5 * (-b - s);
        const double t1 = 0.5 * (-b + s);
        double t = 1e20;
        if (t0 > 0.0) t = std::min(t, t0);
        if (t1 > 0.0) t = std::min(t, t1);
        return (t < 1e19) ? t : 0.0;
    };

    double sMax = intersect(atmo.atmosphereRadius);
    if (mu < 0.0)
    {
        const double sGround = intersect(atmo.planetRadius);
        if (sGround > 0.0)
            sMax = sGround;
    }
    if (sMax <= 0.0)
        return;

    const double ds = sMax / steps;
    for (int i = 0; i < steps; ++i)
    {
        const double sMid = (i + 0.5) * ds;
        const double height =
            std::max(0.0, std::sqrt(r * r + sMid * sMid + 2.0 * r * mu * sMid) - atmo.planetRadius);
        const double rayleigh = std::exp(-height / atmo.rayleighScaleHeight);
        const double mie = std::exp(-height / atmo.mieScaleHeight);
        const double ozone =
            std::max(0.0, 1.0 - std::fabs(height - atmo.ozoneCenterHeight) / atmo.ozoneHalfWidth);
        for (int c = 0; c < 3; ++c)
            outTau[c] += (atmo.betaRayleigh[c] * rayleigh + (atmo.betaMie[c] + atmo.mieAbsorption[c]) * mie +
                          atmo.ozoneAbsorption[c] * ozone) *
                         ds;
    }
}

// The reference above, expressed the way the production function reports it: relative to the
// zenith path, because that is the elevation at which a light's illuminance is authored.
void ReferenceGroundColor(const Rendering::AtmosphereParametersGPU& atmo, double mu, double out[3])
{
    double tau[3];
    double zenith[3];
    ReferenceOpticalDepth(atmo, mu, tau);
    ReferenceOpticalDepth(atmo, 1.0, zenith);
    for (int c = 0; c < 3; ++c)
        out[c] = std::exp(zenith[c] - tau[c]);
}

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

std::string LoadShader(const char* relativePath)
{
#ifndef GE_RENDERER_REPO_ROOT
    (void)relativePath;
    return {};
#else
    return ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                        "Engine/Modules/Rendering/Shaders" / relativePath);
#endif
}

// Engine sources under Engine/Source, read from the repo for the same reason LoadShader does: the
// source file is the artifact under test.
std::string LoadEngineSource(const char* relativePath)
{
#ifndef GE_RENDERER_REPO_ROOT
    (void)relativePath;
    return {};
#else
    return ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Source" /
                        relativePath);
#endif
}

} // namespace

// Verify the yardstick before measuring with it. For a straight-up ray the path parameter IS the
// height, so the optical depth has a closed form: beta * H * (1 - exp(-thickness / H)) for Rayleigh,
// and the ozone tent's area, its half width, for ozone. With Mie switched off (its 1200 m scale
// height is the term any quadrature resolves worst) the test's own converged reference must land on
// it — otherwise every comparison below is against a broken ruler.
TEST(SkySunColor, TheReferenceIntegralMatchesTheAnalyticRadialForm)
{
    Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();
    atmo.betaMie[0] = atmo.betaMie[1] = atmo.betaMie[2] = 0.0f;
    atmo.mieAbsorption[0] = atmo.mieAbsorption[1] = atmo.mieAbsorption[2] = 0.0f;
    const float thickness = atmo.atmosphereRadius - atmo.planetRadius;

    double reference[3];
    ReferenceOpticalDepth(atmo, 1.0, reference);

    for (int c = 0; c < 3; ++c)
    {
        const double expected = atmo.betaRayleigh[c] * atmo.rayleighScaleHeight *
                                    (1.0 - std::exp(-thickness / atmo.rayleighScaleHeight)) +
                                atmo.ozoneAbsorption[c] * atmo.ozoneHalfWidth;
        EXPECT_NEAR(reference[c], expected, expected * 0.001) << "channel " << c;
    }
}

// The 512-step quadrature is inherited from the shader, not a free parameter: it has to be close
// enough to the converged integral that the light's colour is the atmosphere's answer rather than
// the step count's.
TEST(SkySunColor, QuadratureAgreesWithItsConvergedLimit)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();

    for (float elevation : {90.0f, 45.0f, 30.0f, 15.0f, 7.5f, 2.0f, 0.0f})
    {
        const float mu = MuForElevationDegrees(elevation);
        const ColorLinear actual = Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, mu);
        const float actualChannels[3] = {actual.r, actual.g, actual.b};

        double reference[3];
        ReferenceGroundColor(atmo, mu, reference);

        for (int c = 0; c < 3; ++c)
        {
            // Relative on a floor, because the horizon's blue channel is ~1e-4 and an absolute
            // tolerance there would pass anything.
            const double tolerance = std::max(reference[c] * 0.001, 1e-5);
            EXPECT_NEAR(actualChannels[c], reference[c], tolerance)
                << "elevation " << elevation << " channel " << c;
        }
    }
}

// An overhead source comes through unchanged. A directional light's authored illuminance is
// already a ground value, so re-applying the overhead extinction to it would dim every scene's key
// light at noon — the one hour this change is not allowed to touch.
TEST(SkySunColor, AnOverheadSourceIsUnchanged)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();
    const ColorLinear source(0.9f, 0.8f, 0.7f);

    const ColorLinear color = Rendering::EvaluateGroundLevelSunColor(atmo, source, 1.0f);

    EXPECT_FLOAT_EQ(color.r, source.r);
    EXPECT_FLOAT_EQ(color.g, source.g);
    EXPECT_FLOAT_EQ(color.b, source.b);
}

// The ground color for three sources and elevations, recorded on Windows. The relative tolerance
// holds the math library differences of other platforms; each source has three different channels,
// so a swapped or dropped channel fails.
TEST(SkySunColor, GroundColorMatchesTheRecordedValues)
{
    constexpr float kRelativeTolerance = 1e-4f;
    struct Case
    {
        ColorLinear Source;
        float Mu;
        ColorLinear Expected;
    };
    const Case cases[] = {
        {ColorLinear(0.25f, 0.5f, 2.0f), 0.5f, ColorLinear(0.220613271f, 0.411898375f, 1.41165149f)},
        {ColorLinear(1.0f, 0.9f, 0.8f), 0.0871557f, ColorLinear(0.32462433f, 0.149478957f, 0.0296552274f)},
        {ColorLinear(0.6f, 0.7f, 0.8f), -0.05f, ColorLinear(2.4855311e-12f, 2.36818335e-18f, 1.50102541e-29f)},
    };
    for (const Case& testCase : cases)
    {
        const ColorLinear actual =
            Rendering::EvaluateGroundLevelSunColor(Rendering::ScatteringAtmosphere(Rendering::SkyAerosol::CrispDay()), testCase.Source, testCase.Mu);
        EXPECT_NEAR(actual.r, testCase.Expected.r, testCase.Expected.r * kRelativeTolerance) << "mu " << testCase.Mu;
        EXPECT_NEAR(actual.g, testCase.Expected.g, testCase.Expected.g * kRelativeTolerance) << "mu " << testCase.Mu;
        EXPECT_NEAR(actual.b, testCase.Expected.b, testCase.Expected.b * kRelativeTolerance) << "mu " << testCase.Mu;
    }
}

// The shape of an atmospheric sun: monotonically dimmer as the path lengthens, and reddening as it
// dims because blue scatters out first. Monotonic THROUGH the horizon crossing as well — the raw
// integral is not (a chord through the planet is shorter than the grazing path above it), which
// would make a setting sun flare before it went out.
TEST(SkySunColor, DimsAndReddensMonotonicallyAsTheSunDescends)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();

    ColorLinear previous = Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, MuForElevationDegrees(90.0f));
    EXPECT_FLOAT_EQ(ColorUtils::LinearRec709Luminance(previous), 1.0f);

    for (float elevation : {60.0f, 45.0f, 30.0f, 15.0f, 7.5f, 2.0f, 0.5f, 0.0f})
    {
        const ColorLinear current =
            Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, MuForElevationDegrees(elevation));
        EXPECT_LT(ColorUtils::LinearRec709Luminance(current), ColorUtils::LinearRec709Luminance(previous))
            << "elevation " << elevation;
        EXPECT_LT(current.r, previous.r) << "elevation " << elevation;
        EXPECT_LT(current.g, previous.g) << "elevation " << elevation;
        EXPECT_LT(current.b, previous.b) << "elevation " << elevation;
        EXPECT_GT(current.r / std::max(current.b, 1e-30f),
                  previous.r / std::max(previous.b, 1e-30f))
            << "elevation " << elevation << " must be redder than the one above it";
        previous = current;
    }

    for (float elevation : {-0.5f, -1.0f, -2.0f, -3.0f, -5.0f})
    {
        const ColorLinear current =
            Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, MuForElevationDegrees(elevation));
        EXPECT_LE(ColorUtils::LinearRec709Luminance(current), ColorUtils::LinearRec709Luminance(previous))
            << "elevation " << elevation << " — a set sun must not brighten";
        previous = current;
    }
}

// A 15-degree sun is the case that made this lane: warm, and warm means the channels come out
// ordered R > G > B. Blue above green is a magenta light — no optical depth produces one, so an
// authored ramp is the only thing that can, and this is the assertion that catches one returning.
TEST(SkySunColor, LowSunIsWarmAndOrderedNotMagenta)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();

    const ColorLinear color = Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, MuForElevationDegrees(15.0f));

    EXPECT_GT(color.r, color.g) << "red must survive the longest path";
    EXPECT_GT(color.g, color.b) << "green above blue: blue scatters out first";
    EXPECT_GT(color.g / color.b, 1.4f) << "the warmth has to be visible, not a rounding artefact";
    // Still a daylight sun, not a dusk one: through the default crisp day's aerosol (optical depth
    // 0.06) a 15-degree sun keeps about 60 % of its overhead luminous flux (0.59 measured).
    EXPECT_GT(ColorUtils::LinearRec709Luminance(color), 0.49f);
    EXPECT_LT(ColorUtils::LinearRec709Luminance(color), 0.69f);
}

// Once the moon has taken the primary slot (SkySystemConfig's blend completes at sunY = -0.17,
// about -9.8 degrees) the sun must contribute nothing. A floor here would light a night scene with
// a phantom sun — which is exactly what an authored colour ramp that never reaches zero does.
TEST(SkySunColor, ASetSourceIsExtinguished)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();

    for (float elevation : {-9.8f, -30.0f, -90.0f})
    {
        const ColorLinear color =
            Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, MuForElevationDegrees(elevation));
        EXPECT_LT(ColorUtils::LinearRec709Luminance(color), 1e-5f)
            << "elevation " << elevation;
    }

    // And it is already almost gone at the horizon itself.
    const ColorLinear atHorizon = Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, 0.0f);
    EXPECT_LT(ColorUtils::LinearRec709Luminance(atHorizon), 0.06f);
}

// The colour above the atmosphere is carried through untouched by anything except the extinction,
// so a moon (or an authored light tint) keeps its own chromaticity on the way down.
TEST(SkySunColor, ScalesTheSourceColourRatherThanReplacingIt)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();
    const float mu = MuForElevationDegrees(40.0f);

    const ColorLinear white = Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, mu);

    const ColorLinear tinted(0.25f, 0.5f, 2.0f);
    const ColorLinear result = Rendering::EvaluateGroundLevelSunColor(atmo, tinted, mu);

    EXPECT_NEAR(result.r, white.r * tinted.r, white.r * tinted.r * 1e-5f);
    EXPECT_NEAR(result.g, white.g * tinted.g, white.g * tinted.g * 1e-5f);
    EXPECT_NEAR(result.b, white.b * tinted.b, white.b * tinted.b * 1e-5f);
}

// The daytime sun the sky shaders see must stay unattenuated: they apply the transmittance LUT
// themselves. This is the pairing that turns one reddening into two if it is ever broken.
TEST(SkySunColor, TheSourceAboveTheAtmosphereIsWhiteWhileTheGroundColourIsNot)
{
    Rendering::SkySettings settings{};
    settings.timeOfDayHours = 17.0f;
    const Rendering::SkySystemConfig config{};
    Rendering::SkySystemState state{};

    Rendering::ComputeSimpleSunMoon(settings, config, Rendering::MakeSolarFrame(Rendering::EarthPathAngles({})), state);
    Rendering::ApplySimpleLightingToSkySettings(state, config, kWhite, settings.primarySunIntensity, settings);

    ASSERT_GT(settings.primarySunDir[1], 0.0f) << "17:00 must still put the sun above the horizon";
    EXPECT_FLOAT_EQ(settings.primarySunColor.r, 1.0f);
    EXPECT_FLOAT_EQ(settings.primarySunColor.g, 1.0f);
    EXPECT_FLOAT_EQ(settings.primarySunColor.b, 1.0f);

    const ColorLinear ground =
        Rendering::EvaluateGroundLevelSunColor(DefaultAtmosphere(), settings.primarySunColor, settings.primarySunDir[1]);
    EXPECT_GT(ground.r, ground.g);
    EXPECT_GT(ground.g, ground.b);
}

// At full night the primary source is the moon: its colour is the colour of the moon's light at unit
// luminance, and its illuminance is in the intensity, the moon's own source, never in the colour.
TEST(SkySunColor, TheNightSourceIsTheMoonsLightColorAtUnitLuminance)
{
    Rendering::SkySettings settings{};
    settings.timeOfDayHours = 0.0f;
    const Rendering::SkySystemConfig config{};
    Rendering::SkySystemState state{};

    Rendering::ComputeSimpleSunMoon(settings, config, Rendering::MakeSolarFrame(Rendering::EarthPathAngles({})), state);
    ASSERT_FLOAT_EQ(state.primaryMoonBlend, 1.0f) << "midnight must be full moon blend";
    constexpr float kMoonSource = 0.004f;
    Rendering::ApplySimpleLightingToSkySettings(state, config, kWhite, kMoonSource, settings);

    EXPECT_NEAR(ColorUtils::LinearRec709Luminance(settings.primarySunColor), 1.0f, 1e-4f);
    EXPECT_FLOAT_EQ(settings.primarySunColor.r, config.moonColor.r);
    EXPECT_FLOAT_EQ(settings.primarySunColor.g, config.moonColor.g);
    EXPECT_FLOAT_EQ(settings.primarySunColor.b, config.moonColor.b);
    EXPECT_EQ(settings.primarySunIntensity, kMoonSource);
    EXPECT_EQ(settings.moonIntensity, kMoonSource);
}

// The color of the moon's light changes its color and not its brightness: above the atmosphere it has
// the luminance of the moon's disc. The bound is the rounding of the written values: the disc's
// color has 4 decimals (up to 5e-5 of luminance), the light's has 6.
TEST(SkySunColor, TheMoonsLightHasTheLuminanceOfTheMoonsDisc)
{
    constexpr float kWrittenValuesRounding = 5.1e-5f;
    // The disc's color at unit luminance (GE_MOON_TINT, Includes/moon_disc.glsl; SkyNightProbeTests draws it).
    constexpr ColorLinear kDiscColor{1.2142f, 0.9614f, 0.7521f};
    const Rendering::SkySystemConfig config{};
    EXPECT_NEAR(ColorUtils::LinearRec709Luminance(config.moonColor), ColorUtils::LinearRec709Luminance(kDiscColor),
                kWrittenValuesRounding);
}

// THE CHAIN, not the function. `DimsAndReddensMonotonicallyAsTheSunDescends` above pins the
// evaluator; it stayed green while the linked light snapped back on from the EAST 18 game-minutes
// after sunset, because the defect was in WHICH elevation the system handed it. This walks the
// production path — time of day -> ComputeSimpleSunMoon -> ApplySimpleLightingToSkySettings ->
// EvaluateBodyGroundColors -> the two mixes — across the sun/moon handoff and asserts what a lit
// surface may see.
//
// The quantity is the DELIVERED light — the luminance of the linked light's colour, the energy blend
// of the two bodies the system writes (MixLinkedLightGroundColor) — not the sky's ground colour
// (MixPrimaryGroundColor) alone, which mixes the bodies by colour and would let a flare in the
// light's own blend through untouched. This mixes the bodies rather than running the system, so it
// pins the chain's inputs; SkyLinkedSun.TheDeliveredLightMatchesItsGoldensAcrossTheDay pins what the
// system writes.
//
// Two properties, both violated by evaluating one extinction at the BLENDED direction (which, with
// the default antipodal moon, flips sign at blend 0.5):
//   * no step may brighten the delivered light by more than half again, except up to the moonlight
//     it is handing over to (a hazy evening extinguishes the sun below the moon first) — a
//     crossfading moon rises gently, it does not flash (the defect stepped ~900x in one 0.05 h tick);
//   * once the sun is 2 degrees under, the source COLOUR may never exceed moonlight's — the sun has
//     set, so nothing may still be tinted as if it had not.
TEST(SkySunColor, TheLinkedLightNeverFlaresBackOnAcrossTheSunsetHandoff)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();
    const Rendering::SkySystemConfig config{};
    const float moonSourceLuminance = ColorUtils::LinearRec709Luminance(config.moonColor);

    float previous = -1.0f;
    float firstLuminance = 0.0f;
    float lastLuminance = 0.0f;
    for (int step = 0; step <= 18; ++step) // 17.90 .. 18.80 in 0.05 h
    {
        const float hour = 17.9f + 0.05f * static_cast<float>(step);

        Rendering::SkySettings settings{};
        settings.timeOfDayHours = hour;
        Rendering::SkySystemState state{};
        Rendering::ComputeSimpleSunMoon(settings, config, Rendering::MakeSolarFrame(Rendering::EarthPathAngles({})), state);
        Rendering::ApplySimpleLightingToSkySettings(state, config, kWhite, settings.primarySunIntensity, settings);

        const Rendering::SkyBodyGroundColors bodies = Rendering::EvaluateBodyGroundColors(atmo, config, state, kWhite);
        const ColorLinear ground = Rendering::MixPrimaryGroundColor(bodies);

        // The colour SkyEnvironmentSystem writes to the linked light, the moon shown.
        const ColorLinear linkedLight =
            Rendering::MixLinkedLightGroundColor(bodies, Rendering::LinkedLightMoonScale(config, true));
        const float delivered = ColorUtils::LinearRec709Luminance(linkedLight);

        // A hazy evening can extinguish the sun below the moonlight before the handover finishes, so
        // the light may rise again, but only to the moon it hands over to, never back towards the sun.
        const float moonLevel =
            ColorUtils::LinearRec709Luminance(bodies.Moon) *
            Rendering::LinkedLightMoonScale(config, true) * bodies.MoonBlend;
        if (previous >= 0.0f)
        {
            EXPECT_LE(delivered, std::max(previous * 1.5f, moonLevel * 1.001f))
                << "hour " << hour << ": the delivered light brightened " << (delivered / previous)
                << "x in one 0.05 h step, above the moonlight it is handing over to";
        }

        const float sunElevationDeg = std::asin(std::clamp(state.sunDirWS[1], -1.0f, 1.0f)) *
                                      180.0f / 3.14159265358979323846f;
        if (sunElevationDeg <= -2.0f)
        {
            EXPECT_LT(ColorUtils::LinearRec709Luminance(ground), moonSourceLuminance * 1.2f)
                << "hour " << hour << ": sun is " << sunElevationDeg
                << " degrees under and the source colour is brighter than moonlight";
        }

        if (step == 0)
            firstLuminance = delivered;
        lastLuminance = delivered;
        previous = delivered;
    }

    // And the window as a whole is a sunset: the delivered light ends far below where it started. The
    // window opens with the sun 1 degree up, already dimmed to 2.5 % of overhead through the default
    // crisp day's haze, and ends at the moonlight 960x below that.
    EXPECT_LT(lastLuminance, firstLuminance / 50.0f);
}

// The primary direction stays on one of the two bodies. An antipodal moon at blend 0.5 makes the
// lerp a zero vector, and the zenith fallback would aim it at the zenith and cause the flare above.
TEST(SkySunColor, TheBlendedPrimaryDirectionNeverCollapsesToTheZenith)
{
    const Rendering::SkySystemConfig config{};
    Rendering::SkySettings settings{};
    Rendering::SkySystemState state{};

    const float sun[3] = {-0.9986f, -0.0523f, 0.0f}; // 3 degrees under, west
    state.sunDirWS[0] = sun[0];
    state.sunDirWS[1] = sun[1];
    state.sunDirWS[2] = sun[2];
    state.moonDirWS[0] = -sun[0];
    state.moonDirWS[1] = -sun[1];
    state.moonDirWS[2] = -sun[2];
    state.primaryMoonBlend = 0.5f;

    Rendering::ApplySimpleLightingToSkySettings(state, config, kWhite, settings.primarySunIntensity, settings);

    const float alignment = std::abs(settings.primarySunDir[0] * sun[0] +
                                     settings.primarySunDir[1] * sun[1] +
                                     settings.primarySunDir[2] * sun[2]);
    EXPECT_GT(alignment, 0.99f) << "primary direction (" << settings.primarySunDir[0] << ", "
                                << settings.primarySunDir[1] << ", " << settings.primarySunDir[2]
                                << ") is on neither body";
}

// Each body is extinguished where IT is. A sun below the horizon contributes nothing even while the
// blend still counts it, and a risen moon contributes its own attenuated colour.
TEST(SkySunColor, EachBodyIsExtinguishedAtItsOwnElevation)
{
    const Rendering::AtmosphereParametersGPU atmo = DefaultAtmosphere();
    const Rendering::SkySystemConfig config{};
    Rendering::SkySystemState state{};
    state.sunDirWS[1] = MuForElevationDegrees(-4.5f);
    state.moonDirWS[1] = MuForElevationDegrees(4.5f);
    state.primaryMoonBlend = 0.5f;

    const ColorLinear ground =
        Rendering::MixPrimaryGroundColor(Rendering::EvaluateBodyGroundColors(atmo, config, state, kWhite));

    const ColorLinear moonOnly = Rendering::EvaluateGroundLevelSunColor(atmo, config.moonColor, state.moonDirWS[1]);

    // Half the moon's own contribution, plus a set sun's ~nothing.
    EXPECT_NEAR(ground.r, 0.5f * moonOnly.r, 0.5f * moonOnly.r + 0.002f);
    EXPECT_NEAR(ground.g, 0.5f * moonOnly.g, 0.5f * moonOnly.g + 0.002f);
    EXPECT_NEAR(ground.b, 0.5f * moonOnly.b, 0.5f * moonOnly.b + 0.002f);
    EXPECT_LT(ColorUtils::LinearRec709Luminance(ground),
              ColorUtils::LinearRec709Luminance(config.moonColor))
        << "a set sun must not out-light the moon it is handing over to";
}

// The CPU mirror is only honest while the shader integrates the same thing. These are the pieces
// the mirror copies; if one moves, the light stops agreeing with the dome above it and nothing
// else in the build notices.
TEST(SkySunColor, TransmittanceShaderStillIntegratesTheMirroredModel)
{
    const std::string shader = LoadShader("sky_transmittance_lut.comp");
    ASSERT_FALSE(shader.empty()) << "sky_transmittance_lut.comp not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(shader.find("const int kSteps = 512;"), std::string::npos)
        << "step count must match kOpticalDepthSteps in AtmosphereTransmittance.cpp";
    EXPECT_NE(shader.find("float sm = (float(i) + 0.5) * ds;"), std::string::npos)
        << "midpoint sampling";
    EXPECT_NE(shader.find("float r2 = r * r + sm * sm + 2.0 * r * mu * sm;"), std::string::npos)
        << "sample radius along the ray";
    EXPECT_NE(shader.find("tau += GE_SkyMediumAt(hSample).extinction * ds;"), std::string::npos)
        << "the optical depth integrates the shared medium's extinction";
    const std::string medium = LoadShader("Includes/sky_atmosphere_ubo.glsl");
    EXPECT_NE(medium.find("m.extinction = m.scatterRayleigh + (uAtmos.betaMie + uAtmos.mieAbsorption) * mieDensity +"),
              std::string::npos)
        << "extinction is Rayleigh + Mie scattering and absorption + ozone, with no tint or floor";
    EXPECT_NE(medium.find("max(0.0, 1.0 - abs(h - uAtmos.ozoneCenterHeight) / uAtmos.ozoneHalfWidth)"),
              std::string::npos)
        << "the ozone tent the mirror copies";
    EXPECT_NE(shader.find("vec3 transmittance = exp(-tau);"), std::string::npos);
    EXPECT_NE(shader.find("GE_SkyTransmittanceLutUvToRMu("), std::string::npos)
        << "the LUT stores only rays that leave the atmosphere; below the horizon the mirror's chord "
           "through the planet and the readers' 0 are the two occlusions";
}

// The sky-view LUT applies the transmittance toward the sun at every march step. That is the OTHER
// half of the pairing: as long as it does, the colour it is handed must be the above-atmosphere
// one.
TEST(SkySunColor, SkyViewLutStillAppliesItsOwnTransmittanceToTheSunColour)
{
    const std::string lut = LoadShader("sky_view_lut.comp");
    ASSERT_FALSE(lut.empty()) << "sky_view_lut.comp not found via GE_RENDERER_REPO_ROOT";
    const std::string march = LoadShader("Includes/sky_view_march.glsl");
    ASSERT_FALSE(march.empty()) << "Includes/sky_view_march.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(lut.find("#include \"Includes/sky_view_march.glsl\""), std::string::npos)
        << "the sky-view LUT must march through the shared include";
    EXPECT_NE(march.find("* transToSrc;"), std::string::npos)
        << "the in-scatter source term must keep applying the transmittance itself";
    EXPECT_NE(lut.find("vec3 sunRadiance = uSky.sunColor * uSky.sunIntensity;"), std::string::npos)
        << "the sun's source enters above the atmosphere";
}

// ---------------------------------------------------------------------------------------------
// The stylistic Sun Tint, through the real system rather than a mirror of its arithmetic.
//
// The tests above pin the evaluator and the shader contract; none of them would notice if
// SkyEnvironmentSystem stopped applying the tint, or applied it twice on one path. These run
// SkyEnvironmentSystem::Update against a real World and RenderServices and read the values
// production actually consumes: the source above the atmosphere (the sky-view LUT's in-scatter,
// the sun disc and the IBL capture each take this one verbatim), the ground-level colour, the
// linked directional light, and the fog sun.
//
// A tint on ONE channel is what makes "exactly once" falsifiable. A second application squares the
// factor, so 2x would read 4x, and a missing one reads 1x — neither can hide inside a tolerance
// the way a uniform scale can.
// ---------------------------------------------------------------------------------------------

namespace
{

// A fog sun fallback that the sky branch replaces: straight down, white, unit intensity.
const Engine::Renderer::ResolvedFogSun kFallbackFogSun{
    Mathematics::Vector3(0.0f, -1.0f, 0.0f), ColorLinear(1.0f, 1.0f, 1.0f), /*Intensity=*/1.0f};

// The consumers a source-side tint must reach, read from the production objects after an Update.
struct SunColourFanout
{
    float SourceAboveAtmosphere[3];
    float GroundColour[3];
    float LinkedLightColour[3];
    float FogSunColour[3];
};

struct SkyTintHarness
{
    ECS::World World;
    Engine::Renderer::RenderServices Services;
    Engine::Renderer::SkyEnvironmentSystem System{&Services};
    ECS::EntityHandle SkyEntity;
    ECS::EntityHandle LightEntity;

    SkyTintHarness()
    {
        LightEntity = World.CreateEntity();
        Components::Light light{};
        light.Type = Components::LightType::Directional;
        light.Intensity = 100000.0f;
        World.AddComponentImmediate(LightEntity, light);
        World.AddComponentImmediate(LightEntity, Components::Transform{});

        SkyEntity = World.CreateEntity();
        Components::SkyEnvironment sky{};
        sky.TimeOfDayHours = 17.0f; // sun ~15 degrees up: warm, and far from the moon handoff
        sky.SunLight = LightEntity;
        sky.TimeOfDayDrivesSunLight = true;
        World.AddComponentImmediate(SkyEntity, sky);
    }

    void SetTimeOfDay(float hours)
    {
        auto* sky = World.GetComponent<Components::SkyEnvironment>(SkyEntity);
        ASSERT_NE(sky, nullptr);
        Components::SkyEnvironment updated = *sky;
        updated.TimeOfDayHours = hours;
        World.AddComponentImmediate(SkyEntity, updated);
    }

    void SetTint(float r, float g, float b)
    {
        auto* sky = World.GetComponent<Components::SkyEnvironment>(SkyEntity);
        ASSERT_NE(sky, nullptr);
        Components::SkyEnvironment updated = *sky;
        Components::SkyVec3DayKeysSetUniform(updated.SunTintKeys, r, g, b);
        World.AddComponentImmediate(SkyEntity, updated);
    }

    // One production tick, then read every consumer.
    SunColourFanout Run()
    {
        System.Update(World, 0.0f);

        auto* feature = Services.GetFeature<Engine::Renderer::SkyRenderFeature>();
        EXPECT_NE(feature, nullptr);
        EXPECT_TRUE(feature->HasActiveSettings());
        const Rendering::SkySettings& settings = feature->GetSettings();

        SunColourFanout out{};
        out.SourceAboveAtmosphere[0] = settings.primarySunColor.r;
        out.SourceAboveAtmosphere[1] = settings.primarySunColor.g;
        out.SourceAboveAtmosphere[2] = settings.primarySunColor.b;
        out.GroundColour[0] = settings.primarySunGroundColor.r;
        out.GroundColour[1] = settings.primarySunGroundColor.g;
        out.GroundColour[2] = settings.primarySunGroundColor.b;

        const auto* light = World.GetComponent<Components::Light>(LightEntity);
        EXPECT_NE(light, nullptr);
        float lightIntensity = 0.0f;
        Components::ResolveLightColorIntensity(*light, out.LinkedLightColour, lightIntensity);

        // No view is registered on a headless RenderServices, so the fog takes its documented
        // sky-anchored fallback — the branch that reads primarySunGroundColor. The tracked-light
        // branch copies the same light LinkedLightColour already asserts on.
        const Engine::Renderer::ResolvedFogSun fog = Engine::Renderer::ResolveFogSunLighting(
            Services, ::GameEngine::Rendering::ViewId{}, /*trackDirectionalLight=*/true,
            /*sunIntensityScale=*/1.0f, kFallbackFogSun);
        out.FogSunColour[0] = fog.Color.r;
        out.FogSunColour[1] = fog.Color.g;
        out.FogSunColour[2] = fog.Color.b;
        return out;
    }
};

float RelTolerance(float expected)
{
    return std::max(std::abs(expected) * 1e-5f, 1e-7f);
}

} // namespace

// The default tint is white at every key, so a scene that never touches it renders exactly the
// physical sky. If this fails, the lever is not free and every existing scene moved.
TEST(SkySunColor, TheDefaultSunTintIsIdentity)
{
    Components::SkyEnvironment defaults{};
    const float* keys[4] = {defaults.SunTintKeys.Midnight, defaults.SunTintKeys.Dawn,
                            defaults.SunTintKeys.Midday, defaults.SunTintKeys.Sunset};
    for (const float* key : keys)
        for (int c = 0; c < 3; ++c)
            EXPECT_FLOAT_EQ(key[c], 1.0f);
}

// EXACTLY ONCE, on every consumer at the same time. Doubling one channel of the source must double
// that channel of the sky's source term, of the ground colour, of the linked light and of the fog
// sun — and must leave the other two channels alone.
TEST(SkySunColor, AStylisticSunTintReachesEveryConsumerExactlyOnce)
{
    SkyTintHarness harness;
    const SunColourFanout physical = harness.Run();

    ASSERT_GT(physical.GroundColour[0], 0.0f) << "17:00 must deliver a lit sun to scale";
    for (int c = 0; c < 3; ++c)
        EXPECT_FLOAT_EQ(physical.SourceAboveAtmosphere[c], 1.0f)
            << "the untinted daytime source is white above the atmosphere, channel " << c;

    constexpr float kRedGain = 2.0f;
    harness.SetTint(kRedGain, 1.0f, 1.0f);
    const SunColourFanout tinted = harness.Run();

    const float expected[3] = {kRedGain, 1.0f, 1.0f};
    for (int c = 0; c < 3; ++c)
    {
        const float wantSource = physical.SourceAboveAtmosphere[c] * expected[c];
        const float wantGround = physical.GroundColour[c] * expected[c];
        const float wantLight = physical.LinkedLightColour[c] * expected[c];
        const float wantFog = physical.FogSunColour[c] * expected[c];
        EXPECT_NEAR(tinted.SourceAboveAtmosphere[c], wantSource, RelTolerance(wantSource))
            << "sky in-scatter / disc / IBL source, channel " << c;
        EXPECT_NEAR(tinted.GroundColour[c], wantGround, RelTolerance(wantGround))
            << "ground-level colour, channel " << c;
        EXPECT_NEAR(tinted.LinkedLightColour[c], wantLight, RelTolerance(wantLight))
            << "linked directional light, channel " << c;
        EXPECT_NEAR(tinted.FogSunColour[c], wantFog, RelTolerance(wantFog))
            << "fog sun, channel " << c;
    }

    // The fog sun and the light must be the SAME colour, not merely proportional: both take
    // primarySunGroundColor, so a divergence would mean one picked up an extra factor on the way.
    for (int c = 0; c < 3; ++c)
        EXPECT_NEAR(tinted.FogSunColour[c], tinted.LinkedLightColour[c],
                    RelTolerance(tinted.LinkedLightColour[c]));
}

// The IBL leg, as a source contract — the same way this file pins the shader side, and for the same
// reason: SkyEnvironmentSource::InputDigest and HasActiveSky need an initialized GPU sky, which a
// headless RenderServices has no way to provide, so the behaviour is pinned where it is decided.
//
// Two links carry the tint into ambient and reflections, and both are one line of this file:
//   * the capture's UBO takes primarySunColor VERBATIM, so the value the test above proved is
//     exactly 2x is the value the bake scatters (every convolve downstream is a weighted sum with
//     colour-independent weights);
//   * InputDigest MIXES primarySunColor, so authoring the tint dirties the bake. Without that, the
//     value would be right and the cube would still hold the untinted sky until something else
//     happened to dirty it — ambient silently a sky behind.
TEST(SkySunColor, TheIblCaptureTakesTheSourceColourAndRebakesWhenItChanges)
{
    const std::string source = LoadEngineSource("Engine/Rendering/SkyEnvironmentSource.cpp");
    ASSERT_FALSE(source.empty())
        << "SkyEnvironmentSource.cpp not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(source.find("ubo.sunColor[0] = s.primarySunColor.r"), std::string::npos)
        << "the capture must bake the above-atmosphere source colour verbatim";
    EXPECT_NE(source.find("mix(&s.primarySunColor, sizeof(s.primarySunColor))"), std::string::npos)
        << "InputDigest must hash primarySunColor, or authoring the tint never rebakes the IBL";
}

// The tint is the SUN's, and at full night there is no sun. The moon owns the sky and its light's
// colour is SkySystemConfig::moonColor with nothing applied to it. An authored night key must
// therefore change nothing at all.
//
// This is the assertion that fails if the tint is ever folded back into the blended source: at
// midnight the blend is fully moon, so a (1, 0.5, 0.5) tint would halve green and blue everywhere.
TEST(SkySunColor, AtFullNightTheTintDoesNothingBecauseTheMoonIsNotTheSun)
{
    SkyTintHarness harness;
    harness.SetTimeOfDay(0.0f);
    const SunColourFanout untinted = harness.Run();

    harness.SetTint(1.0f, 0.5f, 0.5f);
    const SunColourFanout tinted = harness.Run();

    for (int c = 0; c < 3; ++c)
    {
        EXPECT_NEAR(tinted.SourceAboveAtmosphere[c], untinted.SourceAboveAtmosphere[c],
                    RelTolerance(untinted.SourceAboveAtmosphere[c]))
            << "the sky's night source must be the moon's own colour, channel " << c;
        EXPECT_NEAR(tinted.GroundColour[c], untinted.GroundColour[c],
                    RelTolerance(untinted.GroundColour[c]))
            << "moonlight on the ground must be untinted, channel " << c;
        EXPECT_NEAR(tinted.LinkedLightColour[c], untinted.LinkedLightColour[c],
                    RelTolerance(untinted.LinkedLightColour[c]))
            << "the linked light at night must be untinted, channel " << c;
    }

    // And the reading is meaningful: midnight really is full moon blend, so this is not a green
    // light bought by testing an hour where the tint happened to be white anyway.
    Rendering::SkySettings probe{};
    probe.timeOfDayHours = 0.0f;
    const Rendering::SkySystemConfig config{};
    Rendering::SkySystemState state{};
    Rendering::ComputeSimpleSunMoon(probe, config, Rendering::MakeSolarFrame(Rendering::EarthPathAngles({})), state);
    ASSERT_FLOAT_EQ(state.primaryMoonBlend, 1.0f);
}

// The tint is a SOURCE term, so the atmosphere still gets to redden it. A tinted run must keep the
// same extinction ratio the untinted run had — if a consumer applied the tint after extinction, or
// the extinction were re-derived from the tinted colour, this ratio would move.
TEST(SkySunColor, TheTintChangesTheSourceAndLeavesTheTransportPhysical)
{
    SkyTintHarness harness;
    const SunColourFanout physical = harness.Run();
    harness.SetTint(1.0f, 0.62f, 0.35f); // the orange evening key from the look call
    const SunColourFanout tinted = harness.Run();

    for (int c = 0; c < 3; ++c)
    {
        const float physicalExtinction =
            physical.GroundColour[c] / physical.SourceAboveAtmosphere[c];
        const float tintedExtinction = tinted.GroundColour[c] / tinted.SourceAboveAtmosphere[c];
        EXPECT_NEAR(tintedExtinction, physicalExtinction, RelTolerance(physicalExtinction))
            << "the atmosphere's transmittance must not depend on the tint, channel " << c;
    }
}



// The fog sun and the ambient gradient tint at 17:00, recorded on Windows. The relative tolerance
// holds the math library differences of other platforms; each color has three different channels,
// so a swapped or dropped channel fails.
TEST(SkySunColor, TheFogSunAndTheAmbientTintMatchTheRecordedValues)
{
    constexpr float kRelativeTolerance = 1e-4f;
    SkyTintHarness harness;
    {
        Components::SkyEnvironment updated = *harness.World.GetComponent<Components::SkyEnvironment>(harness.SkyEntity);
        updated.AmbientTintSky = ColorLinear(0.9f, 0.8f, 0.7f);
        updated.AmbientTintEquator = ColorLinear(0.6f, 0.5f, 0.4f);
        updated.AmbientTintGround = ColorLinear(0.3f, 0.2f, 0.1f);
        harness.World.AddComponentImmediate(harness.SkyEntity, updated);
    }
    harness.Run();

    const Engine::Renderer::ResolvedFogSun fog = Engine::Renderer::ResolveFogSunLighting(
        harness.Services, ::GameEngine::Rendering::ViewId{}, /*trackDirectionalLight=*/true,
        /*sunIntensityScale=*/1.0f, kFallbackFogSun);
    const ColorLinear expectedColor(0.614097f, 0.466805756f, 0.252171367f);
    const Mathematics::Vector3 expectedDirection(-0.965925813f, 0.198266953f, -0.166365743f);
    constexpr float kExpectedIntensity = 12098.748f;
    EXPECT_NEAR(fog.Color.r, expectedColor.r, std::abs(expectedColor.r) * kRelativeTolerance);
    EXPECT_NEAR(fog.Color.g, expectedColor.g, std::abs(expectedColor.g) * kRelativeTolerance);
    EXPECT_NEAR(fog.Color.b, expectedColor.b, std::abs(expectedColor.b) * kRelativeTolerance);
    EXPECT_NEAR(fog.Direction.x, expectedDirection.x, std::abs(expectedDirection.x) * kRelativeTolerance);
    EXPECT_NEAR(fog.Direction.y, expectedDirection.y, std::abs(expectedDirection.y) * kRelativeTolerance);
    EXPECT_NEAR(fog.Direction.z, expectedDirection.z, std::abs(expectedDirection.z) * kRelativeTolerance);
    EXPECT_NEAR(fog.Intensity, kExpectedIntensity, kExpectedIntensity * kRelativeTolerance);

    const Engine::Renderer::EnvironmentAmbientGradientTint tint =
        Engine::Renderer::SkyEnvironmentSource(harness.Services).AmbientGradientTint();
    EXPECT_EQ(tint.Sky, ColorLinear(0.9f, 0.8f, 0.7f));
    EXPECT_EQ(tint.Equator, ColorLinear(0.6f, 0.5f, 0.4f));
    EXPECT_EQ(tint.Ground, ColorLinear(0.3f, 0.2f, 0.1f));
}

// A hazier aerosol increases optical depth along a low sun's slant path: at 17:00 the ground sun
// color (and the linked light and fog sun that read it) dims and reddens monotonically from
// Pristine through CrispDay, TypicalDay, and Hazy, while CrispDay matches the default atmosphere.
TEST(SkySunColor, AHazierAerosolReddensAndDimsLowSunGroundColor)
{
    const std::array<Rendering::SkyAerosolPreset, 4> presets = {
        Rendering::SkyAerosolPreset::Pristine,
        Rendering::SkyAerosolPreset::CrispDay,
        Rendering::SkyAerosolPreset::TypicalDay,
        Rendering::SkyAerosolPreset::Hazy,
    };

    float previousLum = 1e9f;
    float previousRedOverBlue = 0.0f;
    for (const Rendering::SkyAerosolPreset preset : presets)
    {
        SkyTintHarness harness;
        {
            Components::SkyEnvironment updated =
                *harness.World.GetComponent<Components::SkyEnvironment>(harness.SkyEntity);
            updated.AerosolPreset = preset;
            harness.World.AddComponentImmediate(harness.SkyEntity, updated);
        }
        const SunColourFanout out = harness.Run();
        const float lum =
            ColorUtils::LinearRec709Luminance(ColorLinear(out.GroundColour[0], out.GroundColour[1], out.GroundColour[2]));
        ASSERT_GT(out.GroundColour[2], 0.0f);
        const float redOverBlue = out.GroundColour[0] / out.GroundColour[2];

        for (int c = 0; c < 3; ++c)
        {
            EXPECT_NEAR(out.LinkedLightColour[c], out.GroundColour[c], RelTolerance(out.GroundColour[c]));
            EXPECT_NEAR(out.FogSunColour[c], out.GroundColour[c], RelTolerance(out.GroundColour[c]));
        }
        if (preset != Rendering::SkyAerosolPreset::Pristine)
        {
            EXPECT_LT(lum, previousLum) << Rendering::SkyAerosolPresetName(preset);
            EXPECT_GT(redOverBlue, previousRedOverBlue) << Rendering::SkyAerosolPresetName(preset);
        }
        previousLum = lum;
        previousRedOverBlue = redOverBlue;
    }

    // Even at zenith (overhead), haze dims and warms the direct sun beam relative to CrispDay,
    // while Pristine transmits slightly more light than CrispDay.
    float prevZenithLum = 1e9f;
    float prevZenithRedOverBlue = 0.0f;
    for (const Rendering::SkyAerosolPreset preset : presets)
    {
        const Rendering::AtmosphereParametersGPU atmo =
            Rendering::ScatteringAtmosphere(Rendering::ResolveSkyAerosol(preset, 0.0f));
        const ColorLinear overhead = Rendering::EvaluateGroundLevelSunColor(atmo, kWhite, 1.0f);
        const float lum = ColorUtils::LinearRec709Luminance(overhead);
        const float redOverBlue = overhead.r / std::max(overhead.b, 1e-6f);
        if (preset == Rendering::SkyAerosolPreset::CrispDay)
        {
            EXPECT_FLOAT_EQ(overhead.r, 1.0f);
            EXPECT_FLOAT_EQ(overhead.g, 1.0f);
            EXPECT_FLOAT_EQ(overhead.b, 1.0f);
        }
        else if (preset == Rendering::SkyAerosolPreset::Pristine)
        {
            EXPECT_GT(lum, 1.045f);
            EXPECT_LT(lum, 1.07f);
        }
        else if (preset == Rendering::SkyAerosolPreset::Hazy)
        {
            EXPECT_GT(lum, 0.76f);
            EXPECT_LT(lum, 0.82f);
            EXPECT_GT(overhead.r, overhead.g);
            EXPECT_GT(overhead.g, overhead.b);
        }
        if (preset != Rendering::SkyAerosolPreset::Pristine)
        {
            EXPECT_LT(lum, prevZenithLum) << Rendering::SkyAerosolPresetName(preset);
            EXPECT_GT(redOverBlue, prevZenithRedOverBlue) << Rendering::SkyAerosolPresetName(preset);
        }
        prevZenithLum = lum;
        prevZenithRedOverBlue = redOverBlue;
    }
}
