// The editor's preview hour on the sky system: the frame renders the preview in place of the
// component's hour, in the same frame, per world, with the component and its animated clock left
// alone; a paused world clock holds the animated clock; and the setting half of the day read from
// the sun state the sky publishes (IsDuskHalf) for a driven sun, a sun set by hand and a polar day.

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "Assets/DayCycleProfile.h"
#include "ChangedRowsSince.h"
#include "ECS/Systems.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Sky/SkySunState.h"
#include "SkySunAnchorHarness.h"

using namespace GameEngine;

namespace
{
constexpr double kDegrees = 3.14159265358979323846 / 180.0;
// A thousandth of a degree, in radians.
constexpr float kTolerance = static_cast<float>(0.001 * kDegrees);

struct PreviewRig
{
    SkySunAnchorHarness Rig;

    explicit PreviewRig(float hours, bool animate = false)
    {
        Rig.AddDefaultSky();
        Components::SkyEnvironment sky = Rig.Sky();
        sky.TimeOfDayHours = hours;
        sky.AnimateTimeOfDay = animate;
        Rig.SetSky(sky);
    }

    const Rendering::SkySunState& Run(float deltaSeconds = 0.0f)
    {
        Rig.System.Update(Rig.World, deltaSeconds);
        return Rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>()->GetSunState();
    }

    uint64 WorldId() const { return Rig.World.GetWorldId(); }
};

// The sun state of the default sky at `hours`, rendered from its component.
Rendering::SkySunState StateAt(float hours)
{
    PreviewRig reference(hours);
    return reference.Run();
}

// The write version of the rig's SkyEnvironment row. It rises each time a write marks the row changed.
uint64 SkyRowVersion(const PreviewRig& rig)
{
    return rig.Rig.World.GetEntityColumnVersion(rig.Rig.SkyEntity,
                                                ECS::GetComponentTypeId<Components::SkyEnvironment>());
}
} // namespace

TEST(SkyPreviewHour, TheFrameRendersThePreviewHourInPlaceOfTheComponents)
{
    PreviewRig rig(10.0f);
    rig.Rig.System.SetPreviewHour(rig.WorldId(), 18.5f);
    const Rendering::SkySunState state = rig.Run();
    const Rendering::SkySunState dusk = StateAt(18.5f);
    EXPECT_NEAR(state.SunElevation, dusk.SunElevation, kTolerance);
    EXPECT_NEAR(state.SunAzimuth, dusk.SunAzimuth, kTolerance);
    EXPECT_LT(state.SunElevation, 0.0f) << "18:30 at the template is civil twilight";
    EXPECT_EQ(rig.Rig.Sky().TimeOfDayHours, 10.0f) << "the preview wrote the component";
}

TEST(SkyPreviewHour, ClearingThePreviewReturnsTheComponentsHour)
{
    PreviewRig rig(10.0f);
    rig.Rig.System.SetPreviewHour(rig.WorldId(), 18.5f);
    rig.Run();
    rig.Rig.System.ClearPreviewHour(rig.WorldId());
    EXPECT_FALSE(rig.Rig.System.GetPreviewHour(rig.WorldId()).has_value());
    EXPECT_NEAR(rig.Run().SunElevation, StateAt(10.0f).SunElevation, kTolerance);
}

// Under AnimateTimeOfDay the clock holds while a preview is set and runs on once it is cleared.
TEST(SkyPreviewHour, APreviewHoldsTheAnimatedClock)
{
    PreviewRig rig(10.0f, true);
    rig.Rig.System.SetPreviewHour(rig.WorldId(), 18.5f);
    rig.Run(5.0f);
    EXPECT_EQ(rig.Rig.Sky().TimeOfDayHours, 10.0f);
    rig.Rig.System.ClearPreviewHour(rig.WorldId());
    rig.Run(5.0f);
    EXPECT_GT(rig.Rig.Sky().TimeOfDayHours, 10.0f);
}

// The scheduler hands the sky a delta of 0 while the world clock is paused, so the animated clock
// holds.
TEST(SkyPreviewHour, APausedWorldClockHoldsTheAnimatedClock)
{
    PreviewRig rig(10.0f, true);
    ECS::SystemManager systems;
    systems.AddSystem<Engine::Renderer::SkyEnvironmentSystem>(&rig.Rig.Services);
    systems.Update(rig.Rig.World, 0.1f);
    const float held = rig.Rig.Sky().TimeOfDayHours;
    ASSERT_GT(held, 10.0f);

    rig.Rig.World.GetSimulationClock().SetTimeScale(0.0);
    for (int frame = 0; frame < 5; ++frame)
        systems.Update(rig.Rig.World, 0.1f);
    EXPECT_EQ(rig.Rig.Sky().TimeOfDayHours, held) << "a paused clock holds the time of day";
}

