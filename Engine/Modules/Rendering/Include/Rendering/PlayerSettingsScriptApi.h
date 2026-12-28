#pragma once

// The PlayerSettings script API: read, change, and apply quality and display settings, inspect
// setting rows and choices, choose a preset, and reset to defaults. Every marked declaration
// generates into the C# PlayerSettings binding; a native script calls the same functions.

#include <cstdint>
#include <span>
#include <string>

namespace GameEngine::Settings::Script
{

/// Engine-wide anti-aliasing mode.
// @ge-script
enum class AntiAliasingMode : std::uint8_t
{
    Off = 0,
    MSAA = 1,
    TAA = 2,
    FXAA = 3,
    SMAA = 4,
    TemporalFXAA = 5,
};

/// Spatial-pass quality for FXAA and TemporalFXAA.
// @ge-script
enum class FxaaQuality : std::uint8_t
{
    Fast = 0,
    Quality = 1,
};

/// How the engine chooses its render scale: Off draws at window resolution, Fixed draws at
/// RenderScale, and Dynamic adjusts the scale to hold DynamicResolutionTargetFps.
// @ge-script
enum class DynamicResolutionMode : std::uint8_t
{
    Off = 0,
    Fixed = 1,
    Dynamic = 2,
};

/// The most a scene may spend on screen-space reflections. A scene that asks for less keeps its own value.
// @ge-script
enum class ScreenSpaceReflectionsLimit : std::uint8_t
{
    Off = 0,
    Low = 1,
    Medium = 2,
    High = 3,
};

/// The most a scene may spend on ambient occlusion. A render graph that asks for less keeps its own quality.
/// High is no limit, Off draws none.
// @ge-script
enum class AmbientOcclusionLimit : std::uint8_t
{
    Off = 0,
    Low = 1,
    Medium = 2,
    High = 3,
};

/// The record that holds a player setting.
// @ge-script
enum class PlayerSettingRecord : std::uint8_t
{
    Quality = 0,
    Display = 1,
};

/// How a settings screen presents a player setting: named choices or a numeric range.
// @ge-script
enum class PlayerSettingKind : std::uint8_t
{
    Choice = 0,
    Range = 1,
};

/// The unit of a Range setting's value, for display beside its control.
// @ge-script
enum class PlayerSettingUnit : std::uint8_t
{
    None = 0,
    Percent = 1,
    FramesPerSecond = 2,
    Pixels = 3,
    ScreenCoordinates = 4,
};

/// The quality values a player can change. Each field has a matching row in GetRows that gives its
/// label, unit, and choices or range. In C#, start from GetQuality, never from
/// default(PlayerQualitySettings): that is all zeros, so reflections and ambient occlusion are Off.
// @ge-script
struct PlayerQualitySettings
{
    /// Anti-aliasing mode.
    AntiAliasingMode AntiAliasing = AntiAliasingMode::TAA;
    /// MSAA sample count (1, 2, 4, or 8). Used only when AntiAliasing is MSAA.
    std::uint32_t MsaaSamples = 4u;
    /// Spatial-pass quality. Used only when AntiAliasing is FXAA or TemporalFXAA.
    Script::FxaaQuality FxaaQuality = Script::FxaaQuality::Quality;
    /// Render resolution mode: Off (native), Fixed, or Dynamic.
    DynamicResolutionMode RenderScaleMode = DynamicResolutionMode::Off;
    /// Fraction of window resolution to render at. Used only when RenderScaleMode is Fixed.
    float RenderScale = 1.0f;
    /// Target frame rate in frames per second. Used only when RenderScaleMode is Dynamic.
    float DynamicResolutionTargetFps = 60.0f;
    /// On a high-density screen, draw the world at full pixel density instead of scaling up.
    bool DrawWorldAtFullDensity = false;
    /// Screen-space error budget in pixels before a mesh switches to a coarser level of detail.
    float LodErrorBudgetPx = 10.0f;
    /// The most a scene may spend on screen-space reflections. Not used with 2 or more MSAA samples, which
    /// draw without them.
    ScreenSpaceReflectionsLimit ReflectionsLimit = ScreenSpaceReflectionsLimit::High;
    /// The most a scene may spend on ambient occlusion.
    Script::AmbientOcclusionLimit AmbientOcclusionLimit = Script::AmbientOcclusionLimit::High;
};

/// The display values a player can change. Presets do not change display values.
// @ge-script
struct PlayerDisplaySettings
{
    /// Window width in screen coordinates. Applied only in windowed mode.
    std::uint32_t WindowWidth = 1920u;
    /// Window height in screen coordinates. Applied only in windowed mode.
    std::uint32_t WindowHeight = 1080u;
    /// Each frame waits for a refresh of the display. Off, a frame can show sooner and can tear.
    bool VerticalSync = true;
    /// The most frames per second the game draws; 0 is no limit. With VerticalSync on, the lower of
    /// this and the display's refresh rate holds. SetDisplay takes only a value that the frameRateLimit
    /// row lists, and keeps the current limit for another. The web has no such row and no limit.
    std::uint32_t FrameRateLimit = 0u;
};

/// Numeric metadata for one player setting row returned by GetRows.
// @ge-script
struct PlayerSettingRowInfo
{
    /// Zero-based row index passed to row text, choice, read, write, and override queries.
    std::int32_t Index = 0;
    /// The record that holds this setting.
    PlayerSettingRecord Record = PlayerSettingRecord::Quality;
    /// Whether this setting is a list of named choices or a numeric range.
    PlayerSettingKind Kind = PlayerSettingKind::Choice;
    /// The unit of a Range setting's value.
    PlayerSettingUnit Unit = PlayerSettingUnit::None;
    /// Number of choices for a Choice setting, or 0 for a Range setting.
    std::int32_t ChoiceCount = 0;
    /// Minimum value for a Range setting, in Unit.
    double Min = 0.0;
    /// Maximum value for a Range setting, in Unit.
    double Max = 0.0;
    /// Step size for a Range setting, in Unit.
    double Step = 0.0;
};

/// The quality values as last stored (not necessarily applied yet).
// @ge-script
PlayerQualitySettings GetQuality();

/// The display values set and not yet applied, else the last applied values with the game window's
/// current size.
// @ge-script
PlayerDisplaySettings GetDisplay();

/// Stores quality values, clamped and snapped by each setting's row, with MSAA samples capped to
/// the device. An unknown choice keeps the current value and logs a warning. Call Apply to send
/// changes to the engine.
// @ge-script
void SetQuality(PlayerQualitySettings quality);

/// Stores display values, clamped and snapped by each setting's row. Call Apply to send changes to
/// the window.
// @ge-script
void SetDisplay(PlayerDisplaySettings display);

/// Sends stored quality and display changes to the engine. Only steps whose values differ from the
/// last apply run, and the window changes only when SetDisplay or ResetToDefaults staged values.
// @ge-script
void Apply();

/// Sets quality values to the default preset's table and stages the shipped display values. Call
/// Apply to send them to the engine.
// @ge-script
void ResetToDefaults();

/// The number of quality presets.
// @ge-script
std::int32_t GetPresetCount();

/// The display name of preset `index`, or empty text when `index` is out of range.
// @ge-script
std::string GetPresetName(std::int32_t index);

/// Reads the quality values of preset `index`. Returns false when `index` is out of range.
// @ge-script @ge-script-try
bool TryGetPresetQuality(std::int32_t index, PlayerQualitySettings& quality);

/// Sets quality values to preset `index`'s table and records it as the chosen preset. Display values
/// do not change. Returns false and changes nothing when `index` is out of range.
// @ge-script
bool ChoosePreset(std::int32_t index);

/// The index of the preset last chosen. ResetToDefaults selects the default preset.
// @ge-script
std::int32_t GetChosenPresetIndex();

/// The index of the default quality preset.
// @ge-script
std::int32_t GetDefaultPresetIndex();

/// Writes metadata for every player setting row into `rows` and returns the total row count. A
/// buffer of length 0 returns the row count without writing entries.
// @ge-script
std::int32_t GetRows(std::span<PlayerSettingRowInfo> rows);

/// The stable key of row `rowIndex`, or empty text when `rowIndex` is out of range.
// @ge-script
std::string GetRowKey(std::int32_t rowIndex);

/// The user-facing label of row `rowIndex`, or empty text when `rowIndex` is out of range.
// @ge-script
std::string GetRowLabel(std::int32_t rowIndex);

/// The user-facing description of row `rowIndex`, or empty text when `rowIndex` is out of range.
// @ge-script
std::string GetRowDescription(std::int32_t rowIndex);

/// The numeric value of choice `choiceIndex` on row `rowIndex`, or 0 when either index is out of
/// range.
// @ge-script
std::int32_t GetRowChoiceValue(std::int32_t rowIndex, std::int32_t choiceIndex);

/// The display label of choice `choiceIndex` on row `rowIndex`, or empty text when either index is
/// out of range.
// @ge-script
std::string GetRowChoiceLabel(std::int32_t rowIndex, std::int32_t choiceIndex);

/// True when row `rowIndex` is in effect and its stored value differs from the chosen preset's
/// table. Returns false when `rowIndex` is out of range.
// @ge-script
bool IsRowOverridden(std::int32_t rowIndex);

/// True when row `rowIndex` takes effect under `quality`, or false when another setting makes it
/// inactive or when `rowIndex` is out of range.
// @ge-script
bool IsRowInEffect(std::int32_t rowIndex, PlayerQualitySettings quality);

/// Reads row `rowIndex`'s value from `quality` and `display` in the row's unit, or 0 when
/// `rowIndex` is out of range.
// @ge-script
double ReadRowValue(std::int32_t rowIndex, PlayerQualitySettings quality, PlayerDisplaySettings display);

/// Returns a copy of `quality` with quality row `rowIndex` set to `value` in the row's unit.
/// Returns `quality` unchanged when `rowIndex` is out of range or is a Display row.
// @ge-script
PlayerQualitySettings WriteQualityRow(std::int32_t rowIndex, PlayerQualitySettings quality, double value);

/// Returns a copy of `display` with display row `rowIndex` set to `value` in the row's unit.
/// Returns `display` unchanged when `rowIndex` is out of range or is a Quality row.
// @ge-script
PlayerDisplaySettings WriteDisplayRow(std::int32_t rowIndex, PlayerDisplaySettings display, double value);

} // namespace GameEngine::Settings::Script
