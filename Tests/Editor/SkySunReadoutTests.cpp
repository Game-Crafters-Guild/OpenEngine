// The sky inspector's sun readout: its wording at day, dusk, polar day and polar night, read as an
// author reads it, and the info card it is shown in.

#include <gtest/gtest.h>

#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunPath.h"
#include "Editor/Settings/InfoCardAppearanceSettings.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Sky/SkyPlanet.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySunState.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/SkySystemConfig.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "InspectorLayoutFixture.h"
#include "Inspectors/LuxText.h"
#include "Sky/SkySun/SkySunPathCaptions.h"
#include "Sky/SkySun/SkySunReadoutCard.h"
#include "Sky/SkySun/SkySunReadoutText.h"
#include "Rendering/Sky/SolarPath.h"
#include "Sky/SkySun/SkySunDayKind.h"
#include "UI/Controls/Label.h"
#include "UI/InfoCard.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "Types/StringUtils.h"

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using Editor::SkySunDayKind;

namespace
{

// The day the readout describes for a place, read off the solar path the sky uses.
SkySunDay EarthDay(float latitude, int32_t day, float noonLux)
{
    const Rendering::SolarPathAngles angles = Rendering::EarthPathAngles({latitude, day, 0.0f});
    Components::SkyEnvironment sky{};
    sky.Latitude = latitude;
    sky.DayOfYear = day;
    SkySunDay figures;
    figures.Kind = Editor::ClassifySkySunDay(sky);
    figures.DayLengthHours = Rendering::SolarDayLengthHours(angles);
    figures.NoonElevationDegrees = Rendering::SolarNoonElevationDegrees(angles);
    figures.MidnightElevationDegrees = Rendering::SolarMidnightElevationDegrees(angles);
    figures.NoonAzimuthDegrees =
        Rendering::SolarPositionAtHour(Rendering::MakeSolarFrame(angles), 12.0f).AzimuthDegrees;
    figures.NoonLux = noonLux;
    return figures;
}

// The sun at `elevationDegrees` on a flat world seen from the ground: the three heights are one, as the
// sky publishes them there.
SkySunNowPosition FlatSun(float elevationDegrees)
{
    SkySunNowPosition sun;
    sun.OverHorizon = elevationDegrees;
    sun.OverGround = elevationDegrees;
    sun.DrivenLight = elevationDegrees;
    return sun;
}

// What the card reads off the sky at `hours`, from a sun light of `lightLux`, with the sun where the
// sky's path puts it: the figures the moon line is written from.
SkySunNow NightOnThePath(const Components::SkyEnvironment& sky, float hours, float lightLux)
{
    namespace SunPath = Components::SkySunPath;
    const Rendering::SolarPathAngles angles = SunPath::PathAngles(sky);
    SkySunNow now;
    now.Hours = hours;
    now.Sun = FlatSun(Rendering::SolarPositionAtHour(Rendering::MakeSolarFrame(angles), hours).ElevationDegrees);
    now.SunLux = SunPath::DrivenSunShareLux(sky, now.Sun.OverGround, lightLux, hours);
    now.HandoverWeight = SunPath::DrivenMoonBlend(sky, now.Sun.OverGround);
    now.MidnightHandoverWeight = SunPath::DrivenMoonBlend(sky, Rendering::SolarMidnightElevationDegrees(angles));
    now.FullNightLux = SunPath::FullNightMoonLux(sky);
    now.MoonRises = SunPath::MoonHighestElevationDegrees(sky) > 0.0f;
    return now;
}

Components::SkyEnvironment EarthSky(float latitude, int32_t day)
{
    Components::SkyEnvironment sky{};
    sky.Latitude = latitude;
    sky.DayOfYear = day;
    return sky;
}

// Expected text with each '~' standing for the non-breaking space the readout keeps between a figure
// and its unit (U+00A0), so an expectation stays readable.
std::string NoBreak(std::string text)
{
    std::string out;
    for (const char c : text)
    {
        if (c == '~')
            out += kNoBreakSpace;
        else
            out += c;
    }
    return out;
}

std::vector<const Label*> CardLines(const UIElement& card)
{
    std::vector<const Label*> lines;
    for (const auto& child : card.GetChildren())
    {
        if (const auto* label = dynamic_cast<const Label*>(child.get()))
            lines.push_back(label);
    }
    return lines;
}

} // namespace

// By day: the sunrise and sunset with the length of the day, then where the noon sun stands and
// what it gives, then what the sun gives now, facing it and on level ground.
TEST(SkySunReadout, ADayReadsAsSunriseSunsetNoonAndNow)
{
    // London in June, as the design's table gives it.
    SkySunDay london;
    london.DayLengthHours = 16.4f;
    london.NoonElevationDegrees = 61.96f;
    london.MidnightElevationDegrees = -15.1f;
    london.NoonAzimuthDegrees = 180.0f;
    london.NoonLux = 98582.0f;
    // Figures on the card are kept to three significant figures.
    EXPECT_EQ(SkySunDayLine(london), NoBreak("Sunrise 03:48 and sunset 20:12: 16~h 24~min of daylight."));
    EXPECT_EQ(SkySunNoonLine(london),
              NoBreak("At noon the sun is 62.0\xC2\xB0 above the horizon, to the south, and gives 98,600~lx on a surface "
              "facing it."));

    SkySunDay equator = EarthDay(0.0f, Rendering::kMarchEquinoxDay, 100000.0f);
    EXPECT_EQ(SkySunDayLine(equator), NoBreak("Sunrise 06:00 and sunset 18:00: 12~h of daylight."))
        << "a whole number of hours says no minutes";
    EXPECT_EQ(SkySunNoonLine(equator),
              NoBreak("At noon the sun is straight overhead and gives 100,000~lx on a surface facing it."));
    equator.NoonLux = 0.0f;
    EXPECT_EQ(SkySunNoonLine(equator), "At noon the sun is straight overhead.") << "no sun light, no figure";

    SkySunNow now;
    now.Hours = 17.75f;
    now.Sun = FlatSun(30.0f);
    now.SunLux = 53200.0f;
    EXPECT_EQ(SkySunNowLine(london, now),
              NoBreak("Now, at 17:45, the sun is 30.0\xC2\xB0 above the horizon: 53,200~lx on a surface facing it, "
                      "26,600~lx on level ground."));
    EXPECT_EQ(SkyMoonNowLine(london, now), "") << "by day the night share says nothing";
}

// At 12:00 the Now line is the noon line and more: it takes the noon line's side and its words for
// the sun overhead, so the card shows it alone rather than one position in two sentences.
TEST(SkySunReadout, AtNoonTheNowLineSaysWhatTheNoonLineWould)
{
    SkySunDay london;
    london.DayLengthHours = 16.4f;
    london.NoonElevationDegrees = 61.96f;
    london.NoonAzimuthDegrees = 180.0f;
    london.NoonLux = 98582.0f;
    SkySunNow noon;
    noon.Hours = 12.0f;
    noon.Sun = FlatSun(61.96f);
    noon.SunLux = 98582.0f;
    ASSERT_TRUE(SkySunNowIsNoon(noon));
    EXPECT_EQ(SkySunNowLine(london, noon),
              NoBreak("Now, at noon, the sun is 62.0\xC2\xB0 above the horizon, to the south: 98,600~lx on a surface "
                      "facing it, 87,000~lx on level ground."));

    SkySunNow overhead = noon;
    overhead.Sun = FlatSun(90.0f);
    overhead.SunLux = 100000.0f;
    EXPECT_EQ(SkySunNowLine(EarthDay(0.0f, Rendering::kMarchEquinoxDay, 100000.0f), overhead),
              NoBreak("Now, at noon, the sun is straight overhead: 100,000~lx on a surface facing it, 100,000~lx on "
                      "level ground."));

    // A day whose own line says where the noon sun is gives the Now line no side to repeat.
    SkySunDay circling;
    circling.CustomPath = true;
    circling.Kind = SkySunDayKind::CirclesAtOneHeight;
    circling.NoonElevationDegrees = 61.96f;
    EXPECT_EQ(SkySunNowLine(circling, noon),
              NoBreak("Now, at noon, the sun is 62.0\xC2\xB0 above the horizon: 98,600~lx on a surface facing it, "
                      "87,000~lx on level ground."));

    // A day the sun never rises: its noon height is the noon line's, which the card leaves out at
    // 12:00, so the height is said once, by the Now line.
    SkySunDay neverRises;
    neverRises.CustomPath = true;
    neverRises.Kind = SkySunDayKind::NeverRises;
    neverRises.DayLengthHours = 0.0f;
    neverRises.NoonElevationDegrees = -50.0f;
    neverRises.MidnightElevationDegrees = -80.0f;
    SkySunNow darkNoon = noon;
    darkNoon.Sun = FlatSun(-50.0f);
    darkNoon.SunLux = 0.0f;
    EXPECT_EQ(SkySunDayLine(neverRises), "The sun never rises on this path.");
    EXPECT_EQ(SkySunNoonLine(neverRises), "At its highest, at noon, the sun is 50.0\xC2\xB0 below the horizon.");
    EXPECT_EQ(SkySunNowLine(neverRises, darkNoon),
              "Now, at noon, the sun is 50.0\xC2\xB0 below the horizon: no direct sunlight reaches the ground.");

    SkySunNow minuteLater = noon;
    minuteLater.Hours = 12.0f + 1.0f / 60.0f;
    EXPECT_FALSE(SkySunNowIsNoon(minuteLater));
    EXPECT_EQ(SkySunNowLine(london, minuteLater),
              NoBreak("Now, at 12:01, the sun is 62.0\xC2\xB0 above the horizon: 98,600~lx on a surface facing it, "
                      "87,000~lx on level ground."));
}

