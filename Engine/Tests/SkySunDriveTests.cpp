// What a sky drives into its sun light: the Intensity and the color as a hue from the lux curve, the moonlight, the
// brightness reference, the fields handed back, the seed of a first switch, the drive with no render services, and the
// sky's place in the schedule. All but the seed and schedule tests run SkyEnvironmentSystem::Update on a real World.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "Components/Hierarchy.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunDrive.h"
#include "Components/Rendering/SkySunIlluminance.h"
#include "Components/Rendering/SkySunPath.h"
#include "Components/Rendering/Skybox.h"
#include "ECS/Entity.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "ECSModules/Rendering/Systems/ValueCurveSystem.h"
#include "Rendering/Sky/AtmosphereTransmittance.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/SolarPath.h"
#include "SkySunAnchorHarness.h"
#include "Types/ColorUtils.h"

using namespace GameEngine;

namespace
{
namespace SunDrive = Components::SkySunDrive;
namespace SunIlluminance = Components::SkySunIlluminance;

constexpr float kShippedSunLux = 100000.0f;

// A sky linked to one directional light, driving it from its curve.
struct CurveRig
{
    SkySunAnchorHarness Rig;
    ECS::EntityHandle Sun;

    explicit CurveRig(float lux, Components::LightUnit unit = Components::LightUnit::Lux,
                      Components::SkySunIlluminanceSource source = Components::SkySunIlluminanceSource::Curve)
    {
        Sun = Rig.AddDirectional(lux, unit);
        Components::SkyEnvironment sky{};
        sky.SunLight = Sun;
        sky.SunIlluminanceSource = source;
        Rig.SetSky(sky);
    }

    template <typename Edit> void EditSky(Edit edit)
    {
        Components::SkyEnvironment sky = Rig.Sky();
        edit(sky);
        Rig.SetSky(sky);
    }

    void SetHours(float hours)
    {
        EditSky([hours](Components::SkyEnvironment& sky) { sky.TimeOfDayHours = hours; });
    }

    void Tick() { Rig.System.Update(Rig.World, 0.0f); }

    Components::Light Light() const { return *Rig.World.GetComponent<Components::Light>(Sun); }

    void Author(const Components::Light& light) { Rig.World.AddComponentImmediate(Sun, light); }

    const Rendering::SkySettings& Settings() const
    {
        return Rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>()->GetSettings();
    }
};

void ConfigureEquatorCurveRig(CurveRig& rig, Rendering::SkyAerosolPreset preset)
{
    rig.EditSky([preset](Components::SkyEnvironment& sky) {
        sky.Latitude = 0.0f;
        sky.DayOfYear = Rendering::kMarchEquinoxDay;
        sky.AerosolPreset = preset;
        sky.SunIlluminanceCurve = SunDrive::DefaultSunIlluminanceCurve();
    });
}

// A curve no seed made: one value all day.
Math::Curve FlatCurve(float lux)
{
    Math::Curve curve{};
    curve.TryInsert(Math::CurveKey{0.0f, lux});
    curve.TryInsert(Math::CurveKey{12.0f, lux});
    return curve;
}

float GroundLuminance(const ColorLinear& source, float upDot)
{
    return ColorUtils::LinearRec709Luminance(
        Rendering::EvaluateGroundLevelSunColor(Rendering::ScatteringAtmosphere(Rendering::SkyAerosol::CrispDay()), source, upDot));
}

// The wave of the execution plan the system named `systemName` runs in, or -1 when it is not in the plan.
int WaveOfName(const ECS::SystemManager& manager, const std::string& systemName)
{
    const ECS::SystemExecutionPlan& plan = manager.GetExecutionPlan();
    for (size_t w = 0; w < plan.Waves.size(); ++w)
        for (const size_t index : plan.Waves[w].SystemIndices)
        {
            const char* name = manager.GetSequentialSystemName(index);
            if (name && name == systemName)
                return static_cast<int>(w);
        }
    return -1;
}

int WaveOf(const ECS::SystemManager& manager, const ECS::ISystem* system)
{
    return system ? WaveOfName(manager, system->GetName()) : -1;
}

// A system that does nothing: a link in a dependency chain the schedule test builds.
class ScheduleProbeSystem : public ECS::ISystem
{
  public:
    const char* GetName() const override { return "ScheduleProbe"; }
    void Update(ECS::World&, float) override {}
};

// Deeper than the production schedule's waves up to the transform hierarchy.
constexpr int kDeepChainLength = 16;

uint64_t LightAndTransformVersions(const ECS::World& world, ECS::EntityHandle light)
{
    return world.GetEntityColumnVersion(light, ECS::GetComponentTypeId<Components::Light>()) +
           world.GetEntityColumnVersion(light, ECS::GetComponentTypeId<Components::Transform>());
}
} // namespace