// The sky writes its SkyEnvironment only when the animated clock moves. A clock that does not run, or that holds
// under a zero step or a preview, keeps the row's write version. A step that moves the clock marks the row, and a
// Changed<SkyEnvironment> reader sees the row after that update.
TEST(SkyPreviewHour, OnlyAClockThatMovesMarksTheSkyChanged)
{
    PreviewRig still(10.0f);
    still.Run();
    const uint64 stillVersion = SkyRowVersion(still);
    still.Run(5.0f);
    EXPECT_EQ(SkyRowVersion(still), stillVersion) << "a clock that does not run";

    PreviewRig animated(10.0f, true);
    animated.Run();
    const uint64 heldVersion = SkyRowVersion(animated);
    animated.Run(0.0f);
    animated.Rig.System.SetPreviewHour(animated.WorldId(), 18.5f);
    animated.Run(5.0f);
    animated.Rig.System.ClearPreviewHour(animated.WorldId());
    EXPECT_EQ(SkyRowVersion(animated), heldVersion) << "a clock held by a zero step, then by a preview";

    const uint64 gate = animated.Rig.World.GetGlobalSystemVersion();
    animated.Run(5.0f);
    EXPECT_GT(SkyRowVersion(animated), heldVersion) << "a clock that moves";
    EXPECT_EQ(TestUtils::RowsChangedSince<Components::SkyEnvironment>(animated.Rig.World, gate),
              std::vector<ECS::EntityHandle>{animated.Rig.SkyEntity});
}

TEST(SkyPreviewHour, APreviewBelongsToOneWorld)
{
    PreviewRig previewed(10.0f);
    previewed.Rig.System.SetPreviewHour(previewed.WorldId(), 18.5f);

    // A second world run through the same system keeps its own hour.
    ECS::World other;
    const ECS::EntityHandle sky = other.CreateEntity();
    other.AddComponentImmediate(sky, Components::SkyEnvironment{});
    previewed.Rig.System.Update(other, 0.0f);
    const Rendering::SkySunState otherState =
        previewed.Rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>()->GetSunState();
    EXPECT_NEAR(otherState.SunElevation, StateAt(10.0f).SunElevation, kTolerance);
    EXPECT_NEAR(previewed.Run().SunElevation, StateAt(18.5f).SunElevation, kTolerance);
}

TEST(SkyDuskHalf, ADrivenSunSetsInTheAfternoon)
{
    EXPECT_TRUE(IsDuskHalf(StateAt(17.0f)));
    EXPECT_TRUE(IsDuskHalf(StateAt(18.5f)));
    EXPECT_FALSE(IsDuskHalf(StateAt(7.0f)));
    EXPECT_FALSE(IsDuskHalf(StateAt(5.5f)));
}

// A sun set by hand has no hour: the half comes from the azimuth of its direction.
TEST(SkyDuskHalf, ASunSetByHandTakesTheHalfOfItsDirection)
{
    for (const float hours : {7.0f, 17.0f})
    {
        PreviewRig driven(hours);
        driven.Run();
        const Mathematics::Vector3& direction =
            driven.Rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>()->GetSettings().primarySunDir;

        PreviewRig byHand(12.0f);
        Components::SkyEnvironment sky = byHand.Rig.Sky();
        sky.AutoSunMoon = false;
        sky.SunDirOverride[0] = direction[0];
        sky.SunDirOverride[1] = direction[1];
        sky.SunDirOverride[2] = direction[2];
        byHand.Rig.SetSky(sky);
        EXPECT_EQ(IsDuskHalf(byHand.Run()), hours > 12.0f) << "the sun of " << hours << " h set by hand";
    }
}

// Latitude 80 north at the June solstice: the sun never sets, and its afternoon is the setting half.
TEST(SkyDuskHalf, APolarDaySplitsAtNoonAndMidnight)
{
    for (const float hours : {1.0f, 11.0f, 13.0f, 23.0f})
    {
        PreviewRig rig(hours);
        Components::SkyEnvironment sky = rig.Rig.Sky();
        sky.Latitude = 80.0f;
        sky.DayOfYear = 172;
        rig.Rig.SetSky(sky);
        const Rendering::SkySunState state = rig.Run();
        EXPECT_GT(state.SunElevation, 0.0f) << hours << " h: the polar sun is up";
        EXPECT_EQ(IsDuskHalf(state), hours > 12.0f) << hours << " h";
    }
}