// With the sun down the moon line says what the moon gives. While the sky is still handing the light
// over from the sun, the light's figure is not moonlight, so the line gives only where the handover
// ends, the most the night's moon gives; at full night it gives the moonlight itself, or says there
// is none. On a path where the moon never rises it says so at any hour of the night.
TEST(SkySunReadout, TheMoonLineGivesMoonlightNotTheHandover)
{
    SkySunNow dusk;
    dusk.Hours = 18.4167f;
    dusk.Sun = FlatSun(-6.3f);
    dusk.SunLux = 0.03f;
    dusk.NightLux = 45.6f;
    dusk.HandoverWeight = 0.8f;
    dusk.FullNightLux = 5.158f;
    EXPECT_EQ(SkySunNowLine(SkySunDay{}, dusk),
              "Now, at 18:25, the sun is 6.3\xC2\xB0 below the horizon: no direct sunlight reaches the ground.")
        << "0.03 lx is under the half-lux worth saying";
    EXPECT_EQ(SkyMoonNowLine(SkySunDay{}, dusk),
              NoBreak("Night is still falling. At full night the moon gives up to 5.2~lx on a surface facing it."))
        << "no live figure while the handover runs";

    // What the sky still gives of the set sun is its light carried on through twilight, as the card's
    // tooltip says.
    SkySunNow twilight = dusk;
    twilight.Sun = FlatSun(-3.8f);
    twilight.SunLux = 30.0f;
    EXPECT_EQ(SkySunNowLine(SkySunDay{}, twilight),
              NoBreak("Now, at 18:25, the sun is 3.8\xC2\xB0 below the horizon; through twilight its light gives "
                      "30.0~lx on a surface facing it."));

    SkySunNow hiddenMoon = dusk;
    hiddenMoon.FullNightLux = 0.0f;
    hiddenMoon.MoonHidden = true;
    EXPECT_EQ(SkyMoonNowLine(SkySunDay{}, hiddenMoon),
              "Night is still falling. At full night there is no moonlight: the moon is hidden.");

    SkySunNow lowMoon = dusk;
    lowMoon.FullNightLux = 0.001f;
    EXPECT_EQ(SkyMoonNowLine(SkySunDay{}, lowMoon),
              "Night is still falling. At full night the moon stays too low to light the scene.");

    SkySunNow sunUp = dusk;
    sunUp.Sun = FlatSun(0.5f);
    EXPECT_EQ(SkyMoonNowLine(SkySunDay{}, sunUp), "") << "nothing about the moon while the sun is up";

    SkySunNow night;
    night.Hours = 0.0f;
    night.Sun = FlatSun(-66.9f);
    night.SunLux = 0.0f;
    night.NightLux = 5.158f;
    night.HandoverWeight = 1.0f;
    night.FullNightLux = 5.158f;
    EXPECT_EQ(SkySunNowLine(SkySunDay{}, night),
              "Now, at 00:00, the sun is 66.9\xC2\xB0 below the horizon: no direct sunlight reaches the ground.");
    EXPECT_EQ(SkyMoonNowLine(SkySunDay{}, night), NoBreak("Moonlight now: 5.2~lx on a surface facing the moon."));

    SkySunNow midnight = night;
    midnight.Sun = FlatSun(-90.0f);
    EXPECT_EQ(SkySunNowLine(SkySunDay{}, midnight),
              "Now, at 00:00, the sun is directly below you (90.0\xC2\xB0 below the horizon) and gives no light.");

    SkySunNow moonless = night;
    moonless.NightLux = 0.0f;
    EXPECT_EQ(SkyMoonNowLine(SkySunDay{}, moonless), "The moon gives no light now.");
}

// With Auto Sun/Moon off the sun is placed by hand and the sky hands nothing to the moon, so there is
// no night to describe, whatever the handover figures read (they are 0 all night).
TEST(SkySunReadout, ASunPlacedByHandHasNoMoonLine)
{
    SkySunNow placedByHand;
    placedByHand.Hours = 0.0f;
    placedByHand.Sun = FlatSun(-30.0f);
    placedByHand.HandoverWeight = 0.0f;
    placedByHand.MidnightHandoverWeight = 0.0f;
    placedByHand.FullNightLux = 4.8f;
    placedByHand.HandsOverToMoon = false;
    EXPECT_EQ(SkyMoonNowLine(EarthDay(51.5f, Rendering::kMarchEquinoxDay, 100000.0f), placedByHand), "");
}

// Where the moon never rises, the card says so with no tie to the sun: the moon has its own
// declination. An Earth card says it of tonight, a Custom card of its path; under a still sun every
// hour is night, and there is no night to speak of apart from the day.
TEST(SkySunReadout, WhereTheMoonNeverRisesTheCardSaysSoInItsOwnWords)
{
    SkySunNow polarDusk;
    polarDusk.Hours = 18.4167f;
    polarDusk.Sun = FlatSun(-6.3f);
    polarDusk.HandoverWeight = 0.8f;
    polarDusk.MoonRises = false;
    SkySunNow polarMidnight = polarDusk;
    polarMidnight.Hours = 0.0f;
    polarMidnight.Sun = FlatSun(-38.4f);
    polarMidnight.HandoverWeight = 1.0f;

    const SkySunDay earth = EarthDay(75.0f, 355, 100000.0f);
    EXPECT_EQ(SkyMoonNowLine(earth, polarDusk), "The moon does not rise tonight, so there is no moonlight.");
    EXPECT_EQ(SkyMoonNowLine(earth, polarMidnight), "The moon does not rise tonight, so there is no moonlight.");

    SkySunDay custom = earth;
    custom.CustomPath = true;
    EXPECT_EQ(SkyMoonNowLine(custom, polarDusk), "The moon does not rise on this path: the night has no moonlight.");
    EXPECT_EQ(SkyMoonNowLine(custom, polarMidnight), "The moon does not rise on this path: the night has no moonlight.");

    SkySunDay still = custom;
    still.Kind = SkySunDayKind::StandsStill;
    EXPECT_EQ(SkyMoonNowLine(still, polarDusk), "The moon does not rise on this path: there is no moonlight.");
}

// While the sky hands the light over, the line says which way the night is going: the sun climbs from
// midnight to noon on every path, so before noon the night is lifting and after it falling. London
// at the equinox, 3.7 degrees below the horizon at 05:36 and again at 18:24.
TEST(SkySunReadout, TheHandoverSaysWhetherNightIsFallingOrLifting)
{
    const Components::SkyEnvironment london = EarthSky(51.5f, Rendering::kMarchEquinoxDay);
    const SkySunDay day = EarthDay(51.5f, Rendering::kMarchEquinoxDay, 100000.0f);

    const SkySunNow dawn = NightOnThePath(london, 5.6f, 100000.0f);
    ASSERT_NEAR(dawn.Sun.OverGround, -3.7f, 0.1f);
    ASSERT_GT(dawn.HandoverWeight, 0.0f);
    ASSERT_LT(dawn.HandoverWeight, 0.999f);
    ASSERT_GT(dawn.FullNightLux, 0.01f);
    EXPECT_EQ(SkyMoonNowLine(day, dawn),
              "Night is lifting. At full night the moon gives up to " + FormatLux(dawn.FullNightLux) +
                  " on a surface facing it.");

    const SkySunNow dusk = NightOnThePath(london, 18.4f, 100000.0f);
    ASSERT_NEAR(dusk.Sun.OverGround, dawn.Sun.OverGround, 0.01f) << "the matching hour after noon";
    EXPECT_EQ(SkyMoonNowLine(day, dusk),
              "Night is still falling. At full night the moon gives up to " + FormatLux(dusk.FullNightLux) +
                  " on a surface facing it.");
}

