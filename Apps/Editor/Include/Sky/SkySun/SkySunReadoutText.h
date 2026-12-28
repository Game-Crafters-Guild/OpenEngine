#pragma once

#include "Sky/SkySun/SkySunDayKind.h"

#include <cstdint>
#include <string>

namespace GameEngine
{

// The wording of the sky inspector's sun readout card, one sentence per line, from figures the card
// reads off the sky: what each figure is, in plain words, and only the lines that apply. Pure text,
// so each case reads the same in a test as on screen.

// The day the sky's sun path describes.
struct SkySunDay
{
    // Custom paths have no compass: the noon sun is placed by its heading instead.
    bool CustomPath = false;
    // What the sun does over the day, which picks the sentence.
    Editor::SkySunDayKind Kind = Editor::SkySunDayKind::RisesAndSets;
    // The Custom axis heading, in degrees; the noon sun's heading is this plus its azimuth.
    float AxisHeadingDegrees = 0.0f;
    float DayLengthHours = 12.0f;
    // The sun's highest and lowest, at noon and at midnight, in degrees above the horizon.
    float NoonElevationDegrees = 90.0f;
    float MidnightElevationDegrees = -90.0f;
    // Where the noon sun stands, in degrees clockwise seen from above from north (Earth) or from
    // the axis heading (Custom).
    float NoonAzimuthDegrees = 0.0f;
    // What the light the sky drives delivers from the sun at noon, facing it: the same quantity as
    // the Now line's, so the two agree at 12:00. 0 when the scene has no sun light.
    float NoonLux = 0.0f;
    // The sky draws over a spherical planet: the day is the one at the planet's top, and its lines
    // open by naming that place.
    bool AtThePlanetsTop = false;

    bool operator==(const SkySunDay&) const = default;
};

// "Sunrise 06:00 and sunset 18:00: 12 h of daylight.", or a plain sentence for a day the sun never
// sets, never rises, circles at one height or stands still. On a planet it opens with "At the planet's
// top (+Y), ".
std::string SkySunDayLine(const SkySunDay& day);

// "At noon the sun is 62.0° above the horizon, to the south, and gives 98 600 lx on a surface facing
// it.", or the noon height alone on a day the sun never rises. Empty when the day line has said where
// the noon sun is. On a planet it opens as the day line does.
std::string SkySunNoonLine(const SkySunDay& day);

// The label of the sky's "Over the day" graph, which draws the same day as the day line: on a planet,
// "Over the day at the planet's top (+Y)".
std::string SkySunOverTheDayLabel(bool overAPlanet);

// Where the sun stands now, in degrees, as the sky published it this frame. On a flat world the three
// heights differ only by the horizon dip in OverHorizon: about 0.3 degrees at 100 m.
struct SkySunNowPosition
{
    // The sun over the horizon the main camera sees (SkySunState::SunApparentElevation), as the Day
    // Cycle window shows it. Within the horizon dip of the zenith it passes 90.
    float OverHorizon = 90.0f;
    // The sun over the level ground under the main camera (SkySunState::SunElevation).
    float OverGround = 90.0f;
    // The sun of the light the sky drives, over world +Y: on a planet, the planet's top, whose hour
    // Time of Day sets. The sun's share of the light and the hand-over to the moon follow it.
    float DrivenLight = 90.0f;
    // The sun's compass bearing at the main camera's site (SkySunState::SunAzimuth), clockwise from
    // north (Earth) or from the axis heading (Custom), as SkySunDay::NoonAzimuthDegrees.
    float Bearing = 0.0f;