// While the sun is up (no handover), a Lux light's Intensity is the curve's value exactly: a lux value
// is not sent through the unitless scale and back, which is not exact for about one value in eight. A
// light authored in another unit delivers the same lux. The colour is a hue: unit luminance, with or
// without a colour temperature, and the chromaticity of the sun's ground colour.
TEST(SkySunDrive, TheCurveSetsTheIntensityInTheLightsUnitAndTheColourIsHueOnly)
{
    CurveRig lux(kShippedSunLux);
    CurveRig unitless(kShippedSunLux / Components::kReferenceWhiteNits, Components::LightUnit::Unitless);
    for (CurveRig* rig : {&lux, &unitless})
        rig->EditSky([](Components::SkyEnvironment& sky) {
            sky.SunIlluminanceCurve = SunDrive::PhysicalSeedCurve(sky, 61803.4f);
        });

    int checked = 0;
    for (float hours = 6.5f; hours <= 17.5f; hours += 7.0f / 60.0f)
    {
        lux.SetHours(hours);
        unitless.SetHours(hours);
        lux.Tick();
        unitless.Tick();
        const float curveLux = SunDrive::CurveIlluminanceLux(lux.Rig.Sky().SunIlluminanceCurve, hours);
        ASSERT_EQ(lux.Settings().scatteringSunDir[1] >= Rendering::SunOnlyUpDot(Rendering::SkySystemConfig{}), true)
            << "hour " << hours << " is in the handover; move the window";
        EXPECT_EQ(lux.Light().Intensity, curveLux) << "hour " << hours;
        const float unitlessLux = SunIlluminance::LuxFromLightIntensity(unitless.Light().Intensity,
                                                                        Components::LightUnit::Unitless);
        EXPECT_LE(std::abs(unitlessLux - curveLux), curveLux * std::numeric_limits<float>::epsilon())
            << "hour " << hours;

        const Components::Light light = lux.Light();
        EXPECT_NEAR(ColorUtils::LinearRec709Luminance({light.Color[0], light.Color[1], light.Color[2]}), 1.0f, 1e-6f) << "hour " << hours;
        const ColorLinear ground = Rendering::EvaluateGroundLevelSunColor(
            Rendering::ScatteringAtmosphere(Rendering::SkyAerosol::CrispDay()), ColorLinear(1.0f, 1.0f, 1.0f), lux.Settings().scatteringSunDir[1]);
        const float groundLuminance = ColorUtils::LinearRec709Luminance(ground);
        EXPECT_NEAR(light.Color[0], ground.r / groundLuminance, 1e-5f) << "hour " << hours;
        EXPECT_NEAR(light.Color[1], ground.g / groundLuminance, 1e-5f) << "hour " << hours;
        EXPECT_NEAR(light.Color[2], ground.b / groundLuminance, 1e-5f) << "hour " << hours;
        ++checked;
    }
    EXPECT_GT(checked, 90);

    // With a colour temperature the sky divides it out, so the colour the light resolves to is still
    // a hue at unit luminance.
    Components::Light warm = lux.Light();
    warm.UseColorTemperature = true;
    warm.ColorTemperature = 3200.0f;
    lux.Author(warm);
    lux.SetHours(15.0f);
    lux.Tick();
    float resolved[3];
    float unitlessIntensity = 0.0f;
    Components::ResolveLightColorIntensity(lux.Light(), resolved, unitlessIntensity);
    EXPECT_NEAR(ColorUtils::LinearRec709Luminance({resolved[0], resolved[1], resolved[2]}), 1.0f, 1e-6f);
}

// Below the twilight floor the light is the moon's: whatever the curve reads at midnight, the light
// delivers the moonlight at the moon's elevation.
TEST(SkySunDrive, AtNightTheMoonlightOwnsTheLight)
{
    CurveRig rig(kShippedSunLux);
    rig.EditSky([](Components::SkyEnvironment& sky) { sky.SunIlluminanceCurve = FlatCurve(50000.0f); });
    rig.SetHours(0.0f);
    rig.Tick();
    const float moonlight = SunDrive::MoonlightLux(rig.Rig.Sky(), rig.Settings().moonDirWS[1]);
    ASSERT_GT(moonlight, 0.01f);
    EXPECT_NEAR(SunIlluminance::DeliveredLux(rig.Light()), moonlight, moonlight * 1e-4f);
}

// The sky's own sun follows the curve at the current hour (a clear sun scaled by the curve over the
// physical model, held at the ends of the sun-only hours), never the Intensity the curve wrote.
// A curve reshaped at one hour moves the sky only there: with only the noon key dragged down, the
// afternoon's sky keeps the clear sun its unchanged keys give, so the dome matches the light the curve
// writes at 16:00 instead of the dimmed noon.
TEST(SkySunDrive, TheSkyFollowsTheCurveAtTheCurrentHour)
{
    CurveRig rig(kShippedSunLux);
    rig.EditSky([](Components::SkyEnvironment& sky) {
        sky.SunIlluminanceCurve = SunDrive::DefaultSunIlluminanceCurve();
        for (uint8_t k = 0; k < sky.SunIlluminanceCurve.KeyCount; ++k)
            if (sky.SunIlluminanceCurve.Keys[k].Time == 12.0f)
                sky.SunIlluminanceCurve.Keys[k].Value = 11775.0f;
    });
    rig.SetHours(16.0f);
    rig.Tick();
    const float atSixteen = rig.Settings().primarySunIntensity;

    CurveRig seeded(kShippedSunLux);
    seeded.EditSky([](Components::SkyEnvironment& sky) { sky.SunIlluminanceCurve = SunDrive::DefaultSunIlluminanceCurve(); });
    seeded.SetHours(16.0f);
    seeded.Tick();
    const float seededAtSixteen = seeded.Settings().primarySunIntensity;
    ASSERT_GT(seededAtSixteen, 0.0f);
    EXPECT_NEAR(atSixteen, seededAtSixteen, seededAtSixteen * 0.02f)
        << "the sky at 16:00 follows the noon key instead of the curve at 16:00";

    // At noon itself the sky follows the dragged key.
    rig.SetHours(12.0f);
    rig.Tick();
    EXPECT_NEAR(rig.Settings().primarySunIntensity / seededAtSixteen, 11775.0f / kShippedSunLux, 0.02f);
}

TEST(SkySunDrive, TheSkyFollowsTheCurvesNoon)
{
    CurveRig rig(kShippedSunLux);
    rig.EditSky([](Components::SkyEnvironment& sky) {
        sky.Latitude = 51.5f;
        sky.DayOfYear = 355;
        sky.SunIlluminanceCurve = SunDrive::PhysicalSeedCurve(sky, 40000.0f);
    });
    const float reference = SunDrive::NoonReferenceLux(rig.Rig.Sky());
    for (const float hours : {12.0f, 13.5f, 15.0f, 16.0f, 17.0f, 18.0f, 19.0f})
    {
        rig.SetHours(hours);
        rig.Tick();
        if (rig.Settings().scatteringSunDir[1] < 0.0f)
            continue;
        // primarySunIntensity is the sky's day source while the moon has not taken over.
        const float expected = Components::LightIntensityToUnitless(SunDrive::SkySourceLux(rig.Rig.Sky(), hours),
                                                                    Components::LightUnit::Lux) *
                               Rendering::SkySourceIlluminanceScale();
        if (hours < 15.5f)
        {
            EXPECT_EQ(rig.Settings().primarySunIntensity, expected) << "hour " << hours;
        }
    }
    // At noon the sky's source is the noon reference.
    EXPECT_NEAR(SunDrive::SkySourceLux(rig.Rig.Sky(), 12.0f), reference, reference * 1e-4f);

    // The sky's sun at noon delivers the curve's noon: the reference times the noon extinction.
    const Components::SkyEnvironment sky = rig.Rig.Sky();
    const float noonElevation = Rendering::SolarNoonElevationDegrees(Components::SkySunPath::PathAngles(sky));
    const float noonDelivered =
        reference * GroundLuminance(ColorLinear(1.0f, 1.0f, 1.0f), std::sin(noonElevation * 0.01745329252f));
    const float curveNoon = SunDrive::CurveIlluminanceLux(sky.SunIlluminanceCurve, 12.0f);
    EXPECT_NEAR(noonDelivered, curveNoon, curveNoon * 1e-5f);

    // Continuous across the 1.15-degree floor: on 21 December the noon sun crosses it near 65.4 N.
    // A low sun's extinction is steep through haze: near the floor, 0.022 stops per 0.01 degree of
    // latitude through the default crisp day's and 0.054 through a typical day's (optical depth 0.15),
    // against a jump of whole stops if the floor broke continuity.
    Components::SkyEnvironment polar = sky;
    polar.SunIlluminanceCurve = FlatCurve(10000.0f);
    float previous = 0.0f;
    for (float latitude = 64.9f; latitude <= 66.0f; latitude += 0.01f)
    {
        polar.Latitude = latitude;
        const float r = SunDrive::NoonReferenceLux(polar);
        if (previous > 0.0f)
        {
            EXPECT_LT(std::abs(std::log2(r / previous)), 0.08f) << "latitude " << latitude;
        }
        previous = r;
    }
}