// The handover completes only with the sun about ten degrees under the horizon. Where the midnight
// sun stays above that, as at 60 degrees north at midsummer, full night never comes, and the card
// promises no full-night figure.
TEST(SkySunReadout, ANightThatNeverGetsFullyDarkSaysSo)
{
    const Components::SkyEnvironment north = EarthSky(60.0f, 172);
    const SkySunNow midnight = NightOnThePath(north, 0.0f, 100000.0f);
    ASSERT_LT(midnight.Sun.OverGround, 0.0f);
    ASSERT_GT(midnight.Sun.OverGround, -9.6f);
    ASSERT_LT(midnight.MidnightHandoverWeight, 0.999f);

    SkySunDay day = EarthDay(60.0f, 172, 100000.0f);
    EXPECT_EQ(SkyMoonNowLine(day, midnight), "It never gets fully dark tonight.");
    EXPECT_EQ(SkyMoonNowLine(day, NightOnThePath(north, 23.0f, 100000.0f)), "It never gets fully dark tonight.");
    day.CustomPath = true;
    EXPECT_EQ(SkyMoonNowLine(day, midnight), "It never gets fully dark on this path.");
}

// The time slider runs to 24:00 and the graph of the day labels its end 24:00: the card says the
// same, not 00:00.
TEST(SkySunReadout, TheDaysEndReadsAsItDoesUnderTheGraph)
{
    EXPECT_EQ(SolarClockText(0.0f), "00:00");
    EXPECT_EQ(SolarClockText(23.999f), "24:00");
    EXPECT_EQ(SolarClockText(24.0f), "24:00");

    SkySunNow now;
    now.Hours = 24.0f;
    now.Sun = FlatSun(-66.9f);
    now.HandoverWeight = 1.0f;
    EXPECT_EQ(SkySunNowLine(SkySunDay{}, now),
              "Now, at 24:00, the sun is 66.9\xC2\xB0 below the horizon: no direct sunlight reaches the ground.");
}

// Figures from 100 lux up are kept to three significant figures; below, one decimal from 1 lux and
// two under it. Grouped and joined to their unit by no-break spaces.
TEST(SkySunReadout, FiguresAreKeptToThreeSignificantFigures)
{
    EXPECT_EQ(FormatLux(98582.0f), NoBreak("98,600~lx"));
    EXPECT_EQ(FormatLux(36606.0f), NoBreak("36,600~lx"));
    EXPECT_EQ(FormatLux(100000.0f), NoBreak("100,000~lx"));
    EXPECT_EQ(FormatLux(99960.0f), NoBreak("100,000~lx")) << "rounding up across a power of ten";
    EXPECT_EQ(FormatLux(4564.0f), NoBreak("4,560~lx"));
    EXPECT_EQ(FormatLux(100.0f), NoBreak("100~lx"));
    EXPECT_EQ(FormatLux(45.64f), NoBreak("45.6~lx"));
    EXPECT_EQ(FormatLux(5.158f), NoBreak("5.2~lx"));
    EXPECT_EQ(FormatLux(0.71f), NoBreak("0.71~lx"));
}

// Polar day and polar night are plain sentences: what happens, the term in brackets, and the one
// figure that still describes the day. A Custom path, which has no seasons, says it of the path.
TEST(SkySunReadout, PolarDayAndPolarNightArePlainSentences)
{
    const SkySunDay polarDay = EarthDay(70.0f, 172, 100000.0f);
    EXPECT_EQ(SkySunDayLine(polarDay),
              "The sun does not set today (polar day). At its lowest, at midnight, it is 3.4\xC2\xB0 above the horizon.");
    EXPECT_NE(SkySunNoonLine(polarDay), "");

    const SkySunDay polarNight = EarthDay(70.0f, 355, 100000.0f);
    EXPECT_EQ(SkySunDayLine(polarNight), "The sun does not rise today (polar night).");
    EXPECT_EQ(SkySunNoonLine(polarNight), "At its highest, at noon, the sun is 3.4\xC2\xB0 below the horizon.")
        << "the noon line, which the card leaves out at 12:00";

    SkySunDay neverSets = polarDay;
    neverSets.CustomPath = true;
    EXPECT_EQ(SkySunDayLine(neverSets),
              "The sun never sets on this path. At its lowest, at midnight, it is 3.4\xC2\xB0 above the horizon.");
}

// A sun that grazes the horizon is "on the horizon", not "0.0° below the horizon": an axis 30 degrees
// up with a noon height of 120 puts the midnight sun exactly on it.
TEST(SkySunReadout, AGrazingSunIsOnTheHorizon)
{
    SkySunDay day;
    day.CustomPath = true;
    day.Kind = SkySunDayKind::NeverSets;
    day.DayLengthHours = 24.0f;
    day.NoonElevationDegrees = 60.0f;
    day.MidnightElevationDegrees = -0.00001f;
    EXPECT_EQ(SkySunDayLine(day), "The sun never sets on this path. At its lowest, at midnight, it is on the horizon.");
}

// An axis straight down with a noon height of 180: the sun circles along the horizon all day. The
// card says so once, not "12 h of daylight" from the degenerate sunrise equation, and the
// level-ground figure is "none" rather than 0.00 lx.
TEST(SkySunReadout, ASunOnTheHorizonAllDaySaysSo)
{
    SkySunDay edge;
    edge.CustomPath = true;
    edge.Kind = SkySunDayKind::CirclesAtOneHeight;
    edge.DayLengthHours = 12.0f;
    edge.NoonElevationDegrees = 0.00001f;
    edge.MidnightElevationDegrees = -0.00001f;
    edge.NoonLux = 4564.0f;
    EXPECT_EQ(SkySunDayLine(edge), "The sun stays on the horizon all day.");
    EXPECT_EQ(SkySunNoonLine(edge), "") << "the day line has said where the noon sun is";

    SkySunNow now;
    now.Hours = 12.0f;
    now.Sun = FlatSun(0.0001f);
    now.SunLux = 4564.0f;
    EXPECT_EQ(SkySunNowLine(edge, now),
              NoBreak("Now, at noon, the sun is on the horizon: 4,560~lx on a surface facing it, none on level ground."));
}

// A Custom path has no compass, so its noon sun is placed by its heading: the axis heading on the
// axis side, the opposite heading away from it, glossed at the four axes.
TEST(SkySunReadout, ACustomNoonIsPlacedByItsHeading)
{
    SkySunDay day;
    day.CustomPath = true;
    day.AxisHeadingDegrees = 60.0f;
    day.DayLengthHours = 10.0f;
    day.NoonElevationDegrees = 25.0f;
    day.NoonAzimuthDegrees = 180.0f;
    EXPECT_EQ(SkySunNoonLine(day), "At noon the sun is 25.0\xC2\xB0 above the horizon, at heading 240\xC2\xB0.");
    day.AxisHeadingDegrees = 0.0f;
    day.NoonAzimuthDegrees = 179.99998f;
    EXPECT_EQ(SkySunNoonLine(day),
              "At noon the sun is 25.0\xC2\xB0 above the horizon, at heading 180\xC2\xB0 (along\xC2\xA0\xE2\x80\x91" "Z).");
    day.NoonAzimuthDegrees = 0.0f;
    EXPECT_EQ(SkySunNoonLine(day),
              "At noon the sun is 25.0\xC2\xB0 above the horizon, at heading 0\xC2\xB0 (along\xC2\xA0+Z).");
}

// A vertical axis has no noon side: the sun circles at one height, said once.
TEST(SkySunReadout, AVerticalAxisCirclesAtOneHeight)
{
    SkySunDay day;
    day.CustomPath = true;
    day.Kind = SkySunDayKind::CirclesAtOneHeight;
    day.DayLengthHours = 24.0f;
    day.NoonElevationDegrees = 30.0f;
    day.MidnightElevationDegrees = 30.0f;
    EXPECT_EQ(SkySunDayLine(day), "The sun circles 30.0\xC2\xB0 above the horizon all day and never sets.");
    EXPECT_EQ(SkySunNoonLine(day), "");
    day.DayLengthHours = 0.0f;
    day.NoonElevationDegrees = -20.0f;
    day.MidnightElevationDegrees = -20.0f;
    EXPECT_EQ(SkySunDayLine(day), "The sun circles 20.0\xC2\xB0 below the horizon all day and never rises.");
}

