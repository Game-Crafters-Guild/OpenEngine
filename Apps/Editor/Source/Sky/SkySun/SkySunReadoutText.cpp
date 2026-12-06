#include "Sky/SkySun/SkySunReadoutText.h"

#include "Inspectors/LuxText.h"
#include "Sky/SkySun/SkySunPathCaptions.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>

namespace GameEngine
{
namespace
{
constexpr int kMinutesPerHour = 60;
constexpr int kMinutesPerDay = 24 * kMinutesPerHour;
constexpr int kNoonMinutes = 12 * kMinutesPerHour;
constexpr float kHoursPerDay = 24.0f;
constexpr float kNoonHours = 12.0f;
constexpr float kDegreesToRadians = 0.01745329252f;
constexpr float kFullTurnDegrees = 360.0f;
constexpr float kZenithDegrees = 90.0f;
// Within this of the zenith the noon sun is "straight overhead", and within this of the nadir the
// midnight sun is "directly below you": the readout shows one decimal.
constexpr float kOverheadDegrees = 89.95f;
// Within this of 0 an elevation shows as 0.0°: the readout says the sun is on the horizon instead.
constexpr float kOnTheHorizonDegrees = 0.05f;
// Below this an illuminance rounds to "0.00 lx": the readout says there is none instead.
constexpr float kNegligibleLux = 0.005f;
// A set sun's remaining light is worth a sentence only from this up; under it the sun "gives no
// direct light" rather than a figure that reads as noise.
constexpr float kSetSunWorthSayingLux = 0.5f;
// The handover is complete (full night) from this weight.
constexpr float kFullNightWeight = 0.999f;
// A bearing within a quarter turn of 0 lies toward north.
constexpr float kQuarterTurnDegrees = 90.0f;
constexpr float kThreeQuarterTurnDegrees = 270.0f;
// An Earth side away from the path's site is the nearest of eight compass points, clockwise from north.
constexpr const char* kCompassPoints[] = {"north", "northeast", "east", "southeast",
                                          "south", "southwest", "west", "northwest"};
constexpr int kCompassPointCount = static_cast<int>(std::size(kCompassPoints));
constexpr float kCompassPointDegrees = kFullTurnDegrees / kCompassPointCount;
// The point a planet's sky keeps its hour at: the card names it where a line gives that place's day or
// a figure true only there.
constexpr const char* kThePlanetsTop = "the planet's top (+Y)";
constexpr const char* kWhereTheHourIs = "where the hour is the sky's Time of Day,";

std::string Degrees(float degrees)
{
    char text[16];
    std::snprintf(text, sizeof(text), "%.1f\xC2\xB0", degrees);
    return text;
}

// "7.5° above the horizon", "2.1° below the horizon", or "on the horizon" when it would read 0.0°
// either way.
std::string AboveOrBelow(float elevationDegrees)
{
    if (std::abs(elevationDegrees) < kOnTheHorizonDegrees)
        return "on the horizon";
    return elevationDegrees >= 0.0f ? Degrees(elevationDegrees) + " above the horizon"
                                    : Degrees(-elevationDegrees) + " below the horizon";
}

// "16 h 24 min", or "12 h" on the hour, rounded to the minute, each figure held to its unit by a
// non-breaking space.
std::string Duration(float hours)
{
    const int minutes = static_cast<int>(std::lround(hours * static_cast<float>(kMinutesPerHour)));
    char text[24];
    if (minutes % kMinutesPerHour == 0)
        std::snprintf(text, sizeof(text), "%d\xC2\xA0h", minutes / kMinutesPerHour);
    else
        std::snprintf(text, sizeof(text), "%d\xC2\xA0h %d\xC2\xA0min", minutes / kMinutesPerHour,
                      minutes % kMinutesPerHour);
    return text;
}

// "at heading 240°", with the axis it lies along when it does: "at heading 180° (along -Z)".
std::string HeadingText(float degrees)
{
    float heading = std::fmod(std::round(degrees), kFullTurnDegrees);
    if (heading < 0.0f)
        heading += kFullTurnDegrees;
    char text[32];
    std::snprintf(text, sizeof(text), "at heading %.0f\xC2\xB0", heading);
    const std::string caption = HeadingCaption(heading);
    return caption.empty() ? std::string(text) : std::string(text) + " " + caption;
}

// The side of a sun at `bearingDegrees` from a camera away from the path's site: the nearest compass
// point on Earth ("to the southwest"), at a heading on a Custom path, whose bearing is measured from
// the axis heading.
std::string SideAt(const SkySunDay& day, float bearingDegrees)
{
    if (day.CustomPath)
        return HeadingText(day.AxisHeadingDegrees + bearingDegrees);
    const int point = static_cast<int>(std::lround(bearingDegrees / kCompassPointDegrees)) % kCompassPointCount;
    return std::string("to the ") + kCompassPoints[point < 0 ? point + kCompassPointCount : point];
}

// Where the noon sun of the sky's path stands: to the north or south on Earth, at a heading on a
// Custom path.
std::string NoonSide(const SkySunDay& day)
{
    if (day.CustomPath)
        return HeadingText(day.AxisHeadingDegrees + day.NoonAzimuthDegrees);
    const bool towardNorth =
        day.NoonAzimuthDegrees < kQuarterTurnDegrees || day.NoonAzimuthDegrees > kThreeQuarterTurnDegrees;
    return towardNorth ? "to the north" : "to the south";
}

// The Day and Noon lines on a planet: `line` opened by the place whose day it gives.
std::string NameThePlace(const SkySunDay& day, const std::string& line)
{
    if (!day.AtThePlanetsTop || line.empty())
        return line;
    return std::string("At ") + kThePlanetsTop + ", " + ToLowerAscii(line.substr(0, 1)) + line.substr(1);
}

// The noon line says where the noon sun stands, side included, on a day whose own line has not said
// where it is. On a day the sun never rises it gives the noon height alone.
bool NoonLineGivesSide(const SkySunDay& day)
{
    return day.Kind == Editor::SkySunDayKind::RisesAndSets || day.Kind == Editor::SkySunDayKind::NeverSets;
}

// On every path the sun climbs from its lowest, at midnight, to its highest, at noon, and sinks again
// after (SolarPath.h), so the hour says which way it is going.
bool SunIsRising(float hours)
{
    return std::fmod(hours, kHoursPerDay) < kNoonHours;
}

// The cases of the Now line, each read once from where the sun stands for the main camera and for the
// light the sky drives. The Now line picks its sentence from them.
struct NowCase
{
    // The sun is on or above the horizon the camera sees.
    bool UpHere = false;
    // The light's sun stands at another height than the sun over the camera's ground: a planet, with
    // the camera away from its top. Never on a flat world, where the two are one height.
    bool TopDiffers = false;
    // The light gives a share of the sun's light worth a figure.
    bool LightGives = false;
    // The light's sun is under the top's horizon and gives nothing: the light is in its night.
    bool LightInNight = false;
    // The sun is straight over, or straight under, the ground under the camera.
    bool Overhead = false;
    bool Underfoot = false;
    // The sun is past 90 degrees over the dipped horizon the camera sees, but not straight overhead.
    bool NearZenith = false;
};

NowCase ReadNowCase(const SkySunNow& now)
{
    const SkySunNowPosition& sun = now.Sun;
    NowCase nowCase;
    nowCase.UpHere = sun.OverHorizon > -kOnTheHorizonDegrees;
    nowCase.TopDiffers = std::abs(sun.DrivenLight - sun.OverGround) >= kOnTheHorizonDegrees;
    nowCase.LightGives = now.SunLux >= kSetSunWorthSayingLux;
    nowCase.LightInNight = sun.DrivenLight <= -kOnTheHorizonDegrees && !nowCase.LightGives;
    nowCase.Overhead = sun.OverGround >= kOverheadDegrees;
    nowCase.Underfoot = sun.OverGround <= -kOverheadDegrees;
    nowCase.NearZenith = sun.OverHorizon >= kOverheadDegrees && !nowCase.Overhead;
    return nowCase;
}

// What a sun on or above the camera's horizon gives: facing it, and on the level ground under the camera.
std::string FacingAndLevelGround(const SkySunNow& now)
{
    const float levelGroundLux = std::max(0.0f, now.SunLux * std::sin(now.Sun.OverGround * kDegreesToRadians));
    // A sun on the horizon of the ground under the camera lights no level ground, whatever the last digit says.
    const bool none = levelGroundLux < kNegligibleLux || now.Sun.OverGround < kOnTheHorizonDegrees;
    const std::string levelGround = none ? std::string("none") : FormatLux(levelGroundLux);
    return FormatLux(now.SunLux) + " on a surface facing it, " + levelGround + " on level ground.";
}

// What twilight still carries of a set sun's light. `whose` names the light for a line that has not
// named the sun.
std::string TwilightFigure(const SkySunNow& now, const std::string& whose)
{
    return "through twilight " + whose + " light gives " + FormatLux(now.SunLux) + " on a surface facing it.";
}

// Where the sun stands for a camera at the main camera's place, with its side at that place when
// `givesSide`. "Straight overhead" and "directly below you" read the ground under the camera.
std::string CameraPlace(const SkySunDay& day, const SkySunNow& now, const NowCase& nowCase, bool givesSide)
{
    std::string place;
    if (nowCase.Overhead)
        place = "straight overhead";
    else if (nowCase.Underfoot)
        place = "directly below you (" + AboveOrBelow(now.Sun.OverHorizon) + ")";
    else if (nowCase.NearZenith)
        place = Degrees(kZenithDegrees - now.Sun.OverGround) + " from straight overhead";
    else
        place = AboveOrBelow(now.Sun.OverHorizon);
    if (!givesSide)
        return place;
    // At the path's site the side is the path's noon side; away from it, the bearing at the camera's site.
    return place + ", " + (nowCase.TopDiffers ? SideAt(day, now.Sun.Bearing) : NoonSide(day));
}

// Where the light's sun stands at the planet's top.
std::string TopPlace(const SkySunNow& now)
{
    if (now.Sun.DrivenLight >= kOverheadDegrees)
        return "straight overhead";
    if (now.Sun.DrivenLight <= -kOverheadDegrees)
        return "straight below";
    return AboveOrBelow(now.Sun.DrivenLight);
}

// What the light gives at the planet's top, for a camera whose own ground the sun does not reach.
std::string TopFigure(const SkySunNow& now)
{
    const bool lightIsUp = now.Sun.DrivenLight > -kOnTheHorizonDegrees;
    return std::string("At ") + kThePlanetsTop + ", " + kWhereTheHourIs + " the sun is " + TopPlace(now) +
           (lightIsUp ? " and gives " + FormatLux(now.SunLux) + " on a surface facing it."
                      : " and " + TwilightFigure(now, "its"));
}

int MinutesOfDay(float hours)
{
    return std::clamp(static_cast<int>(std::lround(hours * static_cast<float>(kMinutesPerHour))), 0, kMinutesPerDay);
}

// A sun that circles at one height: along the horizon, or above or below it all day.
std::string CirclingSunLine(const SkySunDay& day)
{
    if (std::abs(day.NoonElevationDegrees) < kOnTheHorizonDegrees)
        return "The sun stays on the horizon all day.";
    return "The sun circles " + AboveOrBelow(day.NoonElevationDegrees) +
           (day.NoonElevationDegrees > 0.0f ? " all day and never sets." : " all day and never rises.");
}

// A sun that does not move: where it stands, by its height and its heading.
std::string StillSunLine(const SkySunDay& day)
{
    if (day.NoonElevationDegrees >= kOverheadDegrees)
        return "The sun stands straight overhead all day.";
    // On a planet the line names the top, so "you" would be the wrong place.
    if (day.NoonElevationDegrees <= -kOverheadDegrees)
        return day.AtThePlanetsTop ? "The sun stands straight below all day." : "The sun stands directly below you all day.";
    return "The sun stands still " + AboveOrBelow(day.NoonElevationDegrees) + ", " + NoonSide(day) + ", all day.";
}

// The Day line, before it names its place.
std::string DayLine(const SkySunDay& day)
{
    switch (day.Kind)
    {
    case Editor::SkySunDayKind::StandsStill:
        return StillSunLine(day);
    case Editor::SkySunDayKind::CirclesAtOneHeight:
        return CirclingSunLine(day);
    case Editor::SkySunDayKind::NeverRises:
        return day.CustomPath ? "The sun never rises on this path." : "The sun does not rise today (polar night).";
    case Editor::SkySunDayKind::NeverSets:
    {
        const std::string never =
            day.CustomPath ? "The sun never sets on this path." : "The sun does not set today (polar day).";
        return never + " At its lowest, at midnight, it is " + AboveOrBelow(day.MidnightElevationDegrees) + ".";
    }
    case Editor::SkySunDayKind::RisesAndSets:
        break;
    }
    const float halfDay = 0.5f * day.DayLengthHours;
    return "Sunrise " + SolarClockText(12.0f - halfDay) + " and sunset " + SolarClockText(12.0f + halfDay) + ": " +
           Duration(day.DayLengthHours) + " of daylight.";
}

// The Noon line, before it names its place.
std::string NoonLine(const SkySunDay& day)
{
    if (day.Kind == Editor::SkySunDayKind::NeverRises)
        return "At its highest, at noon, the sun is " + AboveOrBelow(day.NoonElevationDegrees) + ".";
    if (!NoonLineGivesSide(day))
        return {};
    const bool overhead = day.NoonElevationDegrees >= kOverheadDegrees;
    std::string text = overhead ? std::string("At noon the sun is straight overhead")
                                : "At noon the sun is " + AboveOrBelow(day.NoonElevationDegrees) + ", " + NoonSide(day);
    if (day.NoonLux > 0.0f)
        text += (overhead ? " and gives " : ", and gives ") + FormatLux(day.NoonLux) + " on a surface facing it";
    return text + ".";
}

// The moon line, before it names its place. On a planet, the night it speaks of is the night at the
// planet's top.
std::string MoonLine(const SkySunDay& day, const SkySunNow& now)
{
    // The night the line speaks of is the light's, so it opens on the height of the light the sky drives.
    if (now.Sun.DrivenLight > -kOnTheHorizonDegrees || !now.HandsOverToMoon)
        return {};
    if (!now.MoonRises)
    {
        if (!day.CustomPath)
            return "The moon does not rise tonight either, so there is no moonlight.";
        // A still sun below the horizon makes every hour night.
        return day.Kind == Editor::SkySunDayKind::StandsStill
                   ? "The moon does not rise on this path either: there is no moonlight."
                   : "The moon does not rise on this path either: the night has no moonlight.";
    }
    if (now.HandoverWeight >= kFullNightWeight)
    {
        return now.NightLux < kNegligibleLux ? std::string("The moon gives no light now.")
                                             : "Moonlight now: " + FormatLux(now.NightLux) +
                                                   " on a surface facing the moon.";
    }
    // The handover completes only with the sun well below the horizon: where it never gets that low,
    // there is no full night to give a figure for.
    if (now.MidnightHandoverWeight < kFullNightWeight)
        return day.CustomPath ? "It never gets fully dark on this path." : "It never gets fully dark tonight.";
    // While the sky hands the light over, its figure is not moonlight: say where the handover ends.
    const std::string lead =
        SunIsRising(now.Hours) ? "Night is lifting. At full night " : "Night is still falling. At full night ";
    if (now.MoonHidden)
        return lead + "there is no moonlight: the moon is hidden.";
    if (now.FullNightLux < kNegligibleLux)
        return lead + "the moon stays too low to light the scene.";
    return lead + "the moon gives up to " + FormatLux(now.FullNightLux) + " on a surface facing it.";
}

} // namespace

std::string SolarClockText(float hours)
{
    const int minutes = MinutesOfDay(hours);
    char text[16];
    std::snprintf(text, sizeof(text), "%02d:%02d", minutes / kMinutesPerHour, minutes % kMinutesPerHour);
    return text;
}

std::string SkySunDayLine(const SkySunDay& day)
{
    return NameThePlace(day, DayLine(day));
}

std::string SkySunNoonLine(const SkySunDay& day)
{
    return NameThePlace(day, NoonLine(day));
}

std::string SkySunOverTheDayLabel(bool overAPlanet)
{
    return overAPlanet ? std::string("Over the day at ") + kThePlanetsTop : std::string("Over the day");
}

bool SkySunNowIsNoon(const SkySunNow& now)
{
    return MinutesOfDay(now.Hours) == kNoonMinutes;
}

// The card's cases in order: the first that matches gives the sentence.
std::string SkySunNowLine(const SkySunDay& day, const SkySunNow& now)
{
    const NowCase nowCase = ReadNowCase(now);
    const bool still = day.Kind == Editor::SkySunDayKind::StandsStill;
    // A sun that stands still is where it is at every hour: where the day line has said where it stands,
    // the line gives what it delivers, not where. A sun the dip lifts into view in its light's night is
    // said as the moving sun's is.
    if (still && !nowCase.TopDiffers && !(nowCase.UpHere && nowCase.LightInNight))
    {
        if (nowCase.UpHere)
            return "Now: " + FacingAndLevelGround(now);
        return "Now: " + (nowCase.LightGives ? TwilightFigure(now, "the sun's")
                                             : std::string("no direct sunlight reaches the ground."));
    }
    const std::string lead = still ? std::string("Now the sun is ")
                             : SkySunNowIsNoon(now) ? std::string("Now, at noon, the sun is ")
                                                    : "Now, at " + SolarClockText(now.Hours) + ", the sun is ";
    // One phrase for one position, the noon line's: at 12:00 the line gives the side, read at the camera.
    const bool givesSide = SkySunNowIsNoon(now) && NoonLineGivesSide(day) && nowCase.UpHere && !nowCase.Overhead;
    const std::string where = lead + CameraPlace(day, now, nowCase, givesSide);
    if (nowCase.UpHere)
    {
        if (nowCase.LightInNight && !nowCase.TopDiffers)
            return where + " but gives no light: over the ground under you it is " +
                   AboveOrBelow(now.Sun.OverGround) + ".";
        if (nowCase.LightInNight)
            return where + " but gives no light here: at " + kThePlanetsTop + ", " + kWhereTheHourIs + " it is " +
                   TopPlace(now) + ".";
        return where + ": " + FacingAndLevelGround(now);
    }
    if (nowCase.Underfoot && !(nowCase.TopDiffers && nowCase.LightGives))
        return where + " and gives no light.";
    if (!nowCase.LightGives)
        return where + ": no direct sunlight reaches the ground.";
    if (!nowCase.TopDiffers)
        return where + "; " + TwilightFigure(now, "its");
    return where + ": no direct sunlight reaches the ground here. " + TopFigure(now);
}

std::string SkyMoonNowLine(const SkySunDay& day, const SkySunNow& now)
{
    return NameThePlace(day, MoonLine(day, now));
}

std::string SkySunNotDrivingLine(SkySunNotDriving reason, const std::string& lightName)
{
    const std::string quoted = "\"" + lightName + "\"";
    switch (reason)
    {
    case SkySunNotDriving::DriveOff:
        return "The sky is not lighting the scene: turn on Time -> Light Source below to let it move and color " +
               quoted + ".";
    case SkySunNotDriving::LightHasParent:
        return "The sky cannot move " + quoted + ": it has a parent, and the sky can only move a light that has none.";
    case SkySunNotDriving::NotLinked:
        break;
    }
    return "The sky is not lighting the scene: link " + quoted + " as the Sun Light above to let it move and color "
           "that light.";
}

std::string SkySunLightCardLine(const SkySunLightLink& link)
{
    const std::string followed = "\"" + link.FollowedName + "\"";
    const std::string ownSun = link.HandSetSun ? "the sun set by hand in Sun Dir" : "its own sun from Time of Day";
    constexpr const char* kTimeOfDayDoesNotMoveIt = " Time of Day does not move it.";
    if (link.FollowsTheLink)
        return "The sky follows " + followed + ", the linked light, because Sky drives sun light is off." +
               kTimeOfDayDoesNotMoveIt + " To move it with Time of Day, turn on Sky drives sun light.";
    if (!link.NotDirectionalName.empty())
    {
        const std::string linked = "\"" + link.NotDirectionalName + "\" is not a directional light, so ";
        if (link.FollowedName.empty())
            return linked + "the sky shows " + ownSun + ". Set Sun Light to a directional light.";
        return linked + "the sky follows " + followed + ", the brightest directional light." + kTimeOfDayDoesNotMoveIt +
               " To move it with Time of Day, set Sun Light to a directional light and keep Sky drives sun light on.";
    }
    if (link.FollowedName.empty())
        return "No directional light lights the scene, so the sky shows " + ownSun +
               " and no sunlight reaches the ground. Add a directional light, or turn on Casts Light on one.";
    if (link.DirectionalLights > 1)
        return "The sky follows " + followed + ", the brightest of " + std::to_string(link.DirectionalLights) +
               " directional lights." + kTimeOfDayDoesNotMoveIt +
               " To move it with Time of Day, or to choose another light, set Sun Light to that light and keep Sky "
               "drives sun light on.";
    return "The sky follows " + followed + ", the scene's directional light." + kTimeOfDayDoesNotMoveIt +
           " To move it with Time of Day, set Sun Light to this light and keep Sky drives sun light on.";
}

} // namespace GameEngine