namespace
{
struct Ending
{
    const char* How;
    void (*Apply)(CurveRig& rig);
    bool EndsColour; // false: the colour stays the sky's, as it is while the light holds the illuminance
};

// Start the drive at dusk on a fresh system, which never saw it start (as when a scene opens with it
// running), so every ending hands the Intensity back as the noon reference.
void RunCurveDriveAtDusk(CurveRig& rig)
{
    rig.SetHours(18.5f);
    rig.Tick();
}
} // namespace

// Every way a drive ends hands each field it wrote back: the colour to white, the Intensity to the
// noon reference (no authored value was recorded here). Switching back to the light ends only the
// Intensity, because the colour then carries the night; unchecking the colour ends only the colour.
TEST(SkySunDrive, EachDriveThatEndsHandsItsFieldBack)
{
    const Ending endings[] = {
        {"source switched back to the light",
         [](CurveRig& rig) {
             rig.EditSky([](Components::SkyEnvironment& sky) {
                 sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Light;
             });
         },
         false},
        {"link cleared", [](CurveRig& rig) { rig.EditSky([](Components::SkyEnvironment& sky) { sky.SunLight = {}; }); },
         true},
        {"sky disabled",
         [](CurveRig& rig) {
             ECS::Entity(&rig.Rig.World, rig.Rig.SkyEntity).SetEnabled<Components::SkyEnvironment>(false);
         },
         true},
        {"sky entity deleted", [](CurveRig& rig) { rig.Rig.World.DestroyEntityImmediate(rig.Rig.SkyEntity); }, true},
        {"HDRI skybox added",
         [](CurveRig& rig) {
             Components::Skybox box{};
             box.HDRIAssetGuid[0] = 'x';
             rig.Rig.World.AddComponentImmediate(rig.Rig.World.CreateEntity(), box);
         },
         true},
    };
    for (const Ending& ending : endings)
    {
        CurveRig rig(kShippedSunLux);
        RunCurveDriveAtDusk(rig);
        const float reference = SunDrive::NoonReferenceLux(rig.Rig.Sky());
        ASSERT_LT(rig.Light().Intensity, reference * 0.01f) << ending.How << ": dusk must dim the driven light";
        ending.Apply(rig);
        rig.Tick();
        for (int c = 0; c < 3; ++c)
            EXPECT_EQ(rig.Light().Color[c] == 1.0f, ending.EndsColour) << ending.How << ", channel " << c;
        EXPECT_EQ(rig.Light().Intensity, reference) << ending.How;
    }

    // Back on the light at noon the light delivers what the curve delivered there.
    {
        CurveRig rig(kShippedSunLux);
        RunCurveDriveAtDusk(rig);
        rig.SetHours(12.0f);
        rig.Tick();
        const float curveNoon = SunIlluminance::DeliveredLux(rig.Light());
        rig.EditSky([](Components::SkyEnvironment& sky) {
            sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Light;
        });
        rig.Tick();
        rig.Tick();
        EXPECT_NEAR(SunIlluminance::DeliveredLux(rig.Light()), curveNoon, curveNoon * 1e-5f);
    }

    // Unchecking the colour ends the colour drive and keeps the curve's Intensity.
    {
        CurveRig rig(kShippedSunLux);
        RunCurveDriveAtDusk(rig);
        const float intensity = rig.Light().Intensity;
        rig.EditSky([](Components::SkyEnvironment& sky) { sky.DriveSunColor = false; });
        rig.Tick();
        for (int c = 0; c < 3; ++c)
            EXPECT_EQ(rig.Light().Color[c], 1.0f) << "colour unchecked, channel " << c;
        EXPECT_EQ(rig.Light().Intensity, intensity) << "colour unchecked";
    }
}

// A value the author put on the light after the sky wrote it is the author's: ending the drive
// leaves it.
TEST(SkySunDrive, AnAuthorsValueIsNeverOverwrittenOnRelease)
{
    CurveRig rig(kShippedSunLux);
    RunCurveDriveAtDusk(rig);
    Components::Light authored = rig.Light();
    authored.Intensity = 777.0f;
    authored.Color[0] = 0.5f;
    rig.Author(authored);
    rig.EditSky([](Components::SkyEnvironment& sky) { sky.SunLight = {}; });
    rig.Tick();
    EXPECT_EQ(rig.Light().Intensity, 777.0f);
    EXPECT_EQ(rig.Light().Color[0], 0.5f);
}

// At a time of day that does not move, nothing about the light changes after the drive has settled,
// so the drive takes no write on it: an idle editor frame stamps nothing.
TEST(SkySunDrive, AStaticTimeStampsNothing)
{
    CurveRig rig(kShippedSunLux);
    rig.SetHours(16.25f);
    rig.Tick();
    rig.Tick();
    const uint64_t before = LightAndTransformVersions(rig.Rig.World, rig.Sun);
    rig.Tick();
    EXPECT_EQ(LightAndTransformVersions(rig.Rig.World, rig.Sun), before);
}

// The angle, in radians, between the sky's sun and the direction the rig's light shines from.
float AngleToSkySun(const CurveRig& rig)
{
    const auto* transform = rig.Rig.World.GetComponent<Components::Transform>(rig.Sun);
    const Mathematics::Vector3 towardSun = (Mathematics::Vector3(transform->Basis[2]) * -1.0f).Normalize();
    const Mathematics::Vector3 target = rig.Settings().primarySunDir.Normalize();
    return std::acos(std::min(1.0f, Mathematics::Vector3::Dot(towardSun, target)));
}