// A noon height at either end of the axis's reach puts the sun on the axis, or straight opposite
// it: it does not circle, so the card says where it stands, not a lowest and a highest that are the
// same figure.
TEST(SkySunReadout, ASunOnItsAxisStandsStill)
{
    SkySunDay day;
    day.CustomPath = true;
    day.Kind = SkySunDayKind::StandsStill;
    day.DayLengthHours = 24.0f;
    day.NoonElevationDegrees = 60.0f;
    day.MidnightElevationDegrees = 60.0f;
    day.NoonAzimuthDegrees = 0.0f;
    day.NoonLux = 90000.0f;
    EXPECT_EQ(SkySunDayLine(day),
              "The sun stands still 60.0\xC2\xB0 above the horizon, at heading 0\xC2\xB0 (along\xC2\xA0+Z), all day.");
    EXPECT_EQ(SkySunNoonLine(day), "") << "the day line has said where the noon sun is";

    day.AxisHeadingDegrees = 60.0f;
    day.NoonAzimuthDegrees = 180.0f;
    day.NoonElevationDegrees = -20.0f;
    day.MidnightElevationDegrees = -20.0f;
    EXPECT_EQ(SkySunDayLine(day), "The sun stands still 20.0\xC2\xB0 below the horizon, at heading 240\xC2\xB0, all day.");

    day.AxisHeadingDegrees = 0.0f;
    day.NoonElevationDegrees = 0.0f;
    day.MidnightElevationDegrees = 0.0f;
    EXPECT_EQ(SkySunDayLine(day),
              "The sun stands still on the horizon, at heading 180\xC2\xB0 (along\xC2\xA0\xE2\x80\x91" "Z), all day.");

    day.NoonElevationDegrees = 90.0f;
    EXPECT_EQ(SkySunDayLine(day), "The sun stands straight overhead all day.");
    day.NoonElevationDegrees = -90.0f;
    EXPECT_EQ(SkySunDayLine(day), "The sun stands directly below you all day.");

    // The hour means nothing to a sun that does not move: the Now line gives what it delivers, not where.
    SkySunNow up;
    up.Hours = 9.0f;
    up.Sun = FlatSun(60.0f);
    up.SunLux = 90000.0f;
    EXPECT_EQ(SkySunNowLine(day, up), NoBreak("Now: 90,000~lx on a surface facing it, 77,900~lx on level ground."));
    SkySunNow below = up;
    below.Sun = FlatSun(-20.0f);
    below.SunLux = 0.0f;
    EXPECT_EQ(SkySunNowLine(day, below), "Now: no direct sunlight reaches the ground.");
    below.Sun = FlatSun(-2.0f);
    below.SunLux = 411.0f;
    EXPECT_EQ(SkySunNowLine(day, below),
              NoBreak("Now: through twilight the sun's light gives 411~lx on a surface facing it."));
}

// The day is read from the sky's own path: the readout words this reading and the overlay marks it.
TEST(SkySunReadout, TheDayIsReadFromTheSkysPath)
{
    Components::SkyEnvironment earth{};
    earth.Latitude = 51.5f;
    earth.DayOfYear = 172;
    EXPECT_EQ(Editor::ClassifySkySunDay(earth), SkySunDayKind::RisesAndSets);
    earth.Latitude = 75.0f;
    EXPECT_EQ(Editor::ClassifySkySunDay(earth), SkySunDayKind::NeverSets);
    earth.DayOfYear = 355;
    EXPECT_EQ(Editor::ClassifySkySunDay(earth), SkySunDayKind::NeverRises);
    earth.Latitude = 90.0f;
    EXPECT_EQ(Editor::ClassifySkySunDay(earth), SkySunDayKind::NeverRises) << "only a Custom axis circles at one height";

    const auto custom = [](float axisAltitude, float noonHeight) {
        Components::SkyEnvironment sky{};
        sky.SunPath = Components::SkySunPathKind::Custom;
        sky.CustomAxisAltitude = axisAltitude;
        sky.CustomNoonHeight = noonHeight;
        return Editor::ClassifySkySunDay(sky);
    };
    EXPECT_EQ(custom(30.0f, 60.0f), SkySunDayKind::RisesAndSets);
    EXPECT_EQ(custom(70.0f, 60.0f), SkySunDayKind::NeverSets);
    EXPECT_EQ(custom(75.0f, -8.43f), SkySunDayKind::NeverRises);
    EXPECT_EQ(custom(-90.0f, 180.0f), SkySunDayKind::CirclesAtOneHeight) << "along the horizon";
    EXPECT_EQ(custom(89.5f, 30.0f), SkySunDayKind::CirclesAtOneHeight);
    EXPECT_EQ(custom(0.0f, 0.0f), SkySunDayKind::StandsStill) << "on the horizon, opposite a level axis";
    EXPECT_EQ(custom(60.0f, 120.0f), SkySunDayKind::StandsStill) << "on the axis";
    EXPECT_EQ(custom(60.0f, 170.0f), SkySunDayKind::StandsStill) << "a stored height out of reach is used in reach";
    EXPECT_EQ(custom(90.0f, 90.0f), SkySunDayKind::StandsStill) << "overhead on a vertical axis";
    EXPECT_EQ(custom(60.0f, 119.0f), SkySunDayKind::NeverSets) << "a degree from the axis the sun circles it";
}

// The Height at noon caption: its side of the axis, the horizon at both ends, under the horizon
// beyond them, and nothing but "(overhead)" and "(below)" under a vertical axis, which has no sides.
// Each is short enough to stay on one line beside its number in the narrowest inspector.
TEST(SkySunReadout, TheNoonHeightCaptionFollowsTheAxis)
{
    EXPECT_EQ(NoonHeightCaption(-8.43f, 75.0f), "(below, far side)");
    EXPECT_EQ(NoonHeightCaption(200.0f, -30.0f), "(below, axis side)");
    EXPECT_EQ(NoonHeightCaption(-20.0f, 90.0f), "(below)");
    EXPECT_EQ(NoonHeightCaption(200.0f, -90.0f), "(below)") << "straight down has no axis side";
    EXPECT_EQ(NoonHeightCaption(90.0f, 0.0f), "(overhead)");
    EXPECT_EQ(NoonHeightCaption(25.0f, 70.0f), "(far side)");
    EXPECT_EQ(NoonHeightCaption(120.0f, 30.0f), "(axis side)");
    EXPECT_EQ(NoonHeightCaption(0.0f, 0.0f), "(horizon, far side)");
    EXPECT_EQ(NoonHeightCaption(180.0f, -90.0f + 2.0f), "(horizon, axis side)");
    EXPECT_EQ(NoonHeightCaption(30.0f, 90.0f), "");
    EXPECT_EQ(NoonHeightCaption(30.0f, 89.2f), "") << "within about a degree of vertical";
    EXPECT_EQ(NoonHeightCaption(90.0f, 90.0f), "(overhead)");
}

// Text wraps at a space and after an ordinary hyphen, so an axis gloss is held together: a no-break
// space after "along" and a non-breaking hyphen for the minus. "(along -Z)" stays on one line, in a
// caption or in the card.
TEST(SkySunReadout, AnAxisGlossIsOneUnit)
{
    for (const float heading : {0.0f, 90.0f, 180.0f, 270.0f})
    {
        const std::string caption = HeadingCaption(heading);
        ASSERT_FALSE(caption.empty()) << heading;
        EXPECT_EQ(caption.find('-'), std::string::npos) << caption;
        EXPECT_EQ(caption.find(' '), std::string::npos) << caption;
    }
    EXPECT_EQ(HeadingCaption(180.0f), "(along\xC2\xA0\xE2\x80\x91" "Z)");
    EXPECT_EQ(HeadingCaption(270.0f), "(along\xC2\xA0\xE2\x80\x91" "X)");
}

