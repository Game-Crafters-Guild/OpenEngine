#pragma once

#include "Engine/Settings/PlayerDisplaySettings.h"
#include "Engine/Settings/PlayerQualitySettings.h"

#include <span>

namespace GameEngine::Settings
{

/// The record that holds a setting.
enum class PlayerSettingRecord : uint8
{
    Quality,
    Display,
};

/// How a screen shows a setting: a list of named choices, or a number in a range.
enum class PlayerSettingKind : uint8
{
    Choice,
    Range,
};

/// The unit of a Range setting's number, for the screen to show beside it.
enum class PlayerSettingUnit : uint8
{
    None,
    Percent,
    FramesPerSecond,
    Pixels,
    /// The window size unit of the operating system: pixels on a display that is not scaled.
    ScreenCoordinates,
};

/// One named choice of a Choice setting. Value is the field's value as a number.
struct PlayerSettingChoice
{
    int32 Value = 0;
    const char* Label = "";
};

/// The description of one player setting, for a settings screen and for PlayerSettings itself.
/// Read and Write give the setting as a number in Unit: an enum as its value, a count or a size as
/// itself, and the render scale in percent.
struct PlayerSettingRow
{
    const char* Key = "";
    const char* Label = "";
    const char* Description = "";
    PlayerSettingRecord Record = PlayerSettingRecord::Quality;
    PlayerSettingKind Kind = PlayerSettingKind::Choice;
    PlayerSettingUnit Unit = PlayerSettingUnit::None;
    std::span<const PlayerSettingChoice> Choices;
    double Min = 0.0;
    double Max = 0.0;
    double Step = 0.0;
    double (*Read)(const PlayerQualitySettings&, const PlayerDisplaySettings&) = nullptr;
    void (*Write)(PlayerQualitySettings&, PlayerDisplaySettings&, double) = nullptr;
    /// False when the setting does nothing under the other values (for example MSAA samples
    /// without MSAA). Null means always in effect.
    bool (*InEffect)(const PlayerQualitySettings&) = nullptr;
};

} // namespace GameEngine::Settings