// The hour of a 20-minute day moves by one 60 Hz simulation step (0.005 degrees of sun): the light turns in that
// frame, to the sky's direction, so the shadows follow every step of the sun.
TEST(SkySunDrive, OneStepOfADayCycleTurnsTheLightInThatFrame)
{
    constexpr float kStepHours = 24.0f / 1200.0f / 60.0f;
    CurveRig rig(kShippedSunLux);
    rig.SetHours(9.0f);
    rig.Tick();
    rig.Tick();
    const Mathematics::Matrix3x3 before = rig.Rig.World.GetComponent<Components::Transform>(rig.Sun)->Basis;
    rig.SetHours(9.0f + kStepHours);
    rig.Tick();
    const auto* transform = rig.Rig.World.GetComponent<Components::Transform>(rig.Sun);
    ASSERT_NE(std::memcmp(&before, &transform->Basis, sizeof(before)), 0) << "the light did not turn";
    EXPECT_LT(AngleToSkySun(rig), 1e-5f) << "the light does not shine from the sky's sun";
}

// A standing hour writes nothing on the light over 600 frames once the drive has started: the idle frames keep
// their skips.
TEST(SkySunDrive, AStandingHourWritesNothingOver600Frames)
{
    CurveRig rig(kShippedSunLux);
    rig.SetHours(9.0f);
    rig.Tick();
    rig.Tick();
    const uint64_t before = LightAndTransformVersions(rig.Rig.World, rig.Sun);
    for (int frame = 0; frame < 600; ++frame)
        rig.Tick();
    EXPECT_EQ(LightAndTransformVersions(rig.Rig.World, rig.Sun), before);
}

// Another writer turns the driven light: the next frame turns it back to the sky's sun, though the hour stands.
TEST(SkySunDrive, ALightTurnedByAnotherWriterIsTurnedBack)
{
    CurveRig rig(kShippedSunLux);
    rig.SetHours(9.0f);
    rig.Tick();
    rig.Tick();
    Components::Transform turned = *rig.Rig.World.GetComponent<Components::Transform>(rig.Sun);
    turned.Basis = Mathematics::Matrix3x3::Identity();
    rig.Rig.World.AddComponentImmediate(rig.Sun, turned);
    ASSERT_GT(AngleToSkySun(rig), 0.1f) << "the other writer did not turn the light";
    rig.Tick();
    EXPECT_LT(AngleToSkySun(rig), 1e-5f);
}

// While the light holds the illuminance its colour carries the night, so the sky writes it whatever
// the colour toggle says: unchecked, the night is still the moon's, not the light's noon value.
TEST(SkySunDrive, ColourIsAlwaysDrivenWhileTheLightHoldsTheIlluminance)
{
    CurveRig rig(kShippedSunLux, Components::LightUnit::Lux, Components::SkySunIlluminanceSource::Light);
    rig.EditSky([](Components::SkyEnvironment& sky) { sky.DriveSunColor = false; });
    rig.SetHours(0.0f);
    rig.Tick();
    EXPECT_LT(SunIlluminance::DeliveredLux(rig.Light()), 10.0f) << "a night lit at noon strength";
}

// The seed rises from midnight to noon and falls after it, minute by minute, and stays within half a
// stop of the model wherever the model gives light: no dip, bump or darkness after sunset. Near noon
// the seed's keys, at three significant figures, can be equal, and a smooth segment across them and the
// log-domain round trip exp2(log2(v)) sit a few parts per million either side of flat, so "rises"
// allows ten parts per million and nothing more. No key sits below the curve's floor, and the default
// sky's seed is the default curve.
TEST(SkySunDrive, TheSeedIsMonotoneAndFollowsThePhysicalCurve)
{
    EXPECT_TRUE(SunDrive::IsDefaultSunIlluminanceCurve(SunDrive::PhysicalSeedCurve(Components::SkyEnvironment{},
                                                                                   kShippedSunLux)));
    struct Site
    {
        float Latitude;
        int32_t Day;
    };
    for (const Site site : {Site{0.0f, Rendering::kMarchEquinoxDay}, Site{51.5f, 172}, Site{51.5f, 355}})
    {
        Components::SkyEnvironment sky{};
        sky.Latitude = site.Latitude;
        sky.DayOfYear = site.Day;
        const Math::Curve seed = SunDrive::PhysicalSeedCurve(sky, kShippedSunLux);
        EXPECT_LE(seed.KeyCount, Math::Curve::Capacity);
        for (int key = 0; key < seed.KeyCount; ++key)
            EXPECT_GE(seed.Keys[key].Value, SunDrive::kCurveFloorLux) << "key " << key;
        float previous = 0.0f;
        for (int minute = 0; minute <= 24 * 60; ++minute)
        {
            const float hours = static_cast<float>(minute) / 60.0f;
            const float value = SunDrive::CurveIlluminanceLux(seed, hours);
            constexpr float kLogRoundTrip = 1e-5f;
            if (minute > 0 && minute <= 12 * 60)
            {
                EXPECT_GE(value, previous * (1.0f - kLogRoundTrip))
                    << "latitude " << site.Latitude << " day " << site.Day << " at " << hours;
            }
            if (minute > 12 * 60)
            {
                EXPECT_LE(value, previous * (1.0f + kLogRoundTrip))
                    << "latitude " << site.Latitude << " day " << site.Day << " at " << hours;
            }
            previous = value;
            const float model = SunDrive::PhysicalIlluminanceLux(sky, kShippedSunLux, hours);
            if (model > 0.01f)
            {
                EXPECT_LE(std::abs(std::log2(std::max(value, SunDrive::kCurveFloorLux) / model)), 0.5f)
                    << "latitude " << site.Latitude << " day " << site.Day << " at " << hours;
            }
        }
    }
}