TEST(SkySunReadout, WhyTheSkyLightsNothing)
{
    EXPECT_EQ(SkySunNotDrivingLine(SkySunNotDriving::DriveOff, "Sun"),
              "The sky is not lighting the scene: turn on Time -> Light Source below to let it move and color "
              "\"Sun\".");
    EXPECT_EQ(SkySunNotDrivingLine(SkySunNotDriving::LightHasParent, "Sun"),
              "The sky cannot move \"Sun\": it has a parent, and the sky can only move a light that has none.");
    EXPECT_EQ(SkySunNotDrivingLine(SkySunNotDriving::NotLinked, "Sun"),
              "The sky is not lighting the scene: link \"Sun\" as the Sun Light above to let it move and color "
              "that light.");
}

// The readout is one info card of the shared kind, styled by the card's own sheet: it carries the
// card class and its lines the card's text class, it stays visible when "Show Info Cards" is off
// (it is live data, not an explanation), and a line with nothing to say is hidden.
TEST(SkySunReadout, TheCardIsAnAlwaysVisibleInfoCardWithALinePerFigure)
{
    auto& appearance = Editor::InfoCardAppearanceSettings::Get();
    const bool cardsWereVisible = appearance.GetCardsVisible();
    appearance.SetCardsVisible(false);

    UIElement parent;
    SkySunReadoutCard card(&parent);
    appearance.SetCardsVisible(cardsWereVisible);

    ASSERT_EQ(parent.GetChildren().size(), 1u);
    const UIElement* element = card.GetCard();
    ASSERT_EQ(element, parent.GetChildren()[0].get());
    EXPECT_TRUE(element->HasClass("editor-info-card"));
    EXPECT_TRUE(element->HasClass(EditorUI::kInfoCardAlwaysVisibleClass));
    EXPECT_FALSE(element->HasClass(EditorUI::kInfoCardOffClass));
    EXPECT_FALSE(element->GetTooltip().empty()) << "the card explains solar time and what its figures include";

    SkySunReadoutLines lines;
    lines.Day = "Sunrise 06:00 and sunset 18:00: 12 h 0 min of daylight.";
    lines.Noon = "At noon the sun is straight overhead.";
    lines.Now = "Now, at 12:00, the sun is 90.0\xC2\xB0 above the horizon.";
    card.Show(lines);

    const std::vector<const Label*> shown = CardLines(*element);
    ASSERT_EQ(shown.size(), 4u);
    const std::string expected[] = {lines.Day, lines.Noon, lines.Now, ""};
    for (size_t i = 0; i < shown.size(); ++i)
    {
        EXPECT_TRUE(shown[i]->HasClass("editor-info-card-text")) << i;
        EXPECT_EQ(shown[i]->GetText(), expected[i]) << i;
        EXPECT_EQ(shown[i]->HasClass("hidden"), expected[i].empty()) << i;
    }

    lines.Moon = "Moonlight now: 5.1 lx on a surface facing the moon.";
    card.Show(lines);
    EXPECT_FALSE(CardLines(*element)[3]->HasClass("hidden"));
}