    bool operator==(const SkySunNowPosition&) const = default;
};

// What the light the sky drives delivers at the current hour, split between the sun and the night.
struct SkySunNow
{
    float Hours = 12.0f;
    SkySunNowPosition Sun;
    // The sun's own share, facing it; 0 once the sun is below the twilight floor.
    float SunLux = 0.0f;
    // The rest of what the light delivers: the night share the sky blends in as it hands the light
    // over from the sun to the moon.
    float NightLux = 0.0f;
    // How far that handover has gone: 0 by day, 1 at full night.
    float HandoverWeight = 0.0f;
    // How far the handover goes at midnight, with the sun at its lowest: short of full night, the
    // night never gets fully dark.
    float MidnightHandoverWeight = 1.0f;
    // The most the light delivers at full night: the moonlight with the moon at its highest on the
    // path (SkySunPath::FullNightMoonLux).
    float FullNightLux = 0.0f;
    // False when the moon, at its own declination on the path, never rises
    // (SkySunPath::MoonHighestElevationDegrees).
    bool MoonRises = true;
    // The sky's Show Moon is off, and a hidden moon lights nothing.
    bool MoonHidden = false;
    // False while Auto Sun/Moon is off: the sun is placed by hand and the sky hands nothing to the
    // moon (SkySunPath::DrivenMoonBlend), so there is no night to describe.
    bool HandsOverToMoon = true;

    bool operator==(const SkySunNow&) const = default;
};

// True when the hour reads 12:00. The Now line then says what the noon line would, side included,
// and the card shows it in the noon line's place: one sentence for one moment.
bool SkySunNowIsNoon(const SkySunNow& now);

// "Now, at 17:45, the sun is 7.5° above the horizon: 53 200 lx on a surface facing it, 6 900 lx on level
// ground.", true for a camera at the main camera's place. Where that sun gives no light but the light the
// sky drives does, at the planet's top, the line says so and names the top.
std::string SkySunNowLine(const SkySunDay& day, const SkySunNow& now);

// The moon, with the sun below the horizon: "Moonlight now: 5.2 lx on a surface facing the moon."
// at full night ("The moon gives no light now." when it gives none); while the sky is still handing
// the light over from the sun, only where that ends, led by the way the sun is going: "Night is
// still falling. At full night the moon gives up to 4.8 lx on a surface facing it." after noon,
// "Night is lifting. ..." before it, and no live figure. Where the night never gets fully dark, or
// the moon never rises, it says that instead. An Earth card speaks of tonight, a Custom card of
// this path. Nothing while the sun is up, or while it is placed by hand. On a planet it opens as the
// day line does.
std::string SkyMoonNowLine(const SkySunDay& day, const SkySunNow& now);

// Why the sky lights nothing now, when it does not drive a light.
enum class SkySunNotDriving
{
    // A light is linked, but the sky's drive is off.
    DriveOff,
    // A light is linked, but it has a parent, and the sky can only drive a light without one.
    LightHasParent,
    // No light is linked; the scene's sun is `lightName`.
    NotLinked,
};

// "The sky is not lighting the scene: turn on Time -> Light Source below to let it move and color
// "Sun"." and its siblings.
std::string SkySunNotDrivingLine(SkySunNotDriving reason, const std::string& lightName);

// What the card under the Sun Light field reads while the sky does not drive a linked directional light: the
// names of the lights involved, how many directional lights light the scene
// (SkySunIlluminance::SunCandidateCount), and how the sky places its own sun.
struct SkySunLightLink
{
    // The linked light when it is not directional, which the sky passes over; empty otherwise.
    std::string NotDirectionalName;
    // The light the sky follows (SkySunIlluminance::FollowedSunLight); empty when the sky shows its own sun.
    std::string FollowedName;
    // The followed light is the linked one, followed because the sky's drive is off.
    bool FollowsTheLink = false;
    uint32_t DirectionalLights = 0;
    // The sky's own sun is set by hand (Auto Sun/Moon off), not placed from Time of Day.
    bool HandSetSun = false;

    bool operator==(const SkySunLightLink&) const = default;
};

// The Sun Light card's text for `link`: which sun the sky uses and what moves it, for each state of
// SkySunLightLink.
std::string SkySunLightCardLine(const SkySunLightLink& link);

// "03:48", rounded to the minute, for an hour of the day from 0 to 24. The day's end reads 24:00,
// as it does under the graph of the day, so the card and the graph name one moment one way.
std::string SolarClockText(float hours);

} // namespace GameEngine