// The order the frame runs the sky in, from the production schedule: after the other writers of a
// light's intensity (value curves, timeline tracks), so the curve's write is the frame's last, and
// before the transform hierarchy and render extraction, so this frame's sun is what they read.
TEST(SkySunDrive, TheSkyRunsAfterTheIntensityWritersAndBeforeTheHierarchy)
{
    ECS::SystemManager manager;
    {
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
        builder.BuildAndRegisterWithWaves(manager);
    }
    const int sky = WaveOf(manager, manager.GetSystem<Engine::Renderer::SkyEnvironmentSystem>());
    ASSERT_GE(sky, 0);
    EXPECT_GT(sky, WaveOf(manager, manager.GetSystem<Engine::Renderer::ValueCurveSystem>()));
    EXPECT_GT(sky, WaveOf(manager, manager.GetSystem<Engine::Renderer::TimelinePlaybackSystem>()));
    EXPECT_LT(sky, WaveOf(manager, manager.GetSystem<Engine::Renderer::TransformHierarchySystem>()));
    EXPECT_LT(sky, WaveOf(manager, manager.GetSystem<Engine::Renderer::RenderExtractionSystem>()));

    // The hierarchy and extraction wait for the sky by edges of their own, not because the sky happens to
    // sit at a shallower wave: a sky placed behind a chain deeper than either still runs before both. The
    // first registration of a name wins, so the stand-in registered first takes the sky's place.
    ECS::SystemManager deep;
    {
        ECS::SystemScheduleBuilder builder;
        std::string previous;
        for (int link = 0; link < kDeepChainLength; ++link)
        {
            const std::string name = "SkyDepthProbe" + std::to_string(link);
            builder.Add<ScheduleProbeSystem>(name, ECS::SystemPhase::Early, 0,
                                             previous.empty() ? std::vector<ECS::SystemDependency>{}
                                                              : std::vector<ECS::SystemDependency>{previous});
            previous = name;
        }
        builder.Add<ScheduleProbeSystem>("SkyEnvironment", ECS::SystemPhase::Camera, 1,
                                         std::vector<ECS::SystemDependency>{previous});
        Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
        builder.BuildAndRegisterWithWaves(deep);
    }
    const int deepSky = WaveOfName(deep, "SkyEnvironment");
    ASSERT_GE(deepSky, kDeepChainLength);
    EXPECT_LT(deepSky, WaveOf(deep, deep.GetSystem<Engine::Renderer::TransformHierarchySystem>()));
    EXPECT_LT(deepSky, WaveOf(deep, deep.GetSystem<Engine::Renderer::RenderExtractionSystem>()));
}

// Switching to the curve and back is lossless: the light reads the value its author gave it, after a
// dusk under the curve, after the unit changed during the drive, and when the drive ended by unlinking.
TEST(SkySunDrive, SwitchingToTheCurveAndBackReturnsTheAuthoredIntensity)
{
    enum class Variant
    {
        SwitchBack,
        UnitChangedMidDrive,
        Unlinked,
    };
    for (const Variant variant : {Variant::SwitchBack, Variant::UnitChangedMidDrive, Variant::Unlinked})
    {
        CurveRig rig(40000.0f, Components::LightUnit::Lux, Components::SkySunIlluminanceSource::Light);
        rig.SetHours(17.5f);
        rig.Tick();
        rig.EditSky([](Components::SkyEnvironment& sky) {
            sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Curve;
        });
        for (int frame = 0; frame < 200; ++frame)
        {
            rig.SetHours(17.5f + 0.01f * static_cast<float>(frame));
            rig.Tick();
            if (variant == Variant::UnitChangedMidDrive && frame == 100)
            {
                // The way the light inspector changes a unit: the same illuminance in the new unit.
                Components::Light light = rig.Light();
                light.Intensity = Components::UnitlessToLightIntensity(
                    Components::LightIntensityToUnitless(light.Intensity, light.IntensityUnit),
                    Components::LightUnit::Unitless);
                light.IntensityUnit = Components::LightUnit::Unitless;
                rig.Author(light);
            }
        }
        if (variant == Variant::Unlinked)
            rig.EditSky([](Components::SkyEnvironment& sky) { sky.SunLight = {}; });
        else
            rig.EditSky([](Components::SkyEnvironment& sky) {
                sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Light;
            });
        rig.Tick();
        const Components::Light light = rig.Light();
        EXPECT_EQ(light.Intensity, SunIlluminance::LightIntensityFromLux(40000.0f, light.IntensityUnit))
            << "variant " << static_cast<int>(variant);
    }
}

// A system that meets a light the curve already drives (a scene opened with the drive running) did not
// see the author's value, so it records nothing and hands back the noon reference, not the dusk value
// the scene stored.
TEST(SkySunDrive, ADriveAlreadyRunningOnLoadFallsBackToTheNoonReference)
{
    CurveRig rig(123.0f);
    rig.SetHours(18.4f);
    rig.Tick();
    rig.Tick();
    const float reference = SunDrive::NoonReferenceLux(rig.Rig.Sky());
    rig.EditSky([](Components::SkyEnvironment& sky) {
        sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Light;
    });
    rig.Tick();
    EXPECT_EQ(rig.Light().Intensity, reference);
}

// The first switch seeds only a curve no one has authored; an authored curve is kept as it is.
TEST(SkySunDrive, SwitchingToTheCurveKeepsAnAuthoredCurveAndSeedsOnlyTheDefault)
{
    Components::SkyEnvironment untouched{};
    untouched.Latitude = 51.5f;
    untouched.DayOfYear = 172;
    ASSERT_TRUE(SunDrive::IsDefaultSunIlluminanceCurve(untouched.SunIlluminanceCurve));
    EXPECT_TRUE(SunDrive::SeedCurveIfUnauthored(untouched, 60000.0f));
    const Math::Curve seed = SunDrive::PhysicalSeedCurve(untouched, 60000.0f);
    EXPECT_EQ(std::memcmp(&untouched.SunIlluminanceCurve, &seed, sizeof(Math::Curve)), 0);

    Components::SkyEnvironment authored{};
    authored.SunIlluminanceCurve = FlatCurve(20000.0f);
    const Math::Curve before = authored.SunIlluminanceCurve;
    EXPECT_FALSE(SunDrive::SeedCurveIfUnauthored(authored, 60000.0f));
    EXPECT_EQ(std::memcmp(&authored.SunIlluminanceCurve, &before, sizeof(Math::Curve)), 0);
}

namespace
{
// A scene switch inside one editor session: the editor clears the world and loads the next scene into
// it, the sky system persists, and World::Clear recycles entity indices.
struct SceneSwitchRig
{
    SkySunAnchorHarness Rig;
    ECS::EntityHandle Sun;