// The card's tooltip is the only place the readout says its times are solar time, so resting the
// pointer on any line of the card has to bring it up: the line under the pointer has no tooltip of
// its own, and the card's answers for it.
TEST(SkySunReadout, RestingThePointerOnALineOfTheCardShowsTheCardsTooltip)
{
    auto root = std::make_unique<UIElement>();
    SkySunReadoutCard card(root.get());
    SkySunReadoutLines lines;
    lines.Day = "Sunrise 06:00 and sunset 18:00: 12 h of daylight.";
    lines.Noon = "At noon the sun is straight overhead.";
    card.Show(lines);
    UIElement* element = card.GetCard();

    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {"Assets/UI/theme/core.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;
    ASSERT_GT(element->GetLayoutWidth(), 0.0f);
    ASSERT_GT(element->GetLayoutHeight(), 0.0f);

    const UIElement* noonLine = element->GetChildren()[1].get();
    ASSERT_GT(noonLine->GetLayoutHeight(), 0.0f);
    fixture.Ui->OnMouseMove(noonLine->GetLayoutX() + 0.5f * noonLine->GetLayoutWidth(),
                            noonLine->GetLayoutY() + 0.5f * noonLine->GetLayoutHeight());
    // A second of frames: past the hover delay, and the frame the bubble takes to measure its text.
    constexpr int kFrames = 60;
    constexpr float kFrameSeconds = 1.0f / 60.0f;
    for (int i = 0; i < kFrames; ++i)
        fixture.Ui->Update(kFrameSeconds, /*interactive=*/true);

    const UIElement* hovered = fixture.Ui->GetHoveredElement();
    ASSERT_NE(hovered, nullptr);
    EXPECT_TRUE(hovered == noonLine || hovered == element) << "the pointer rests on the card";

    UIElement* uiRoot = fixture.Ui->GetRootElement();
    const auto* bubbleText = dynamic_cast<const Label*>(uiRoot->FindById("ui-tooltip-text"_sid));
    ASSERT_NE(bubbleText, nullptr) << "no tooltip was brought up";
    EXPECT_EQ(bubbleText->GetText(), element->GetTooltip());
    EXPECT_NE(bubbleText->GetText().find("solar time"), std::string::npos);
    const UIElement* bubble = uiRoot->FindById("ui-tooltip"_sid);
    ASSERT_NE(bubble, nullptr);
    EXPECT_GE(bubble->GetLayoutX(), 0.0f) << "the bubble is on screen, not parked";
    EXPECT_GT(bubble->GetLayoutWidth(), 0.0f);
}


namespace
{
constexpr float kClearSunLux = 100000.0f;
// The camera 82 m over a 2 km planet, as in scene P-2: the horizon it sees dips 16.1 degrees.
constexpr float kPlanetRadius = 2000.0f;
constexpr float kCameraFromCenter = 2082.0f;

Rendering::SkyPlanet PlanetP2()
{
    Rendering::SkyPlanet planet;
    planet.Center = Mathematics::WorldPosition{};
    planet.Radius = kPlanetRadius;
    planet.Spherical = true;
    return planet;
}

// The flat world with the camera on its ground: no horizon dip.
Rendering::SkyPlanet FlatWorld()
{
    return Rendering::SkyPlanet{};
}

Mathematics::Vector3 OnFlatGround()
{
    return Mathematics::Vector3(0.0f, 0.0f, 0.0f);
}

Components::SkyEnvironment SkyAt(float latitude, float hours)
{
    Components::SkyEnvironment sky{};
    sky.Latitude = latitude;
    sky.DayOfYear = Rendering::kMarchEquinoxDay;
    sky.TimeOfDayHours = hours;
    return sky;
}

// `sky` with its light from the illuminance curve. Under the physical source a sun two degrees under the
// horizon gives under a millilux; the curve carries its light on through twilight.
Components::SkyEnvironment UnderTheCurve(Components::SkyEnvironment sky)
{
    sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Curve;
    return sky;
}

// A Custom path whose sun stands still at `elevationDegrees` (on its axis, or opposite it below the
// horizon), the hour at `hours`.
Components::SkyEnvironment StillSkyAt(float elevationDegrees, float hours)
{
    Components::SkyEnvironment sky{};
    sky.SunPath = Components::SkySunPathKind::Custom;
    sky.CustomAxisAltitude = elevationDegrees >= 0.0f ? elevationDegrees : -elevationDegrees;
    sky.CustomNoonHeight = elevationDegrees >= 0.0f ? 180.0f - elevationDegrees : elevationDegrees;
    sky.TimeOfDayHours = hours;
    return sky;
}

// The card's day, as the card describes it for `sky`.
SkySunDay DayOf(const Components::SkyEnvironment& sky)
{
    const Rendering::SolarPathAngles angles = Components::SkySunPath::PathAngles(sky);
    SkySunDay day;
    day.CustomPath = sky.SunPath == Components::SkySunPathKind::Custom;
    day.Kind = Editor::ClassifySkySunDay(sky);
    day.AxisHeadingDegrees = sky.CustomAxisHeading;
    day.DayLengthHours = Rendering::SolarDayLengthHours(angles);
    day.NoonElevationDegrees = Rendering::SolarNoonElevationDegrees(angles);
    day.MidnightElevationDegrees = Rendering::SolarMidnightElevationDegrees(angles);
    day.NoonAzimuthDegrees = Rendering::SolarPositionAtHour(Rendering::MakeSolarFrame(angles), 12.0f).AzimuthDegrees;
    day.NoonLux = Components::SkySunPath::DrivenSunShareLux(sky, day.NoonElevationDegrees, kClearSunLux, 12.0f);
    return day;
}

// What the card shows for `sky` with the main camera at `camera` over `planet`, every figure made the
// way the sky makes it: the auto sun and moon placed by the hour, the sun state in the horizon frame of
// the ground under the camera, published through the sky feature and read back by the card.
struct CardNow
{
    SkySunNow Now;
    std::string NowLine;
    std::string MoonLine;
    std::string DayLine;
    std::string NoonLine;
};

CardNow CardAt(const Components::SkyEnvironment& sky, const Rendering::SkyPlanet& planet,
               const Mathematics::Vector3& camera, float deliveredLux)
{
    const Rendering::SolarFrame frame = Rendering::MakeSolarFrame(Components::SkySunPath::PathAngles(sky));
    Rendering::SkySettings settings{};
    settings.timeOfDayHours = sky.TimeOfDayHours;
    settings.moonArcPosition = sky.MoonArcPosition;
    settings.planet = planet;
    Rendering::SkySystemState state{};
    Rendering::ComputeSimpleSunMoon(settings, Rendering::SkySystemConfig{}, frame, state);
    settings.scatteringSunDir = state.sunDirWS;
    const Rendering::SkyPlanetEye eye =
        Rendering::ResolveSkyPlanetEye(Mathematics::WorldPosition::FromVector3(camera), planet);
    const Rendering::SkySunState sunState = Rendering::ComputeSkySunState(
        frame, Rendering::SkyHorizonDirection(state.sunDirWS, eye.Up),
        Rendering::SkyHorizonDirection(state.moonDirWS, eye.Up), settings.moonArcPosition, eye.Altitude, planet.Radius);
    Engine::Renderer::SkyRenderFeature feature;
    feature.SetSettings(settings, sunState);

    CardNow card;
    const std::optional<SkySunNowPosition> sun = ReadSkySunNowPosition(&feature);
    if (!sun)
        return card;
    card.Now = ComputeSkySunNow(sky, *sun, kClearSunLux, deliveredLux);
    SkySunDay day = DayOf(sky);
    day.AtThePlanetsTop = SkyIsOverAPlanet(&feature);
    card.NowLine = SkySunNowLine(day, card.Now);
    card.MoonLine = SkyMoonNowLine(day, card.Now);
    card.DayLine = SkySunDayLine(day);
    card.NoonLine = SkySunNoonLine(day);
    return card;
}

// The light on level ground under the camera, as the card writes it.
std::string LevelGround(const SkySunNow& now)
{
    return FormatLux(now.SunLux * std::sin(Mathematics::ToRadians(now.Sun.OverGround)));
}

Mathematics::Vector3 PlanetsTop()
{
    return Mathematics::Vector3(0.0f, kCameraFromCenter, 0.0f);
}

Mathematics::Vector3 FarSide()
{
    return Mathematics::Vector3(0.0f, -kCameraFromCenter, 0.0f);
}

// On the +X side: at the sky's noon the terminator runs under the camera.
Mathematics::Vector3 OnTheTerminator()
{
    return Mathematics::Vector3(kCameraFromCenter, 0.0f, 0.0f);
}

// Halfway down the -X side, off the top's meridian (the YZ plane): its sun at the sky's noon is to the east.
Mathematics::Vector3 OffTheMeridian()
{
    const float leg = kCameraFromCenter * std::sqrt(0.5f);
    return Mathematics::Vector3(-leg, leg, 0.0f);
}

// The sun one degree under the horizon, as the illuminance curve still lights it.
constexpr float kTwilightHours = 18.0f + 1.0f / 15.0f;
} // namespace

// The card reads where the sun stands from the sky's state: the height over the horizon the camera sees,
// as the Day Cycle window shows it, the height over the ground under the camera, the light the sky
// drives over world +Y, and the bearing at the camera's site.
TEST(SkySunReadout, TheNowHeightIsTheSunOverTheHorizonAndTheLightKeepsItsOwn)
{
    Engine::Renderer::SkyRenderFeature sky;
    EXPECT_FALSE(ReadSkySunNowPosition(nullptr).has_value());
    EXPECT_FALSE(ReadSkySunNowPosition(&sky).has_value()) << "no sky drawn";

    Rendering::SkySettings lightAtNoon{};
    lightAtNoon.scatteringSunDir = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    Rendering::SkySunState underTheGround{};
    underTheGround.SunElevation = Mathematics::ToRadians(-90.0f);
    underTheGround.SunApparentElevation = Mathematics::ToRadians(-88.0f);
    underTheGround.SunAzimuth = Mathematics::ToRadians(270.0f);
    sky.SetSettings(lightAtNoon, underTheGround);
    const std::optional<SkySunNowPosition> sun = ReadSkySunNowPosition(&sky);
    ASSERT_TRUE(sun.has_value());
    EXPECT_NEAR(sun->OverHorizon, -88.0f, 1e-3f) << "the apparent height, as the Day Cycle window";
    EXPECT_NEAR(sun->OverGround, -90.0f, 1e-3f) << "the height over the level ground";
    EXPECT_NEAR(sun->DrivenLight, 90.0f, 1e-3f);
    EXPECT_NEAR(sun->Bearing, 270.0f, 1e-3f);
}

// On a planet's far side at the sky's noon the light still delivers the noon sun: the card gives that
// light to the sun, with no night share and no hand-over to the moon.
TEST(SkySunReadout, OnAPlanetsFarSideTheLightAtNoonHasNoNightShare)
{
    const Components::SkyEnvironment sky = SkyAt(0.0f, 12.0f);
    const float noonLux = Components::SkySunPath::DrivenSunShareLux(sky, 90.0f, kClearSunLux, 12.0f);
    const SkySunNow now = CardAt(sky, PlanetP2(), FarSide(), noonLux).Now;
    EXPECT_NEAR(now.Sun.OverGround, -90.0f, 1e-3f);
    EXPECT_NEAR(now.SunLux, noonLux, 1e-3f * noonLux);
    EXPECT_EQ(now.NightLux, 0.0f);
    EXPECT_EQ(now.HandoverWeight, 0.0f);
}

// Row R1: a still sun up where the camera stands, and the same height at the planet's top: the day line
// has said where it stands, so the line gives what it delivers.
TEST(SkySunReadout, CaseR1AStillSunUpGivesItsFigures)
{
    const CardNow card = CardAt(StillSkyAt(60.0f, 9.0f), FlatWorld(), OnFlatGround(), 0.0f);
    ASSERT_EQ(DayOf(StillSkyAt(60.0f, 9.0f)).Kind, SkySunDayKind::StandsStill);
    ASSERT_NEAR(card.Now.Sun.OverGround, 60.0f, 0.01f);
    EXPECT_EQ(card.NowLine, "Now: " + FormatLux(card.Now.SunLux) + " on a surface facing it, " +
                                LevelGround(card.Now) + " on level ground.");
}

// Row R2: a still sun just under the horizon, its light carried on through twilight.
TEST(SkySunReadout, CaseR2AStillSunInTwilightGivesItsTwilight)
{
    const CardNow card = CardAt(UnderTheCurve(StillSkyAt(-2.0f, 9.0f)), FlatWorld(), OnFlatGround(), 0.0f);
    ASSERT_EQ(DayOf(StillSkyAt(-2.0f, 9.0f)).Kind, SkySunDayKind::StandsStill);
    ASSERT_NEAR(card.Now.Sun.OverGround, -2.0f, 0.01f);
    ASSERT_GE(card.Now.SunLux, 0.5f);
    EXPECT_EQ(card.NowLine,
              "Now: through twilight the sun's light gives " + FormatLux(card.Now.SunLux) + " on a surface facing it.");
}

// Row R3: a still sun under the twilight floor gives nothing.
TEST(SkySunReadout, CaseR3AStillSunUnderTwilightGivesNothing)
{
    const CardNow card = CardAt(StillSkyAt(-20.0f, 9.0f), FlatWorld(), OnFlatGround(), 0.0f);
    ASSERT_EQ(DayOf(StillSkyAt(-20.0f, 9.0f)).Kind, SkySunDayKind::StandsStill);
    EXPECT_EQ(card.NowLine, "Now: no direct sunlight reaches the ground.");
}

// Row R4: the sun on or above the horizon the camera sees, its figures facing it and on the ground under
// the camera. "Straight overhead" is the sun over that ground; the noon side is read at the camera's site.
TEST(SkySunReadout, CaseR4ASunUpForTheCameraGivesItsFigures)
{
    const CardNow london = CardAt(SkyAt(51.5f, 12.0f), FlatWorld(), OnFlatGround(), 0.0f);
    EXPECT_EQ(london.NowLine, "Now, at noon, the sun is 38.5\xC2\xB0 above the horizon, to the south: " +
                                  FormatLux(london.Now.SunLux) + " on a surface facing it, " +
                                  LevelGround(london.Now) + " on level ground.")
        << "a flat world at noon: main's sentence";

    const CardNow top = CardAt(SkyAt(0.0f, 12.0f), PlanetP2(), PlanetsTop(), 0.0f);
    const std::string topLux = FormatLux(top.Now.SunLux);
    EXPECT_EQ(top.NowLine,
              "Now, at noon, the sun is straight overhead: " + topLux + " on a surface facing it, " + topLux +
                  " on level ground.")
        << "over the planet's top the level ground gets the facing figure";

    const CardNow nearZenith = CardAt(SkyAt(0.0f, 12.0f + 2.0f / 3.0f), PlanetP2(), PlanetsTop(), 0.0f);
    ASSERT_GT(nearZenith.Now.Sun.OverHorizon, 90.0f) << "the dipped horizon puts the sun past 90 degrees";
    EXPECT_EQ(nearZenith.NowLine, "Now, at 12:40, the sun is 10.0\xC2\xB0 from straight overhead: " +
                                      FormatLux(nearZenith.Now.SunLux) + " on a surface facing it, " +
                                      LevelGround(nearZenith.Now) + " on level ground.");

    const CardNow offMeridian = CardAt(SkyAt(0.0f, 12.0f), PlanetP2(), OffTheMeridian(), 0.0f);
    EXPECT_EQ(offMeridian.NowLine, "Now, at noon, the sun is 61.1\xC2\xB0 above the horizon, to the east: " +
                                       FormatLux(offMeridian.Now.SunLux) + " on a surface facing it, " +
                                       LevelGround(offMeridian.Now) + " on level ground.");

    const CardNow terminator = CardAt(SkyAt(0.0f, 12.0f), PlanetP2(), OnTheTerminator(), 0.0f);
    EXPECT_EQ(terminator.NowLine, "Now, at noon, the sun is 16.1\xC2\xB0 above the horizon, to the west: " +
                                      FormatLux(terminator.Now.SunLux) +
                                      " on a surface facing it, none on level ground.");
}

// Row R5: the sun stands over the camera, but the light the sky drives is in the night of the planet's
// top: the line says that the sun gives no light here, and where the sun stands at the top.
TEST(SkySunReadout, CaseR5ASunUpWhileTheLightIsInTheTopsNightGivesNoLight)
{
    const CardNow card = CardAt(SkyAt(0.0f, 0.0f), PlanetP2(), FarSide(), 0.25f);
    EXPECT_EQ(card.NowLine, "Now, at 00:00, the sun is straight overhead but gives no light here: at the planet's "
                            "top (+Y), where the hour is the sky's Time of Day, it is straight below.");
    EXPECT_EQ(card.MoonLine, NoBreak("At the planet's top (+Y), moonlight now: 0.25~lx on a surface facing the moon."));

    // Over the top, 82 m up, the dipped horizon lifts a sun the light has handed to its night.
    const CardNow overTheTop = CardAt(SkyAt(0.0f, 18.0f + 10.0f / 15.0f), PlanetP2(), PlanetsTop(), 0.0f);
    EXPECT_EQ(overTheTop.NowLine, "Now, at 18:40, the sun is 6.1\xC2\xB0 above the horizon but gives no light: over the "
                                  "ground under you it is 10.0\xC2\xB0 below the horizon.");
    const CardNow underTheCurve =
        CardAt(UnderTheCurve(SkyAt(0.0f, 18.0f + 2.0f / 15.0f)), PlanetP2(), PlanetsTop(), 0.0f);
    ASSERT_LT(underTheCurve.Now.SunLux, 0.5f);
    EXPECT_EQ(underTheCurve.NowLine, "Now, at 18:08, the sun is 14.1\xC2\xB0 above the horizon but gives no light: "
                                     "over the ground under you it is 2.0\xC2\xB0 below the horizon.");

    // On a flat world 10 km up the dip lifts the sun as well.
    const CardNow flatHigh =
        CardAt(SkyAt(0.0f, 18.0f + 2.5f / 15.0f), FlatWorld(), Mathematics::Vector3(0.0f, 10000.0f, 0.0f), 0.0f);
    ASSERT_LT(flatHigh.Now.SunLux, 0.5f);
    EXPECT_EQ(flatHigh.NowLine, "Now, at 18:10, the sun is 0.7\xC2\xB0 above the horizon but gives no light: over the "
                                "ground under you it is 2.5\xC2\xB0 below the horizon.");
}

// The still sun's rows. Where the day line has said where it stands and the camera stands at the path's
// site, the line gives what the sun delivers (R1 to R3). A still sun the dip lifts into view while the
// light is in its night, and a still sun seen away from the top, take the moving sun's rows with the lead
// "Now the sun is".
TEST(SkySunReadout, CaseStillTheStillSunTakesTheRowsOfItsPlace)
{
    ASSERT_EQ(DayOf(StillSkyAt(-3.0f, 9.0f)).Kind, SkySunDayKind::StandsStill);
    const Mathematics::Vector3 flatHigh(0.0f, 10000.0f, 0.0f);
    const CardNow liftedFlat = CardAt(StillSkyAt(-3.0f, 9.0f), FlatWorld(), flatHigh, 0.0f);
    ASSERT_LT(liftedFlat.Now.SunLux, 0.5f);
    EXPECT_EQ(liftedFlat.NowLine, "Now the sun is 0.2\xC2\xB0 above the horizon but gives no light: over the ground "
                                  "under you it is 3.0\xC2\xB0 below the horizon.")
        << "R5, the light in its night, the top the same";
    const CardNow liftedTop = CardAt(StillSkyAt(-10.0f, 9.0f), PlanetP2(), PlanetsTop(), 0.0f);
    EXPECT_EQ(liftedTop.NowLine, "Now the sun is 6.1\xC2\xB0 above the horizon but gives no light: over the ground "
                                 "under you it is 10.0\xC2\xB0 below the horizon.");

    const CardNow liftedTwilight = CardAt(StillSkyAt(-1.0f, 9.0f), FlatWorld(), flatHigh, 0.0f);
    ASSERT_GE(liftedTwilight.Now.SunLux, 0.5f);
    EXPECT_EQ(liftedTwilight.NowLine, "Now: " + FormatLux(liftedTwilight.Now.SunLux) +
                                          " on a surface facing it, none on level ground.")
        << "R1: the dip lifts a still sun in twilight, and its light reaches a surface facing it";

    const CardNow offTheTop = CardAt(StillSkyAt(60.0f, 9.0f), PlanetP2(), OffTheMeridian(), 0.0f);
    ASSERT_NEAR(offTheTop.Now.Sun.OverGround, 37.76f, 0.05f);
    EXPECT_EQ(offTheTop.NowLine, "Now the sun is 53.9\xC2\xB0 above the horizon: " + FormatLux(offTheTop.Now.SunLux) +
                                     " on a surface facing it, " + LevelGround(offTheTop.Now) + " on level ground.")
        << "R4 away from the top";

    const CardNow nightOverhead = CardAt(StillSkyAt(-90.0f, 9.0f), PlanetP2(), FarSide(), 0.0f);
    EXPECT_EQ(nightOverhead.NowLine, "Now the sun is straight overhead but gives no light here: at the planet's top "
                                     "(+Y), where the hour is the sky's Time of Day, it is straight below.")
        << "R5 away from the top";

    const CardNow underfoot = CardAt(StillSkyAt(-30.0f, 9.0f), PlanetP2(), Mathematics::Vector3(0.0f, 1041.0f, 1803.1f), 0.0f);
    ASSERT_LT(underfoot.Now.Sun.OverGround, -89.95f);
    EXPECT_EQ(underfoot.NowLine, "Now the sun is directly below you (73.9\xC2\xB0 below the horizon) and gives no light.")
        << "R6 away from the top";

    const CardNow down = CardAt(StillSkyAt(-30.0f, 9.0f), PlanetP2(), Mathematics::Vector3(0.0f, 1472.2f, 1472.2f), 0.0f);
    ASSERT_NEAR(down.Now.Sun.OverGround, -75.0f, 0.05f);
    EXPECT_EQ(down.NowLine, "Now the sun is 58.9\xC2\xB0 below the horizon: no direct sunlight reaches the ground.")
        << "R8 away from the top";
}

// Row R6: the sun straight under the ground under the camera, and no light where the sky keeps its hour.
TEST(SkySunReadout, CaseR6ASunDirectlyBelowGivesNoLight)
{
    EXPECT_EQ(CardAt(SkyAt(0.0f, 0.0f), FlatWorld(), OnFlatGround(), 0.0f).NowLine,
              "Now, at 00:00, the sun is directly below you (90.0\xC2\xB0 below the horizon) and gives no light.");
    EXPECT_EQ(CardAt(SkyAt(0.0f, 0.0f), PlanetP2(), PlanetsTop(), 0.0f).NowLine,
              "Now, at 00:00, the sun is directly below you (73.9\xC2\xB0 below the horizon) and gives no light.");
}

// Row R7: the sun just under the horizon at the place the sky keeps its hour, its light carried on
// through twilight.
TEST(SkySunReadout, CaseR7ASetSunGivesItsTwilight)
{
    const CardNow card = CardAt(UnderTheCurve(SkyAt(0.0f, kTwilightHours)), FlatWorld(), OnFlatGround(), 0.0f);
    ASSERT_GE(card.Now.SunLux, 0.5f);
    EXPECT_EQ(card.NowLine, "Now, at 18:04, the sun is 1.0\xC2\xB0 below the horizon; through twilight its light gives " +
                                FormatLux(card.Now.SunLux) + " on a surface facing it.");
}

// Row R8: the sun under the horizon and the light giving nothing of it, anywhere.
TEST(SkySunReadout, CaseR8ASunUnderTwilightGivesNothing)
{
    EXPECT_EQ(CardAt(SkyAt(0.0f, 21.0f), FlatWorld(), OnFlatGround(), 0.0f).NowLine,
              "Now, at 21:00, the sun is 45.0\xC2\xB0 below the horizon: no direct sunlight reaches the ground.");
    EXPECT_EQ(CardAt(SkyAt(0.0f, 22.0f), PlanetP2(), OnTheTerminator(), 0.0f).NowLine,
              "Now, at 22:00, the sun is 13.9\xC2\xB0 below the horizon: no direct sunlight reaches the ground.");
}

// Row R9: the sun under the camera's horizon while the light shines at the planet's top. The line says
// that no sunlight reaches the ground here, then where the sun stands at the top and what it gives
// there: by day, through twilight, and for a still sun.
TEST(SkySunReadout, CaseR9OnTheFarSideTheLineNamesWhereTheLightShines)
{
    const char* const kTop = "At the planet's top (+Y), where the hour is the sky's Time of Day, the sun is ";
    const CardNow noon = CardAt(SkyAt(0.0f, 12.0f), PlanetP2(), FarSide(), 0.0f);
    EXPECT_EQ(noon.NowLine, "Now, at noon, the sun is directly below you (73.9\xC2\xB0 below the horizon): no direct "
                            "sunlight reaches the ground here. " +
                                std::string(kTop) + "straight overhead and gives " + FormatLux(noon.Now.SunLux) +
                                " on a surface facing it.");
    EXPECT_EQ(noon.MoonLine, "") << "the light's night has not begun";

    const CardNow afternoon = CardAt(SkyAt(0.0f, 15.0f), PlanetP2(), FarSide(), 0.0f);
    EXPECT_EQ(afternoon.NowLine, "Now, at 15:00, the sun is 28.9\xC2\xB0 below the horizon: no direct sunlight reaches "
                                 "the ground here. " +
                                     std::string(kTop) + "45.0\xC2\xB0 above the horizon and gives " +
                                     FormatLux(afternoon.Now.SunLux) + " on a surface facing it.");

    const CardNow twilight = CardAt(UnderTheCurve(SkyAt(0.0f, kTwilightHours)), PlanetP2(), OnTheTerminator(), 0.0f);
    ASSERT_GE(twilight.Now.SunLux, 0.5f);
    EXPECT_EQ(twilight.NowLine, "Now, at 18:04, the sun is 72.9\xC2\xB0 below the horizon: no direct sunlight reaches "
                                "the ground here. " +
                                    std::string(kTop) + "1.0\xC2\xB0 below the horizon and through twilight its light "
                                    "gives " + FormatLux(twilight.Now.SunLux) + " on a surface facing it.");

    const CardNow still = CardAt(StillSkyAt(90.0f, 9.0f), PlanetP2(), FarSide(), 0.0f);
    ASSERT_EQ(DayOf(StillSkyAt(90.0f, 9.0f)).Kind, SkySunDayKind::StandsStill);
    EXPECT_EQ(still.NowLine, "Now the sun is directly below you (73.9\xC2\xB0 below the horizon): no direct sunlight "
                             "reaches the ground here. " +
                                 std::string(kTop) + "straight overhead and gives " + FormatLux(still.Now.SunLux) +
                                 " on a surface facing it.");
}

// On a planet the Day and Noon lines and the "Over the day" graph give the day at the planet's top, and
// open by naming it; the same at the top and on the far side. On a flat world they keep their words.
TEST(SkySunReadout, OnAPlanetTheDayLinesNameThePlanetsTop)
{
    for (const Mathematics::Vector3& place : {PlanetsTop(), FarSide()})
    {
        const CardNow card = CardAt(SkyAt(0.0f, 15.0f), PlanetP2(), place, 0.0f);
        EXPECT_EQ(card.DayLine, NoBreak("At the planet's top (+Y), sunrise 06:00 and sunset 18:00: 12~h of daylight."));
        EXPECT_EQ(card.NoonLine, "At the planet's top (+Y), at noon the sun is straight overhead and gives " +
                                     FormatLux(Components::SkySunPath::DrivenSunShareLux(SkyAt(0.0f, 15.0f), 90.0f,
                                                                                         kClearSunLux, 12.0f)) +
                                     " on a surface facing it.");
    }
    EXPECT_EQ(CardAt(StillSkyAt(-90.0f, 9.0f), PlanetP2(), FarSide(), 0.0f).DayLine,
              "At the planet's top (+Y), the sun stands straight below all day.")
        << "a line that names the top says no \"you\"";
    // A crescent (arc 0.1) under a sun straight below stands 54 degrees under the horizon all day.
    Components::SkyEnvironment crescentBelow = StillSkyAt(-90.0f, 9.0f);
    crescentBelow.MoonArcPosition = 0.1f;
    EXPECT_EQ(CardAt(crescentBelow, PlanetP2(), FarSide(), 0.0f).MoonLine,
              "At the planet's top (+Y), the moon does not rise on this path: there is no moonlight.")
        << "the moon line speaks of the top's night, and says so";
    EXPECT_EQ(CardAt(StillSkyAt(-90.0f, 9.0f), FlatWorld(), OnFlatGround(), 0.0f).DayLine,
              "The sun stands directly below you all day.");
    const CardNow flat = CardAt(SkyAt(0.0f, 15.0f), FlatWorld(), OnFlatGround(), 0.0f);
    EXPECT_EQ(flat.DayLine, NoBreak("Sunrise 06:00 and sunset 18:00: 12~h of daylight."));
    EXPECT_EQ(flat.NoonLine.rfind("At noon the sun is straight overhead and gives ", 0), 0u) << flat.NoonLine;

    EXPECT_EQ(SkySunOverTheDayLabel(true), "Over the day at the planet's top (+Y)");
    EXPECT_EQ(SkySunOverTheDayLabel(false), "Over the day");
    EXPECT_FALSE(SkyIsOverAPlanet(nullptr));
    Engine::Renderer::SkyRenderFeature sky;
    Rendering::SkySettings settings{};
    settings.planet = PlanetP2();
    sky.SetSettings(settings, Rendering::SkySunState{});
    EXPECT_TRUE(SkyIsOverAPlanet(&sky));
    settings.planet = FlatWorld();
    sky.SetSettings(settings, Rendering::SkySunState{});
    EXPECT_FALSE(SkyIsOverAPlanet(&sky));
}

// At the path's site the noon side is the path's own word, as on main, even at a noon minute off the
// exact hour: near the subsolar latitude the bearing there swings, but the line keeps "to the south".
TEST(SkySunReadout, AtThePathsSiteTheNoonSideIsThePathsWord)
{
    const CardNow card = CardAt(SkyAt(0.1f, 12.0f + 0.4f / 60.0f), FlatWorld(), OnFlatGround(), 0.0f);
    ASSERT_TRUE(SkySunNowIsNoon(card.Now));
    EXPECT_NE(card.NowLine.find(", to the south: "), std::string::npos) << card.NowLine;
}
