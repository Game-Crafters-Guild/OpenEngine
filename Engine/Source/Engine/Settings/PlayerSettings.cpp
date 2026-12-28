#include "Engine/Settings/PlayerSettings.h"

#include "Core/Engine.h"
#include "Engine/Rendering/AntiAliasingProjectSettings.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Engine/Settings/PlayerSettingsHost.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <optional>
#include <type_traits>
#include <utility>

namespace GameEngine::Settings
{
namespace
{
template <class MemberPointer>
struct MemberRecord;

template <class Record, class Value>
struct MemberRecord<Value Record::*>
{
    using type = Record;
};

template <auto Member>
using RecordOfMember = typename MemberRecord<decltype(Member)>::type;

template <auto Member>
auto& FieldOf(PlayerQualitySettings& quality, PlayerDisplaySettings& display)
{
    if constexpr (std::is_same_v<RecordOfMember<Member>, PlayerQualitySettings>)
        return quality.*Member;
    else
        return display.*Member;
}

template <auto Member>
const auto& FieldOf(const PlayerQualitySettings& quality, const PlayerDisplaySettings& display)
{
    if constexpr (std::is_same_v<RecordOfMember<Member>, PlayerQualitySettings>)
        return quality.*Member;
    else
        return display.*Member;
}

// The row gives the field's value times RowUnitsPerField: 100 shows a fraction in percent. A float
// times 100 is not exact, so the row value is rounded to a ten-thousandth of the row's unit.
constexpr double kScaledReadsPerRowUnit = 10000.0;

template <auto Member, int32 RowUnitsPerField>
double ReadField(const PlayerQualitySettings& quality, const PlayerDisplaySettings& display)
{
    const auto value = FieldOf<Member>(quality, display);
    if constexpr (std::is_enum_v<decltype(value)>)
        return static_cast<double>(static_cast<std::underlying_type_t<decltype(value)>>(value));
    else if constexpr (RowUnitsPerField == 1)
        return static_cast<double>(value);
    else
        return std::round(static_cast<double>(value) * RowUnitsPerField * kScaledReadsPerRowUnit) /
               kScaledReadsPerRowUnit;
}

template <auto Member, int32 RowUnitsPerField>
void WriteField(PlayerQualitySettings& quality, PlayerDisplaySettings& display, double value)
{
    auto& field = FieldOf<Member>(quality, display);
    using Field = std::remove_reference_t<decltype(field)>;
    if constexpr (std::is_enum_v<Field>)
        field = static_cast<Field>(static_cast<std::underlying_type_t<Field>>(std::llround(value)));
    else if constexpr (std::is_integral_v<Field>)
        field = static_cast<Field>(std::llround(value / RowUnitsPerField));
    else
        field = static_cast<Field>(value / RowUnitsPerField);
}

// The engine change that applies a row. Apply runs a step only when one of its rows changed.
enum class ApplyStep : uint8
{
    AntiAliasing,
    RenderScale,
    PixelDensity,
    Lod,
    Reflections,
    AmbientOcclusion,
    Display,
};

struct TableRow
{
    PlayerSettingRow Row;
    ApplyStep Step = ApplyStep::AntiAliasing;
};

template <auto Member, int32 RowUnitsPerField>
constexpr PlayerSettingRow MakeRow(const char* key, const char* label, const char* description,
                                   bool (*inEffect)(const PlayerQualitySettings&))
{
    PlayerSettingRow row;
    row.Key = key;
    row.Label = label;
    row.Description = description;
    row.Record = std::is_same_v<RecordOfMember<Member>, PlayerQualitySettings>
                     ? PlayerSettingRecord::Quality
                     : PlayerSettingRecord::Display;
    row.Read = &ReadField<Member, RowUnitsPerField>;
    row.Write = &WriteField<Member, RowUnitsPerField>;
    row.InEffect = inEffect;
    return row;
}

template <auto Member>
constexpr TableRow ChoiceRow(const char* key, const char* label, const char* description,
                             std::span<const PlayerSettingChoice> choices, ApplyStep step,
                             bool (*inEffect)(const PlayerQualitySettings&) = nullptr,
                             PlayerSettingUnit unit = PlayerSettingUnit::None)
{
    PlayerSettingRow row = MakeRow<Member, 1>(key, label, description, inEffect);
    row.Kind = PlayerSettingKind::Choice;
    row.Unit = unit;
    row.Choices = choices;
    return {row, step};
}

// The range of a Range row, in the row's unit.
struct RowRange
{
    PlayerSettingUnit Unit = PlayerSettingUnit::None;
    double Min = 0.0;
    double Max = 0.0;
    double Step = 0.0;
};

template <auto Member, int32 RowUnitsPerField = 1>
constexpr TableRow RangeRow(const char* key, const char* label, const char* description,
                            RowRange range, ApplyStep applyStep,
                            bool (*inEffect)(const PlayerQualitySettings&) = nullptr)
{
    PlayerSettingRow row = MakeRow<Member, RowUnitsPerField>(key, label, description, inEffect);
    row.Kind = PlayerSettingKind::Range;
    row.Unit = range.Unit;
    row.Min = range.Min;
    row.Max = range.Max;
    row.Step = range.Step;
    return {row, applyStep};
}

constexpr bool UsesMsaaSamples(const PlayerQualitySettings& quality)
{
    return quality.AntiAliasing == Engine::Renderer::AntiAliasingMode::MSAA;
}

constexpr bool UsesFxaaQuality(const PlayerQualitySettings& quality)
{
    return quality.AntiAliasing == Engine::Renderer::AntiAliasingMode::FXAA ||
           quality.AntiAliasing == Engine::Renderer::AntiAliasingMode::TemporalFXAA;
}

// A view with more than one sample withholds the reflection targets (ReflectionsProvider).
constexpr bool DrawsReflections(const PlayerQualitySettings& quality)
{
    return !UsesMsaaSamples(quality) || quality.MsaaSamples <= 1u;
}

constexpr bool UsesRenderScale(const PlayerQualitySettings& quality)
{
    return quality.RenderScaleMode == Engine::Renderer::DynamicResolutionMode::Fixed;
}

constexpr bool UsesTargetFps(const PlayerQualitySettings& quality)
{
    return quality.RenderScaleMode == Engine::Renderer::DynamicResolutionMode::Dynamic;
}

using Engine::Renderer::AmbientOcclusionLimit;
using Engine::Renderer::AntiAliasingMode;
using Engine::Renderer::DynamicResolutionMode;
using Engine::Renderer::FxaaQuality;
using Engine::Renderer::ScreenSpaceReflectionsLimit;

constexpr PlayerSettingChoice kAntiAliasingChoices[] = {
    {static_cast<int32>(AntiAliasingMode::Off), "Off"},
    {static_cast<int32>(AntiAliasingMode::MSAA), "MSAA"},
    {static_cast<int32>(AntiAliasingMode::TAA), "TAA"},
    {static_cast<int32>(AntiAliasingMode::FXAA), "FXAA"},
    {static_cast<int32>(AntiAliasingMode::SMAA), "SMAA"},
    {static_cast<int32>(AntiAliasingMode::TemporalFXAA), "Temporal FXAA"},
};
constexpr PlayerSettingChoice kMsaaSampleChoices[] = {
    {1, "1x"}, {2, "2x"}, {4, "4x"}, {8, "8x"}};
constexpr PlayerSettingChoice kFxaaQualityChoices[] = {
    {static_cast<int32>(FxaaQuality::Fast), "Fast"},
    {static_cast<int32>(FxaaQuality::Quality), "Quality"},
};
constexpr PlayerSettingChoice kRenderScaleModeChoices[] = {
    {static_cast<int32>(DynamicResolutionMode::Off), "Native"},
    {static_cast<int32>(DynamicResolutionMode::Fixed), "Fixed"},
    {static_cast<int32>(DynamicResolutionMode::Dynamic), "Dynamic"},
};
constexpr PlayerSettingChoice kReflectionsLimitChoices[] = {
    {static_cast<int32>(ScreenSpaceReflectionsLimit::Off), "Off"},
    {static_cast<int32>(ScreenSpaceReflectionsLimit::Low), "Low"},
    {static_cast<int32>(ScreenSpaceReflectionsLimit::Medium), "Medium"},
    {static_cast<int32>(ScreenSpaceReflectionsLimit::High), "High"},
};
constexpr PlayerSettingChoice kAmbientOcclusionLimitChoices[] = {
    {static_cast<int32>(AmbientOcclusionLimit::Off), "Off"},
    {static_cast<int32>(AmbientOcclusionLimit::Low), "Low"},
    {static_cast<int32>(AmbientOcclusionLimit::Medium), "Medium"},
    {static_cast<int32>(AmbientOcclusionLimit::High), "High"},
};
constexpr PlayerSettingChoice kOffOnChoices[] = {{0, "Off"}, {1, "On"}};
#if !defined(__EMSCRIPTEN__)
constexpr PlayerSettingChoice kFrameRateLimitChoices[] = {
    {0, "None"}, {30, "30"}, {60, "60"}, {90, "90"}, {120, "120"}, {144, "144"}, {165, "165"}, {240, "240"}};
#endif

// The render scale row shows the scale in percent.
constexpr int32 kPercentPerUnit = 100;
constexpr RowRange kRenderScaleRange = {
    PlayerSettingUnit::Percent, static_cast<double>(Engine::Renderer::kMinRenderScale) * kPercentPerUnit,
    static_cast<double>(Engine::Renderer::kMaxRenderScale) * kPercentPerUnit, 1.0};
constexpr RowRange kTargetFpsRange = {PlayerSettingUnit::FramesPerSecond, 20.0, 240.0, 1.0};
// The project's persisted range, so the row stores a shipped budget unchanged.
constexpr RowRange kLodErrorBudgetRange = {
    PlayerSettingUnit::Pixels, static_cast<double>(Rendering::LodProjectSettings::kMinErrorBudgetPx),
    static_cast<double>(Rendering::LodProjectSettings::kMaxErrorBudgetPx), 0.5};
constexpr double kMaxWindowSide = 16384.0;
constexpr RowRange kWindowWidthRange = {PlayerSettingUnit::ScreenCoordinates, 640.0, kMaxWindowSide, 1.0};
constexpr RowRange kWindowHeightRange = {PlayerSettingUnit::ScreenCoordinates, 480.0, kMaxWindowSide, 1.0};

// One row per field of PlayerQualitySettings and PlayerDisplaySettings, with its apply step.
constexpr TableRow kTableRows[] = {
    ChoiceRow<&PlayerQualitySettings::AntiAliasing>(
        "antiAliasing", "Anti-aliasing", "How the edges of shapes are smoothed.",
        kAntiAliasingChoices, ApplyStep::AntiAliasing),
    ChoiceRow<&PlayerQualitySettings::MsaaSamples>(
        "msaaSamples", "MSAA samples",
        "Samples for each pixel with MSAA. More samples give smoother edges and cost more GPU time.",
        kMsaaSampleChoices, ApplyStep::AntiAliasing,
        &UsesMsaaSamples),
    ChoiceRow<&PlayerQualitySettings::FxaaQuality>(
        "fxaaQuality", "FXAA quality",
        "Quality gives smoother long edges than Fast for a little more GPU time.",
        kFxaaQualityChoices, ApplyStep::AntiAliasing,
        &UsesFxaaQuality),
    ChoiceRow<&PlayerQualitySettings::RenderScaleMode>(
        "renderScaleMode", "Render resolution",
        "Native draws every pixel of the window. Fixed draws at the render scale. Dynamic changes "
        "the scale to keep the target frame rate.",
        kRenderScaleModeChoices, ApplyStep::RenderScale),
    RangeRow<&PlayerQualitySettings::RenderScale, kPercentPerUnit>(
        "renderScale", "Render scale",
        "The percent of the window's resolution the game draws at, then scales up to the window.",
        kRenderScaleRange, ApplyStep::RenderScale, &UsesRenderScale),
    RangeRow<&PlayerQualitySettings::DynamicResolutionTargetFps>(
        "dynamicResolutionTargetFps", "Target frame rate",
        "The frame rate dynamic resolution keeps.", kTargetFpsRange, ApplyStep::RenderScale,
        &UsesTargetFps),
    ChoiceRow<&PlayerQualitySettings::DrawWorldAtFullDensity>(
        "drawWorldAtFullDensity", "Full sharpness on high-density screens",
        "On a high-density screen, such as a Retina screen, draw the world at every pixel. Off draws "
        "the world at the screen's usual resolution and costs less GPU time. Text and menus stay "
        "sharp either way. On Windows, and on Linux with X11, display scaling does not change how "
        "the world is drawn, and this setting has no effect.",
        kOffOnChoices, ApplyStep::PixelDensity),
    RangeRow<&PlayerQualitySettings::LodErrorBudgetPx>(
        "lodErrorBudgetPx", "Level of detail",
        "The pixels a far model can be off before it changes to a simpler model. A higher value "
        "shows less detail and costs less GPU time.",
        kLodErrorBudgetRange, ApplyStep::Lod),
    ChoiceRow<&PlayerQualitySettings::ReflectionsLimit>(
        "reflectionsLimit", "Screen-space reflections",
        "The most rays that polished floors and other shiny surfaces use to reflect what is on the screen. A "
        "scene that asks for fewer keeps its own number. MSAA with 2 or more samples draws without them.",
        kReflectionsLimitChoices, ApplyStep::Reflections, &DrawsReflections),
    ChoiceRow<&PlayerQualitySettings::AmbientOcclusionLimit>(
        "ambientOcclusionLimit", "Ambient occlusion",
        "How finely the soft shadows in corners and where things touch are drawn. Off draws none. Lower values "
        "make them coarser and cost less GPU time. A game that draws them more coarsely keeps its own value.",
        kAmbientOcclusionLimitChoices, ApplyStep::AmbientOcclusion),
    RangeRow<&PlayerDisplaySettings::WindowWidth>(
        "windowWidth", "Window width", "The width of the game window in windowed mode.",
        kWindowWidthRange, ApplyStep::Display),
    RangeRow<&PlayerDisplaySettings::WindowHeight>(
        "windowHeight", "Window height", "The height of the game window in windowed mode.",
        kWindowHeightRange, ApplyStep::Display),
    ChoiceRow<&PlayerDisplaySettings::VerticalSync>(
        "verticalSync", "VSync",
        "Each frame waits for the display's refresh, so the picture does not tear. Off shows a frame as "
        "soon as it is ready, which can tear.",
        kOffOnChoices, ApplyStep::Display),
#if !defined(__EMSCRIPTEN__)
    // The limit is a wait on the main thread, which a browser needs for its own work.
    ChoiceRow<&PlayerDisplaySettings::FrameRateLimit>(
        "frameRateLimit", "Frame rate limit",
        "The most frames per second. With VSync on, the game never draws more frames than the display "
        "shows, so a limit at the display's refresh rate or above it has no effect.",
        kFrameRateLimitChoices, ApplyStep::Display, nullptr, PlayerSettingUnit::FramesPerSecond),
#endif
};

using PublicRows = std::array<PlayerSettingRow, std::size(kTableRows)>;

// The public part of each table row, in table order.
constexpr PublicRows MakePublicRows()
{
    PublicRows rows{};
    for (std::size_t index = 0; index < rows.size(); ++index)
        rows[index] = kTableRows[index].Row;
    return rows;
}

constexpr PublicRows kPlayerSettingRows = MakePublicRows();

// The engine presets. High is the shipped table. Medium and Low take the values of the tier design
// (designs/rendering/scalable-quality.md) for these rows, except the reflections and ambient occlusion
// limits, and never raise a cost above High.
constexpr std::size_t kHighPresetIndex = 2;
constexpr float kMediumRenderScaleCap = 0.85f;
constexpr float kLowRenderScaleCap = 0.67f;
constexpr float kMediumLodErrorBudgetScale = 1.4f;
constexpr float kLowLodErrorBudgetScale = 2.0f;
// The largest MSAA choice; the cap when no device answered.
constexpr uint32 kMaxMsaaSamples = 8u;

// Native and fixed resolution become a fixed scale at most `cap`. Dynamic resolution keeps its value.
PlayerQualitySettings CapRenderScale(PlayerQualitySettings quality, float cap)
{
    if (quality.RenderScaleMode == DynamicResolutionMode::Dynamic)
        return quality;
    const float scale =
        quality.RenderScaleMode == DynamicResolutionMode::Off ? 1.0f : quality.RenderScale;
    quality.RenderScaleMode = DynamicResolutionMode::Fixed;
    quality.RenderScale = std::min(scale, cap);
    return quality;
}

// MSAA with 2 or more samples becomes TAA, as the tier design does. Another mode stays, also MSAA at
// one sample, which draws no anti-aliasing: no measurement shows that TAA costs less than it. The
// scaled budget stops at the row's maximum, and never below `shipped`. The world draws at one pixel per point.
PlayerQualitySettings LowerCost(const PlayerQualitySettings& shipped, float renderScaleCap,
                                float lodErrorBudgetScale)
{
    PlayerQualitySettings quality = CapRenderScale(shipped, renderScaleCap);
    quality.DrawWorldAtFullDensity = false;
    // The shipped picture has no screen-space reflections with MSAA, so TAA must not turn them on.
    if (!DrawsReflections(quality))
    {
        quality.AntiAliasing = AntiAliasingMode::TAA;
        quality.ReflectionsLimit = ScreenSpaceReflectionsLimit::Off;
    }
    const float scaledBudget = std::min(shipped.LodErrorBudgetPx * lodErrorBudgetScale,
                                        static_cast<float>(kLodErrorBudgetRange.Max));
    quality.LodErrorBudgetPx = std::max(shipped.LodErrorBudgetPx, scaledBudget);
    return quality;
}

std::vector<PlayerSettingsPreset> MakeEnginePresets(const PlayerQualitySettings& shipped)
{
    return {{"Low", LowerCost(shipped, kLowRenderScaleCap, kLowLodErrorBudgetScale)},
            {"Medium", LowerCost(shipped, kMediumRenderScaleCap, kMediumLodErrorBudgetScale)},
            {"High", shipped}};
}

// The value the row stores for `value`: a range value clamped and snapped to the step, a choice
// value unchanged. None for a value the row refuses: no such choice, or not a number.
std::optional<double> ClampToRow(const PlayerSettingRow& row, double value)
{
    if (row.Kind == PlayerSettingKind::Choice)
    {
        const bool named = std::any_of(row.Choices.begin(), row.Choices.end(),
                                       [value](const PlayerSettingChoice& choice)
                                       { return static_cast<double>(choice.Value) == value; });
        return named ? std::optional<double>(value) : std::nullopt;
    }
    if (!std::isfinite(value))
        return std::nullopt;
    const double steps = std::round((std::clamp(value, row.Min, row.Max) - row.Min) / row.Step);
    return std::clamp(row.Min + steps * row.Step, row.Min, row.Max);
}

// Why a row refuses a value, for a warning.
const char* RefusalReason(const PlayerSettingRow& row)
{
    return row.Kind == PlayerSettingKind::Choice ? "names none of its choices" : "is not a number";
}

// Writes the rows of `record` from (quality, display) into (outQuality, outDisplay), clamped. A
// refused value keeps the out value, and a warning names `caller`, the key and the value.
void StoreClamped(PlayerSettingRecord record, const PlayerQualitySettings& quality,
                  const PlayerDisplaySettings& display, PlayerQualitySettings& outQuality,
                  PlayerDisplaySettings& outDisplay, const char* caller)
{
    for (const PlayerSettingRow& row : kPlayerSettingRows)
    {
        if (row.Record != record)
            continue;
        const double value = row.Read(quality, display);
        // A player can drag the window to a size outside the row's range. A change of another display
        // setting must not resize it.
        if (record == PlayerSettingRecord::Display && value == row.Read(outQuality, outDisplay))
            continue;
        if (const std::optional<double> stored = ClampToRow(row, value))
        {
            row.Write(outQuality, outDisplay, *stored);
            continue;
        }
        Logger::Log::Warning("PlayerSettings::{}: '{}' is set to {}, which {}; it keeps {}. Use a "
                             "value from PlayerSettings::GetRows.",
                             caller, row.Key, value, RefusalReason(row),
                             row.Read(outQuality, outDisplay));
    }
}

// The first quality row that refuses its value in `quality`, or null.
const PlayerSettingRow* FindRefusedQualityRow(const PlayerQualitySettings& quality)
{
    const PlayerDisplaySettings display;
    const auto refused = std::find_if(std::begin(kPlayerSettingRows), std::end(kPlayerSettingRows),
                                      [&](const PlayerSettingRow& row)
                                      {
                                          return row.Record == PlayerSettingRecord::Quality &&
                                                 !ClampToRow(row, row.Read(quality, display));
                                      });
    return refused == std::end(kPlayerSettingRows) ? nullptr : &*refused;
}

// True when the quality row gives the same value for `a` and `b`: MSAA samples as the device
// creates them, and a range value within half a step.
bool SameRowValue(const PlayerSettingRow& row, PlayerQualitySettings a, PlayerQualitySettings b,
                  uint32 maxMsaaSamples)
{
    a.MsaaSamples = Engine::Renderer::CapMsaaSampleCount(a.MsaaSamples, maxMsaaSamples);
    b.MsaaSamples = Engine::Renderer::CapMsaaSampleCount(b.MsaaSamples, maxMsaaSamples);
    const PlayerDisplaySettings display;
    const double tolerance = row.Kind == PlayerSettingKind::Range ? row.Step / 2.0 : 0.0;
    return std::abs(row.Read(a, display) - row.Read(b, display)) <= tolerance;
}

// True when a quality row of `step` has another value in `quality` than in `appliedQuality`.
bool StepChanged(ApplyStep step, const PlayerQualitySettings& quality,
                 const PlayerQualitySettings& appliedQuality)
{
    const PlayerDisplaySettings display;
    return std::any_of(std::begin(kTableRows), std::end(kTableRows),
                       [&](const TableRow& entry)
                       {
                           return entry.Step == step && entry.Row.Read(quality, display) !=
                                                            entry.Row.Read(appliedQuality, display);
                       });
}

void ResizeWindow(const PlayerDisplaySettings& display, const PlayerSettingsTargets& targets)
{
    if (!targets.GetWindowSize || !targets.SetWindowSize)
        return;
    int width = 0;
    int height = 0;
    targets.GetWindowSize(width, height);
    const int wantedWidth = static_cast<int>(display.WindowWidth);
    const int wantedHeight = static_cast<int>(display.WindowHeight);
    // A window that already has the size, for example after the player dragged it, is not resized.
    if (width != wantedWidth || height != wantedHeight)
        targets.SetWindowSize(wantedWidth, wantedHeight);
}

// Gives the host the frame pacing values that differ from `applied`.
void ApplyFramePacing(const PlayerDisplaySettings& display, const PlayerDisplaySettings& applied,
                      const PlayerSettingsTargets& targets)
{
    if (targets.SetVerticalSync && display.VerticalSync != applied.VerticalSync)
        targets.SetVerticalSync(display.VerticalSync);
    if (targets.SetFrameRateLimit && display.FrameRateLimit != applied.FrameRateLimit)
        targets.SetFrameRateLimit(display.FrameRateLimit);
}

// Runs a quality step. Apply gives the display values to the host itself.
void RunApplyStep(ApplyStep step, const PlayerQualitySettings& quality,
                  const PlayerSettingsTargets& targets)
{
    // The project-settings appliers keep the GE_AA_MODE and GE_TAA_RENDER_SCALE overrides and
    // the order that render scale needs (mode Off, then the scale, then the mode).
    Rendering::AntiAliasingProjectSettings renderQuality;
    renderQuality.ModeChosen = true;
    renderQuality.AAMode = quality.AntiAliasing;
    renderQuality.SamplesChosen = true;
    renderQuality.MsaaSamples = quality.MsaaSamples;
    renderQuality.FxaaQualityValue = quality.FxaaQuality;
    renderQuality.ScaleMode = quality.RenderScaleMode;
    renderQuality.RenderScale = quality.RenderScale;
    renderQuality.DrsTargetFps = quality.DynamicResolutionTargetFps;
    for (Engine::Renderer::RenderServices* renderServices : targets.Renderers)
    {
        if (renderServices == nullptr)
            continue;
        switch (step)
        {
        case ApplyStep::AntiAliasing:
            renderQuality.ApplyAntiAliasingTo(*renderServices);
            break;
        case ApplyStep::RenderScale:
            renderQuality.ApplyRenderScaleTo(*renderServices);
            break;
        case ApplyStep::PixelDensity:
            renderServices->SetDrawWorldAtFullDensity(quality.DrawWorldAtFullDensity);
            break;
        case ApplyStep::Lod:
            renderServices->SetLODErrorBudgetPx(quality.LodErrorBudgetPx);
            break;
        case ApplyStep::Reflections:
            renderServices->SetReflectionsLimit(quality.ReflectionsLimit);
            break;
        case ApplyStep::AmbientOcclusion:
            renderServices->SetAmbientOcclusionLimit(quality.AmbientOcclusionLimit);
            break;
        case ApplyStep::Display:
            break;
        }
    }
}
} // namespace

PlayerQualitySettings PlayerSettingsHost::QualityFromProjectSettings(
    const Rendering::AntiAliasingProjectSettings& renderQuality, float lodErrorBudgetPx,
    Engine::Renderer::AntiAliasingDeviceCaps caps)
{
    const Engine::Renderer::ResolvedAntiAliasing antiAliasing =
        renderQuality.ModeChosen
            ? Engine::Renderer::ResolvedAntiAliasing{renderQuality.AAMode, renderQuality.MsaaSamples}
            : Engine::Renderer::ResolveDefaultAntiAliasing(caps);
    PlayerQualitySettings quality;
    quality.AntiAliasing = antiAliasing.Mode;
    quality.MsaaSamples = Engine::Renderer::CapMsaaSampleCount(
        antiAliasing.SampleCount, caps.MaxMsaaSamples > 0u ? caps.MaxMsaaSamples : kMaxMsaaSamples);
    quality.FxaaQuality = renderQuality.FxaaQualityValue;
    quality.RenderScaleMode = renderQuality.ScaleMode;
    quality.RenderScale = renderQuality.RenderScale;
    quality.DynamicResolutionTargetFps = renderQuality.DrsTargetFps;
    quality.DrawWorldAtFullDensity = renderQuality.DrawWorldAtFullDensity;
    quality.LodErrorBudgetPx = lodErrorBudgetPx;
    return quality;
}

PlayerSettings::PlayerSettings()
    : m_Presets(MakeEnginePresets(m_Quality)), m_DefaultPresetIndex(kHighPresetIndex),
      m_ChosenPresetIndex(kHighPresetIndex)
{
}

std::span<const PlayerSettingRow> PlayerSettings::GetRows()
{
    return kPlayerSettingRows;
}

PlayerDisplaySettings PlayerSettings::GetDisplay() const
{
    if (m_WantedDisplay)
        return *m_WantedDisplay;
    const PlayerSettingsTargets targets = CollectTargets();
    if (!targets.GetWindowSize)
        return m_Display;
    int width = 0;
    int height = 0;
    targets.GetWindowSize(width, height);
    // A minimized window has no size.
    if (width <= 0 || height <= 0)
        return m_Display;
    PlayerDisplaySettings display = m_Display;
    display.WindowWidth = static_cast<uint32>(width);
    display.WindowHeight = static_cast<uint32>(height);
    return display;
}

void PlayerSettings::SetQuality(const PlayerQualitySettings& quality)
{
    StoreClamped(PlayerSettingRecord::Quality, quality, m_Display, m_Quality, m_Display,
                 "SetQuality");
    m_Quality.MsaaSamples = Engine::Renderer::CapMsaaSampleCount(m_Quality.MsaaSamples, m_MaxMsaaSamples);
}

void PlayerSettings::SetDisplay(const PlayerDisplaySettings& display)
{
    PlayerQualitySettings quality = m_Quality;
    PlayerDisplaySettings wanted = GetDisplay();
    StoreClamped(PlayerSettingRecord::Display, quality, display, quality, wanted, "SetDisplay");
    m_WantedDisplay = wanted;
}

void PlayerSettings::Apply()
{
    const PlayerSettingsTargets targets = CollectTargets();
    for (const ApplyStep step :
         {ApplyStep::AntiAliasing, ApplyStep::RenderScale, ApplyStep::PixelDensity, ApplyStep::Lod,
          ApplyStep::Reflections, ApplyStep::AmbientOcclusion})
    {
        if (StepChanged(step, m_Quality, m_AppliedQuality))
            RunApplyStep(step, m_Quality, targets);
    }
    m_AppliedQuality = m_Quality;
    if (m_WantedDisplay)
    {
        ResizeWindow(*m_WantedDisplay, targets);
        ApplyFramePacing(*m_WantedDisplay, m_Display, targets);
        m_Display = *std::exchange(m_WantedDisplay, std::nullopt);
    }
}

void PlayerSettings::ResetToDefaults()
{
    m_Quality = m_Presets[m_DefaultPresetIndex].Quality;
    m_ChosenPresetIndex = m_DefaultPresetIndex;
    m_WantedDisplay = m_ShippedDisplay;
}

bool PlayerSettings::ChoosePreset(std::size_t index)
{
    if (index >= m_Presets.size())
        return false;
    m_Quality = m_Presets[index].Quality;
    m_ChosenPresetIndex = index;
    return true;
}

bool PlayerSettings::IsOverridden(const PlayerSettingRow& row) const
{
    if (row.Record != PlayerSettingRecord::Quality || (row.InEffect && !row.InEffect(m_Quality)))
        return false;
    return !SameRowValue(row, m_Quality, m_Presets[m_ChosenPresetIndex].Quality, m_MaxMsaaSamples);
}

bool PlayerSettings::SetPresets(std::vector<PlayerSettingsPreset> presets, std::size_t defaultIndex)
{
    if (defaultIndex >= presets.size())
        return false;
    for (PlayerSettingsPreset& preset : presets)
    {
        if (const PlayerSettingRow* refused = FindRefusedQualityRow(preset.Quality))
        {
            Logger::Log::Warning("PlayerSettings::SetPresets: preset '{}' sets '{}' to {}, which {}; "
                                 "the presets did not change. Use a value from "
                                 "PlayerSettings::GetRows.",
                                 preset.Name, refused->Key, refused->Read(preset.Quality, {}),
                                 RefusalReason(*refused));
            return false;
        }
        PlayerDisplaySettings display;
        StoreClamped(PlayerSettingRecord::Quality, preset.Quality, display, preset.Quality, display,
                     "SetPresets");
        preset.Quality.MsaaSamples =
            Engine::Renderer::CapMsaaSampleCount(preset.Quality.MsaaSamples, m_MaxMsaaSamples);
    }
    m_Presets = std::move(presets);
    m_DefaultPresetIndex = defaultIndex;
    m_ChosenPresetIndex = defaultIndex;
    return true;
}

PlayerSettingsTargets PlayerSettings::CollectTargets() const
{
    PlayerSettingsTargets targets;
    if (!m_CollectTargets)
        return targets;
    // The targets include the window, which only the main thread can use.
    const EngineCore& engine = EngineCore::GetInstance();
    assert((!engine.HasEverInitialized() || engine.IsMainThread()) &&
           "PlayerSettings runs on the main thread only");
    m_CollectTargets(targets);
    return targets;
}

void PlayerSettingsHost::SetShippedValues(PlayerSettings& settings,
                                          const PlayerQualitySettings& quality,
                                          const PlayerDisplaySettings& display,
                                          Engine::Renderer::AntiAliasingDeviceCaps caps)
{
    settings.m_MaxMsaaSamples = caps.MaxMsaaSamples > 0u ? caps.MaxMsaaSamples : kMaxMsaaSamples;
    settings.m_Quality = quality;
    settings.m_AppliedQuality = quality;
    settings.m_Display = display;
    settings.m_WantedDisplay.reset();
    settings.m_ShippedQuality = quality;
    settings.m_ShippedDisplay = display;
    settings.m_Presets = MakeEnginePresets(quality);
    settings.m_DefaultPresetIndex = kHighPresetIndex;
    settings.m_ChosenPresetIndex = kHighPresetIndex;
}

void PlayerSettingsHost::RestoreShippedValues(PlayerSettings& settings)
{
    settings.m_Quality = settings.m_ShippedQuality;
    settings.m_WantedDisplay = settings.m_ShippedDisplay;
    settings.m_Presets = MakeEnginePresets(settings.m_ShippedQuality);
    settings.m_DefaultPresetIndex = kHighPresetIndex;
    settings.m_ChosenPresetIndex = kHighPresetIndex;
}

void PlayerSettingsHost::SetTargets(PlayerSettings& settings,
                                    std::function<PlayerSettingsTargets()> provider)
{
    if (!provider)
    {
        settings.m_CollectTargets = nullptr;
        return;
    }
    settings.m_CollectTargets = [provider = std::move(provider)](PlayerSettingsTargets& targets)
    { targets = provider(); };
}

} // namespace GameEngine::Settings