    void Open(float lightLux, Components::SkySunIlluminanceSource source, float hours)
    {
        Rig.World.Clear();
        Rig.SkyEntity = {};
        Sun = Rig.AddDirectional(lightLux, Components::LightUnit::Lux);
        Components::SkyEnvironment sky{};
        sky.SunLight = Sun;
        sky.SunIlluminanceSource = source;
        sky.TimeOfDayHours = hours;
        Rig.SetSky(sky);
    }

    void Tick() { Rig.System.Update(Rig.World, 0.0f); }

    float Intensity() const { return Rig.World.GetComponent<Components::Light>(Sun)->Intensity; }

    void SetSource(Components::SkySunIlluminanceSource source)
    {
        Components::SkyEnvironment sky = Rig.Sky();
        sky.SunIlluminanceSource = source;
        Rig.SetSky(sky);
    }
};
} // namespace

// A scene opened with the curve already driving, after another scene in the same session: the drive
// started unseen, so ending it hands back the noon reference, not the dusk value the scene stored.
TEST(SkySunDrive, ASceneOpenedWithTheCurveDrivingAfterAnotherFallsBackToTheNoonReference)
{
    SceneSwitchRig rig;
    rig.Open(40000.0f, Components::SkySunIlluminanceSource::Light, 12.0f);
    rig.Tick();
    rig.Open(3.0f, Components::SkySunIlluminanceSource::Curve, 18.4f);
    rig.Tick();
    rig.Tick();
    const float reference = SunDrive::NoonReferenceLux(rig.Rig.Sky());
    rig.SetSource(Components::SkySunIlluminanceSource::Light);
    rig.Tick();
    EXPECT_EQ(rig.Intensity(), reference) << "the next scene's stored dusk value was recorded as the author's";
}

// The value recorded when one scene's drive started never reaches the next scene's light.
TEST(SkySunDrive, AnAuthoredRecordDoesNotCrossIntoTheNextScene)
{
    SceneSwitchRig rig;
    rig.Open(40000.0f, Components::SkySunIlluminanceSource::Light, 17.5f);
    rig.Tick();
    rig.SetSource(Components::SkySunIlluminanceSource::Curve);
    rig.Tick();
    rig.Tick();
    rig.Open(3.0f, Components::SkySunIlluminanceSource::Curve, 18.4f);
    rig.Tick();
    rig.Tick();
    const float reference = SunDrive::NoonReferenceLux(rig.Rig.Sky());
    rig.SetSource(Components::SkySunIlluminanceSource::Light);
    rig.Tick();
    EXPECT_NE(rig.Intensity(), 40000.0f) << "the first scene's authored Intensity reached the next scene's light";
    EXPECT_EQ(rig.Intensity(), reference);
}

namespace
{
// A sky linked to one directional light and ticked by a sky system with no render services, as a
// headless Player builds it. The harness holds the world; its own system has render services and
// is not ticked.
struct NoRenderServicesRig
{
    SkySunAnchorHarness Rig;
    Engine::Renderer::SkyEnvironmentSystem System{nullptr};
    ECS::EntityHandle Sun;

    explicit NoRenderServicesRig(Components::SkyEnvironment sky)
    {
        Sun = Rig.AddDirectional(kShippedSunLux, Components::LightUnit::Lux);
        sky.SunLight = Sun;
        Rig.SetSky(sky);
    }

    void Tick(float seconds) { System.Update(Rig.World, seconds); }

    Components::Light Light() const { return *Rig.World.GetComponent<Components::Light>(Sun); }

    // The unit direction toward the sun that the light shines from: the light shines along its +Z.
    Mathematics::Vector3 TowardSun() const
    {
        const auto* transform = Rig.World.GetComponent<Components::Transform>(Sun);
        return transform->GetRotation().Rotate(Mathematics::Vector3(0.0f, 0.0f, 1.0f)) * -1.0f;
    }
};

// The unit direction toward the sun that the sky's own path gives at the hour of `sky`.
Mathematics::Vector3 SkyPathSunDirection(const Components::SkyEnvironment& sky)
{
    return Rendering::SolarDirectionAtHour(Rendering::MakeSolarFrame(Components::SkySunPath::PathAngles(sky)),
                                           sky.TimeOfDayHours);
}
} // namespace

// A headless Player has no render services. One frame there turns the linked sun to the direction
// that the sky's path gives for its hour.
TEST(SkySunDrive, WithNoRenderServicesOneFrameTurnsTheSunToTheSkysDirection)
{
    NoRenderServicesRig rig(Components::SkyEnvironment{});
    rig.Tick(0.0f);
    const Mathematics::Vector3 expected = SkyPathSunDirection(rig.Rig.Sky());
    ASSERT_GE(expected.y, Rendering::SunOnlyUpDot(Rendering::SkySystemConfig{})) << "the hour is in the handover; move it";
    const Mathematics::Vector3 towardSun = rig.TowardSun();
    EXPECT_NEAR(towardSun.x, expected.x, 1e-5f);
    EXPECT_NEAR(towardSun.y, expected.y, 1e-5f);
    EXPECT_NEAR(towardSun.z, expected.z, 1e-5f);
}

// With no render services the curve also sets the Intensity and the color of the light. By day the
// Intensity is the curve's value, and the color is the hue of the sun's ground color at its elevation.
TEST(SkySunDrive, WithNoRenderServicesTheCurveSetsTheLightsIntensityAndColor)
{
    Components::SkyEnvironment sky{};
    sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Curve;
    sky.SunIlluminanceCurve = FlatCurve(50000.0f);
    NoRenderServicesRig rig(sky);
    rig.Tick(0.0f);
    const Components::SkyEnvironment now = rig.Rig.Sky();
    const float sunUpDot = SkyPathSunDirection(now).y;
    ASSERT_GE(sunUpDot, Rendering::SunOnlyUpDot(Rendering::SkySystemConfig{})) << "the hour is in the handover; move it";
    const Components::Light light = rig.Light();
    EXPECT_EQ(light.Intensity, SunDrive::CurveIlluminanceLux(now.SunIlluminanceCurve, now.TimeOfDayHours));
    const ColorLinear ground =
        Rendering::EvaluateGroundLevelSunColor(Rendering::ScatteringAtmosphere(Rendering::SkyAerosol::CrispDay()), ColorLinear(1.0f, 1.0f, 1.0f), sunUpDot);
    const float groundLuminance = ColorUtils::LinearRec709Luminance(ground);
    EXPECT_NEAR(light.Color[0], ground.r / groundLuminance, 1e-5f);
    EXPECT_NEAR(light.Color[1], ground.g / groundLuminance, 1e-5f);
    EXPECT_NEAR(light.Color[2], ground.b / groundLuminance, 1e-5f);
}

// With no render services an animated time of day advances in each frame by 24 hours per
// TimeOfDayCycleSeconds.
TEST(SkySunDrive, WithNoRenderServicesAnAnimatedTimeOfDayAdvancesEachFrame)
{
    Components::SkyEnvironment sky{};
    sky.AnimateTimeOfDay = true;
    NoRenderServicesRig rig(sky);
    constexpr float kFrameSeconds = 0.5f;
    const float step = 24.0f / sky.TimeOfDayCycleSeconds * kFrameSeconds;
    const float start = rig.Rig.Sky().TimeOfDayHours;
    rig.Tick(kFrameSeconds);
    const float first = rig.Rig.Sky().TimeOfDayHours;
    rig.Tick(kFrameSeconds);
    EXPECT_NEAR(first, start + step, 1e-5f);
    EXPECT_NEAR(rig.Rig.Sky().TimeOfDayHours, first + step, 1e-5f);
}

// An HDRI skybox wins over the sky with or without render services. With none, a frame reads no render
// services, writes nothing on the light and leaves the sky's hour where it was.
TEST(SkySunDrive, WithNoRenderServicesAnHdriSkyboxLeavesTheSkyAndItsLightAsTheyWere)
{
    Components::SkyEnvironment sky{};
    sky.AnimateTimeOfDay = true;
    sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Curve;
    sky.SunIlluminanceCurve = FlatCurve(50000.0f);
    NoRenderServicesRig rig(sky);
    Components::Skybox box{};
    box.HDRIAssetGuid[0] = 'x';
    rig.Rig.World.AddComponentImmediate(rig.Rig.World.CreateEntity(), box);
    const uint64_t versions = LightAndTransformVersions(rig.Rig.World, rig.Sun);
    const float hours = rig.Rig.Sky().TimeOfDayHours;
    rig.Tick(0.5f);
    EXPECT_EQ(LightAndTransformVersions(rig.Rig.World, rig.Sun), versions) << "the frame wrote the light";
    EXPECT_EQ(rig.Rig.Sky().TimeOfDayHours, hours) << "the frame advanced the sky's hour";
}

// PhysicalIlluminanceLux and PhysicalCurveSamples follow the authored aerosol, while the
// clear-day curve helpers (PhysicalSeedCurve, NoonReferenceLux, SkySourceLux) stay anchored to
// CrispDay so CrispDay keeps DefaultSunIlluminanceCurve bit-identical.
TEST(SkySunDrive, PhysicalIlluminanceFollowsAerosolWhileCurveReferenceStaysCrispDay)
{
    Components::SkyEnvironment crisp{};
    EXPECT_TRUE(SunDrive::IsDefaultSunIlluminanceCurve(
        SunDrive::PhysicalSeedCurve(crisp, Components::kClearNoonSunIlluminanceLux)));

    Components::SkyEnvironment hazy{};
    hazy.AerosolPreset = Rendering::SkyAerosolPreset::Hazy;

    // At 08:00 (low-to-mid sun), hazy air attenuates direct sun more strongly than CrispDay.
    const float crispMorning = SunDrive::PhysicalIlluminanceLux(crisp, Components::kClearNoonSunIlluminanceLux, 8.0f);
    const float hazyMorning = SunDrive::PhysicalIlluminanceLux(hazy, Components::kClearNoonSunIlluminanceLux, 8.0f);
    EXPECT_LT(hazyMorning, crispMorning);

    const auto crispSamples = SunDrive::PhysicalCurveSamples(crisp, Components::kClearNoonSunIlluminanceLux);
    const auto hazySamples = SunDrive::PhysicalCurveSamples(hazy, Components::kClearNoonSunIlluminanceLux);
    ASSERT_EQ(crispSamples.size(), hazySamples.size());
    EXPECT_LT(hazySamples[8 * 4].Value, crispSamples[8 * 4].Value);

    const Math::Curve hazySeed = SunDrive::PhysicalSeedCurve(hazy, Components::kClearNoonSunIlluminanceLux);
    EXPECT_TRUE(SunDrive::IsDefaultSunIlluminanceCurve(hazySeed));

    // NoonReferenceLux and SkySourceLux stay anchored to CrispDay rather than inflating under haze.
    EXPECT_FLOAT_EQ(SunDrive::NoonReferenceLux(hazy), SunDrive::NoonReferenceLux(crisp));
    EXPECT_FLOAT_EQ(SunDrive::SkySourceLux(hazy, 8.0f), SunDrive::SkySourceLux(crisp, 8.0f));

    // Under clear-day-anchored lux, an overhead sun at equator noon delivers 100,000 lx on CrispDay,
    // more in Pristine air, and ~21% less in Hazy (0.30) air.
    Components::SkyEnvironment equatorPristine{};
    equatorPristine.Latitude = 0.0f;
    equatorPristine.AerosolPreset = Rendering::SkyAerosolPreset::Pristine;
    Components::SkyEnvironment equatorCrisp{};
    equatorCrisp.Latitude = 0.0f;
    Components::SkyEnvironment equatorHazy{};
    equatorHazy.Latitude = 0.0f;
    equatorHazy.AerosolPreset = Rendering::SkyAerosolPreset::Hazy;
    const float overheadPristine =
        SunDrive::PhysicalIlluminanceLux(equatorPristine, Components::kClearNoonSunIlluminanceLux, 12.0f);
    const float overheadCrisp =
        SunDrive::PhysicalIlluminanceLux(equatorCrisp, Components::kClearNoonSunIlluminanceLux, 12.0f);
    const float overheadHazy =
        SunDrive::PhysicalIlluminanceLux(equatorHazy, Components::kClearNoonSunIlluminanceLux, 12.0f);
    EXPECT_GT(overheadPristine, Components::kClearNoonSunIlluminanceLux * 1.045f);
    EXPECT_NEAR(overheadCrisp, Components::kClearNoonSunIlluminanceLux, 10.0f);
    EXPECT_LT(overheadHazy, Components::kClearNoonSunIlluminanceLux * 0.82f);
    EXPECT_GT(overheadHazy, Components::kClearNoonSunIlluminanceLux * 0.76f);
}

// A Custom illuminance curve holds CrispDay lux: under Hazy at equator noon the driven light
// delivers ~0.79 of CrispDay's lux (~0.71 at 45 degrees), Pristine delivers slightly more, CrispDay
// matches the curve bit-for-bit, and SkySourceLux / NoonReferenceLux / PhysicalSeedCurve stay at CrispDay.
TEST(SkySunDrive, CustomCurveIsCalibratedForCrispDayAndHazeDimsTheDrivenLight)
{
    CurveRig crisp(kShippedSunLux);
    CurveRig hazy(kShippedSunLux);
    CurveRig pristine(kShippedSunLux);
    ConfigureEquatorCurveRig(crisp, Rendering::SkyAerosolPreset::CrispDay);
    ConfigureEquatorCurveRig(hazy, Rendering::SkyAerosolPreset::Hazy);
    ConfigureEquatorCurveRig(pristine, Rendering::SkyAerosolPreset::Pristine);

    // Equator noon (sun straight overhead): CrispDay delivers the curve exact; Hazy ~0.79x; Pristine > 1.045x.
    for (CurveRig* rig : {&crisp, &hazy, &pristine})
    {
        rig->SetHours(12.0f);
        rig->Tick();
    }
    const float curveNoon = SunDrive::CurveIlluminanceLux(crisp.Rig.Sky().SunIlluminanceCurve, 12.0f);
    const float crispNoon = SunIlluminance::DeliveredLux(crisp.Light());
    const float hazyNoon = SunIlluminance::DeliveredLux(hazy.Light());
    const float pristineNoon = SunIlluminance::DeliveredLux(pristine.Light());

    EXPECT_EQ(crisp.Light().Intensity, curveNoon);
    EXPECT_NEAR(crispNoon, curveNoon, curveNoon * 1e-5f);
    EXPECT_LT(hazyNoon, crispNoon * 0.82f);
    EXPECT_GT(hazyNoon, crispNoon * 0.76f);
    EXPECT_GT(pristineNoon, crispNoon * 1.045f);

    const float expectedHazyNoonRatio =
        SunDrive::PhysicalIlluminanceLux(hazy.Rig.Sky(), kShippedSunLux, 12.0f) /
        SunDrive::PhysicalIlluminanceLux(crisp.Rig.Sky(), kShippedSunLux, 12.0f);
    EXPECT_NEAR(hazyNoon / crispNoon, expectedHazyNoonRatio, 1e-4f);

    // SkySourceLux, NoonReferenceLux, primarySunIntensity, and PhysicalSeedCurve stay at CrispDay.
    EXPECT_FLOAT_EQ(SunDrive::SkySourceLux(hazy.Rig.Sky(), 12.0f), SunDrive::SkySourceLux(crisp.Rig.Sky(), 12.0f));
    EXPECT_FLOAT_EQ(SunDrive::SkySourceLux(pristine.Rig.Sky(), 12.0f), SunDrive::SkySourceLux(crisp.Rig.Sky(), 12.0f));
    EXPECT_FLOAT_EQ(SunDrive::NoonReferenceLux(hazy.Rig.Sky()), SunDrive::NoonReferenceLux(crisp.Rig.Sky()));
    EXPECT_FLOAT_EQ(hazy.Settings().primarySunIntensity, crisp.Settings().primarySunIntensity);
    EXPECT_FLOAT_EQ(pristine.Settings().primarySunIntensity, crisp.Settings().primarySunIntensity);

    const Math::Curve crispSeed = SunDrive::PhysicalSeedCurve(crisp.Rig.Sky(), kShippedSunLux);
    const Math::Curve hazySeed = SunDrive::PhysicalSeedCurve(hazy.Rig.Sky(), kShippedSunLux);
    EXPECT_EQ(std::memcmp(&hazySeed, &crispSeed, sizeof(Math::Curve)), 0);

    // DrivenSunShareLux (used by the Inspector readout card) agrees with the driven light under every preset.
    EXPECT_NEAR(Components::SkySunPath::DrivenSunShareLux(hazy.Rig.Sky(), 90.0f, kShippedSunLux, 12.0f), hazyNoon,
                hazyNoon * 1e-4f);
    EXPECT_NEAR(Components::SkySunPath::DrivenSunShareLux(pristine.Rig.Sky(), 90.0f, kShippedSunLux, 12.0f),
                pristineNoon, pristineNoon * 1e-4f);

    // 45-degree sun (equator 09:00): Hazy delivers ~0.71 of CrispDay and keeps CrispDay's sky source.
    for (CurveRig* rig : {&crisp, &hazy})
    {
        rig->SetHours(9.0f);
        rig->Tick();
    }
    const float crisp45 = SunIlluminance::DeliveredLux(crisp.Light());
    const float hazy45 = SunIlluminance::DeliveredLux(hazy.Light());
    EXPECT_LT(hazy45, crisp45 * 0.74f);
    EXPECT_GT(hazy45, crisp45 * 0.68f);
    EXPECT_FLOAT_EQ(SunDrive::SkySourceLux(hazy.Rig.Sky(), 9.0f), SunDrive::SkySourceLux(crisp.Rig.Sky(), 9.0f));
    EXPECT_FLOAT_EQ(hazy.Settings().primarySunIntensity, crisp.Settings().primarySunIntensity);

    // Below-horizon / twilight hours stay finite and bounded (no division by zero or Pristine blow-up).
    for (const float hour : {5.95f, 0.0f})
    {
        for (CurveRig* rig : {&hazy, &pristine})
        {
            rig->SetHours(hour);
            rig->Tick();
            EXPECT_TRUE(std::isfinite(rig->Light().Intensity)) << "hour " << hour;
            EXPECT_GE(rig->Light().Intensity, 0.0f) << "hour " << hour;
            EXPECT_LT(rig->Light().Intensity, 5000.0f) << "hour " << hour;
        }
    }

    // Switching back to Light at equator noon under Hazy keeps the delivered noon lux continuous.
    CurveRig handback(kShippedSunLux);
    ConfigureEquatorCurveRig(handback, Rendering::SkyAerosolPreset::Hazy);
    handback.SetHours(18.5f);
    handback.Tick();
    handback.SetHours(12.0f);
    handback.Tick();
    const float curveHazyNoon = SunIlluminance::DeliveredLux(handback.Light());
    handback.EditSky([](Components::SkyEnvironment& sky) {
        sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Light;
    });
    handback.Tick();
    handback.Tick();
    EXPECT_NEAR(SunIlluminance::DeliveredLux(handback.Light()), curveHazyNoon, curveHazyNoon * 1e-4f);
}
