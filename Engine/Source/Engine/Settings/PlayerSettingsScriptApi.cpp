#include "Rendering/PlayerSettingsScriptApi.h"

#include "Core/Engine.h"
#include "Engine/Settings/PlayerSettings.h"

#include <algorithm>
#include <cstddef>

namespace GameEngine::Settings::Script
{
namespace
{

using NativeAntiAliasingMode = Engine::Renderer::AntiAliasingMode;
using NativeFxaaQuality = Engine::Renderer::FxaaQuality;
using NativeDynamicResolutionMode = Engine::Renderer::DynamicResolutionMode;
using NativeReflectionsLimit = Engine::Renderer::ScreenSpaceReflectionsLimit;
using NativeAmbientOcclusionLimit = Engine::Renderer::AmbientOcclusionLimit;
using NativeQuality = Settings::PlayerQualitySettings;
using NativeDisplay = Settings::PlayerDisplaySettings;
using NativeRecord = Settings::PlayerSettingRecord;
using NativeKind = Settings::PlayerSettingKind;
using NativeUnit = Settings::PlayerSettingUnit;

static_assert(static_cast<std::uint8_t>(AntiAliasingMode::Off) == static_cast<std::uint8_t>(NativeAntiAliasingMode::Off));
static_assert(static_cast<std::uint8_t>(AntiAliasingMode::MSAA) == static_cast<std::uint8_t>(NativeAntiAliasingMode::MSAA));
static_assert(static_cast<std::uint8_t>(AntiAliasingMode::TAA) == static_cast<std::uint8_t>(NativeAntiAliasingMode::TAA));
static_assert(static_cast<std::uint8_t>(AntiAliasingMode::FXAA) == static_cast<std::uint8_t>(NativeAntiAliasingMode::FXAA));
static_assert(static_cast<std::uint8_t>(AntiAliasingMode::SMAA) == static_cast<std::uint8_t>(NativeAntiAliasingMode::SMAA));
static_assert(static_cast<std::uint8_t>(AntiAliasingMode::TemporalFXAA) ==
              static_cast<std::uint8_t>(NativeAntiAliasingMode::TemporalFXAA));
static_assert(static_cast<std::uint8_t>(NativeAntiAliasingMode::TemporalFXAA) == 5u,
              "AntiAliasingMode last value differs; update PlayerSettingsScriptApi.h.");

static_assert(static_cast<std::uint8_t>(FxaaQuality::Fast) == static_cast<std::uint8_t>(NativeFxaaQuality::Fast));
static_assert(static_cast<std::uint8_t>(FxaaQuality::Quality) == static_cast<std::uint8_t>(NativeFxaaQuality::Quality));
static_assert(static_cast<std::uint8_t>(NativeFxaaQuality::Quality) == 1u,
              "FxaaQuality last value differs; update PlayerSettingsScriptApi.h.");

static_assert(static_cast<std::uint8_t>(DynamicResolutionMode::Off) ==
              static_cast<std::uint8_t>(NativeDynamicResolutionMode::Off));
static_assert(static_cast<std::uint8_t>(DynamicResolutionMode::Fixed) ==
              static_cast<std::uint8_t>(NativeDynamicResolutionMode::Fixed));
static_assert(static_cast<std::uint8_t>(DynamicResolutionMode::Dynamic) ==
              static_cast<std::uint8_t>(NativeDynamicResolutionMode::Dynamic));
static_assert(static_cast<std::uint8_t>(NativeDynamicResolutionMode::Dynamic) == 2u,
              "DynamicResolutionMode last value differs; update PlayerSettingsScriptApi.h.");

static_assert(static_cast<std::uint8_t>(ScreenSpaceReflectionsLimit::Off) ==
              static_cast<std::uint8_t>(NativeReflectionsLimit::Off));
static_assert(static_cast<std::uint8_t>(ScreenSpaceReflectionsLimit::Low) ==
              static_cast<std::uint8_t>(NativeReflectionsLimit::Low));
static_assert(static_cast<std::uint8_t>(ScreenSpaceReflectionsLimit::Medium) ==
              static_cast<std::uint8_t>(NativeReflectionsLimit::Medium));
static_assert(static_cast<std::uint8_t>(ScreenSpaceReflectionsLimit::High) ==
              static_cast<std::uint8_t>(NativeReflectionsLimit::High));
static_assert(static_cast<std::uint8_t>(NativeReflectionsLimit::High) == 3u,
              "ScreenSpaceReflectionsLimit last value differs; update PlayerSettingsScriptApi.h.");

static_assert(static_cast<std::uint8_t>(AmbientOcclusionLimit::Off) ==
              static_cast<std::uint8_t>(NativeAmbientOcclusionLimit::Off));
static_assert(static_cast<std::uint8_t>(AmbientOcclusionLimit::Low) ==
              static_cast<std::uint8_t>(NativeAmbientOcclusionLimit::Low));
static_assert(static_cast<std::uint8_t>(AmbientOcclusionLimit::Medium) ==
              static_cast<std::uint8_t>(NativeAmbientOcclusionLimit::Medium));
static_assert(static_cast<std::uint8_t>(AmbientOcclusionLimit::High) ==
              static_cast<std::uint8_t>(NativeAmbientOcclusionLimit::High));
static_assert(static_cast<std::uint8_t>(NativeAmbientOcclusionLimit::High) == 3u,
              "AmbientOcclusionLimit last value differs; update PlayerSettingsScriptApi.h.");

static_assert(static_cast<std::uint8_t>(PlayerSettingRecord::Quality) == static_cast<std::uint8_t>(NativeRecord::Quality));
static_assert(static_cast<std::uint8_t>(PlayerSettingRecord::Display) == static_cast<std::uint8_t>(NativeRecord::Display));
static_assert(static_cast<std::uint8_t>(NativeRecord::Display) == 1u,
              "PlayerSettingRecord last value differs; update PlayerSettingsScriptApi.h.");

static_assert(static_cast<std::uint8_t>(PlayerSettingKind::Choice) == static_cast<std::uint8_t>(NativeKind::Choice));
static_assert(static_cast<std::uint8_t>(PlayerSettingKind::Range) == static_cast<std::uint8_t>(NativeKind::Range));
static_assert(static_cast<std::uint8_t>(NativeKind::Range) == 1u,
              "PlayerSettingKind last value differs; update PlayerSettingsScriptApi.h.");

static_assert(static_cast<std::uint8_t>(PlayerSettingUnit::None) == static_cast<std::uint8_t>(NativeUnit::None));
static_assert(static_cast<std::uint8_t>(PlayerSettingUnit::Percent) == static_cast<std::uint8_t>(NativeUnit::Percent));
static_assert(static_cast<std::uint8_t>(PlayerSettingUnit::FramesPerSecond) ==
              static_cast<std::uint8_t>(NativeUnit::FramesPerSecond));
static_assert(static_cast<std::uint8_t>(PlayerSettingUnit::Pixels) == static_cast<std::uint8_t>(NativeUnit::Pixels));
static_assert(static_cast<std::uint8_t>(PlayerSettingUnit::ScreenCoordinates) ==
              static_cast<std::uint8_t>(NativeUnit::ScreenCoordinates));
static_assert(static_cast<std::uint8_t>(NativeUnit::ScreenCoordinates) == 4u,
              "PlayerSettingUnit last value differs; update PlayerSettingsScriptApi.h.");

// No default case: a new enumerator on a native enum fails the build until PlayerSettingsScriptApi.h adds it.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(error : 4062)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#endif

constexpr AntiAliasingMode FromNativeAntiAliasing(NativeAntiAliasingMode mode)
{
    switch (mode)
    {
    case NativeAntiAliasingMode::Off:
        return AntiAliasingMode::Off;
    case NativeAntiAliasingMode::MSAA:
        return AntiAliasingMode::MSAA;
    case NativeAntiAliasingMode::TAA:
        return AntiAliasingMode::TAA;
    case NativeAntiAliasingMode::FXAA:
        return AntiAliasingMode::FXAA;
    case NativeAntiAliasingMode::SMAA:
        return AntiAliasingMode::SMAA;
    case NativeAntiAliasingMode::TemporalFXAA:
        return AntiAliasingMode::TemporalFXAA;
    }
    return static_cast<AntiAliasingMode>(mode);
}

constexpr FxaaQuality FromNativeFxaaQuality(NativeFxaaQuality quality)
{
    switch (quality)
    {
    case NativeFxaaQuality::Fast:
        return FxaaQuality::Fast;
    case NativeFxaaQuality::Quality:
        return FxaaQuality::Quality;
    }
    return static_cast<FxaaQuality>(quality);
}

constexpr DynamicResolutionMode FromNativeDynamicResolutionMode(NativeDynamicResolutionMode mode)
{
    switch (mode)
    {
    case NativeDynamicResolutionMode::Off:
        return DynamicResolutionMode::Off;
    case NativeDynamicResolutionMode::Fixed:
        return DynamicResolutionMode::Fixed;
    case NativeDynamicResolutionMode::Dynamic:
        return DynamicResolutionMode::Dynamic;
    }
    return static_cast<DynamicResolutionMode>(mode);
}

constexpr ScreenSpaceReflectionsLimit FromNativeReflectionsLimit(NativeReflectionsLimit limit)
{
    switch (limit)
    {
    case NativeReflectionsLimit::Off:
        return ScreenSpaceReflectionsLimit::Off;
    case NativeReflectionsLimit::Low:
        return ScreenSpaceReflectionsLimit::Low;
    case NativeReflectionsLimit::Medium:
        return ScreenSpaceReflectionsLimit::Medium;
    case NativeReflectionsLimit::High:
        return ScreenSpaceReflectionsLimit::High;
    }
    return static_cast<ScreenSpaceReflectionsLimit>(limit);
}

constexpr AmbientOcclusionLimit FromNativeAmbientOcclusionLimit(NativeAmbientOcclusionLimit limit)
{
    switch (limit)
    {
    case NativeAmbientOcclusionLimit::Off:
        return AmbientOcclusionLimit::Off;
    case NativeAmbientOcclusionLimit::Low:
        return AmbientOcclusionLimit::Low;
    case NativeAmbientOcclusionLimit::Medium:
        return AmbientOcclusionLimit::Medium;
    case NativeAmbientOcclusionLimit::High:
        return AmbientOcclusionLimit::High;
    }
    return static_cast<AmbientOcclusionLimit>(limit);
}

constexpr PlayerSettingRecord FromNativeRecord(NativeRecord record)
{
    switch (record)
    {
    case NativeRecord::Quality:
        return PlayerSettingRecord::Quality;
    case NativeRecord::Display:
        return PlayerSettingRecord::Display;
    }
    return static_cast<PlayerSettingRecord>(record);
}

constexpr PlayerSettingKind FromNativeKind(NativeKind kind)
{
    switch (kind)
    {
    case NativeKind::Choice:
        return PlayerSettingKind::Choice;
    case NativeKind::Range:
        return PlayerSettingKind::Range;
    }
    return static_cast<PlayerSettingKind>(kind);
}

constexpr PlayerSettingUnit FromNativeUnit(NativeUnit unit)
{
    switch (unit)
    {
    case NativeUnit::None:
        return PlayerSettingUnit::None;
    case NativeUnit::Percent:
        return PlayerSettingUnit::Percent;
    case NativeUnit::FramesPerSecond:
        return PlayerSettingUnit::FramesPerSecond;
    case NativeUnit::Pixels:
        return PlayerSettingUnit::Pixels;
    case NativeUnit::ScreenCoordinates:
        return PlayerSettingUnit::ScreenCoordinates;
    }
    return static_cast<PlayerSettingUnit>(unit);
}

#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static_assert(FromNativeAntiAliasing(NativeQuality{}.AntiAliasing) == PlayerQualitySettings{}.AntiAliasing);
static_assert(PlayerQualitySettings{}.MsaaSamples == NativeQuality{}.MsaaSamples);
static_assert(FromNativeFxaaQuality(NativeQuality{}.FxaaQuality) == PlayerQualitySettings{}.FxaaQuality);
static_assert(FromNativeDynamicResolutionMode(NativeQuality{}.RenderScaleMode) ==
              PlayerQualitySettings{}.RenderScaleMode);
static_assert(PlayerQualitySettings{}.RenderScale == NativeQuality{}.RenderScale);
static_assert(PlayerQualitySettings{}.DynamicResolutionTargetFps == NativeQuality{}.DynamicResolutionTargetFps);
static_assert(PlayerQualitySettings{}.DrawWorldAtFullDensity == NativeQuality{}.DrawWorldAtFullDensity);
static_assert(PlayerQualitySettings{}.LodErrorBudgetPx == NativeQuality{}.LodErrorBudgetPx);
static_assert(FromNativeReflectionsLimit(NativeQuality{}.ReflectionsLimit) == PlayerQualitySettings{}.ReflectionsLimit);
static_assert(FromNativeAmbientOcclusionLimit(NativeQuality{}.AmbientOcclusionLimit) ==
              PlayerQualitySettings{}.AmbientOcclusionLimit);
static_assert(PlayerDisplaySettings{}.WindowWidth == NativeDisplay{}.WindowWidth);
static_assert(PlayerDisplaySettings{}.WindowHeight == NativeDisplay{}.WindowHeight);
static_assert(PlayerDisplaySettings{}.VerticalSync == NativeDisplay{}.VerticalSync);
static_assert(PlayerDisplaySettings{}.FrameRateLimit == NativeDisplay{}.FrameRateLimit);

static_assert(sizeof(NativeQuality) == 32,
              "Settings::PlayerQualitySettings size differs; update PlayerSettingsScriptApi.h and converters.");
static_assert(sizeof(PlayerQualitySettings) == sizeof(NativeQuality),
              "Script PlayerQualitySettings size differs from Settings::PlayerQualitySettings.");
static_assert(sizeof(NativeDisplay) == 16,
              "Settings::PlayerDisplaySettings size differs; update PlayerSettingsScriptApi.h and converters.");
static_assert(sizeof(PlayerDisplaySettings) == sizeof(NativeDisplay),
              "Script PlayerDisplaySettings size differs from Settings::PlayerDisplaySettings.");

NativeQuality ToNativeQuality(const PlayerQualitySettings& quality)
{
    NativeQuality result;
    result.AntiAliasing = static_cast<NativeAntiAliasingMode>(quality.AntiAliasing);
    result.MsaaSamples = quality.MsaaSamples;
    result.FxaaQuality = static_cast<NativeFxaaQuality>(quality.FxaaQuality);
    result.RenderScaleMode = static_cast<NativeDynamicResolutionMode>(quality.RenderScaleMode);
    result.RenderScale = quality.RenderScale;
    result.DynamicResolutionTargetFps = quality.DynamicResolutionTargetFps;
    result.DrawWorldAtFullDensity = quality.DrawWorldAtFullDensity;
    result.LodErrorBudgetPx = quality.LodErrorBudgetPx;
    result.ReflectionsLimit = static_cast<NativeReflectionsLimit>(quality.ReflectionsLimit);
    result.AmbientOcclusionLimit = static_cast<NativeAmbientOcclusionLimit>(quality.AmbientOcclusionLimit);
    return result;
}

PlayerQualitySettings FromNativeQuality(const NativeQuality& quality)
{
    PlayerQualitySettings result;
    result.AntiAliasing = FromNativeAntiAliasing(quality.AntiAliasing);
    result.MsaaSamples = quality.MsaaSamples;
    result.FxaaQuality = FromNativeFxaaQuality(quality.FxaaQuality);
    result.RenderScaleMode = FromNativeDynamicResolutionMode(quality.RenderScaleMode);
    result.RenderScale = quality.RenderScale;
    result.DynamicResolutionTargetFps = quality.DynamicResolutionTargetFps;
    result.DrawWorldAtFullDensity = quality.DrawWorldAtFullDensity;
    result.LodErrorBudgetPx = quality.LodErrorBudgetPx;
    result.ReflectionsLimit = FromNativeReflectionsLimit(quality.ReflectionsLimit);
    result.AmbientOcclusionLimit = FromNativeAmbientOcclusionLimit(quality.AmbientOcclusionLimit);
    return result;
}

NativeDisplay ToNativeDisplay(const PlayerDisplaySettings& display)
{
    NativeDisplay result;
    result.WindowWidth = display.WindowWidth;
    result.WindowHeight = display.WindowHeight;
    result.VerticalSync = display.VerticalSync;
    result.FrameRateLimit = display.FrameRateLimit;
    return result;
}

PlayerDisplaySettings FromNativeDisplay(const NativeDisplay& display)
{
    PlayerDisplaySettings result;
    result.WindowWidth = display.WindowWidth;
    result.WindowHeight = display.WindowHeight;
    result.VerticalSync = display.VerticalSync;
    result.FrameRateLimit = display.FrameRateLimit;
    return result;
}

const PlayerSettingRow* FindRow(std::int32_t rowIndex)
{
    const std::span<const PlayerSettingRow> rows = PlayerSettings::GetRows();
    if (rowIndex < 0 || static_cast<std::size_t>(rowIndex) >= rows.size())
        return nullptr;
    return &rows[static_cast<std::size_t>(rowIndex)];
}

const PlayerSettingChoice* FindChoice(std::int32_t rowIndex, std::int32_t choiceIndex)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    if (row == nullptr || choiceIndex < 0 || static_cast<std::size_t>(choiceIndex) >= row->Choices.size())
        return nullptr;
    return &row->Choices[static_cast<std::size_t>(choiceIndex)];
}

} // namespace

PlayerQualitySettings GetQuality()
{
    return FromNativeQuality(EngineCore::GetInstance().GetPlayerSettings().GetQuality());
}

PlayerDisplaySettings GetDisplay()
{
    return FromNativeDisplay(EngineCore::GetInstance().GetPlayerSettings().GetDisplay());
}

void SetQuality(PlayerQualitySettings quality)
{
    EngineCore::GetInstance().GetPlayerSettings().SetQuality(ToNativeQuality(quality));
}

void SetDisplay(PlayerDisplaySettings display)
{
    EngineCore::GetInstance().GetPlayerSettings().SetDisplay(ToNativeDisplay(display));
}

void Apply()
{
    EngineCore::GetInstance().GetPlayerSettings().Apply();
}

void ResetToDefaults()
{
    EngineCore::GetInstance().GetPlayerSettings().ResetToDefaults();
}

std::int32_t GetPresetCount()
{
    return static_cast<std::int32_t>(EngineCore::GetInstance().GetPlayerSettings().GetPresets().size());
}

std::string GetPresetName(std::int32_t index)
{
    const auto& presets = EngineCore::GetInstance().GetPlayerSettings().GetPresets();
    if (index < 0 || static_cast<std::size_t>(index) >= presets.size())
        return {};
    return presets[static_cast<std::size_t>(index)].Name;
}

bool TryGetPresetQuality(std::int32_t index, PlayerQualitySettings& quality)
{
    const auto& presets = EngineCore::GetInstance().GetPlayerSettings().GetPresets();
    if (index < 0 || static_cast<std::size_t>(index) >= presets.size())
        return false;
    quality = FromNativeQuality(presets[static_cast<std::size_t>(index)].Quality);
    return true;
}

bool ChoosePreset(std::int32_t index)
{
    if (index < 0)
        return false;
    return EngineCore::GetInstance().GetPlayerSettings().ChoosePreset(static_cast<std::size_t>(index));
}

std::int32_t GetChosenPresetIndex()
{
    return static_cast<std::int32_t>(EngineCore::GetInstance().GetPlayerSettings().GetChosenPresetIndex());
}

std::int32_t GetDefaultPresetIndex()
{
    return static_cast<std::int32_t>(EngineCore::GetInstance().GetPlayerSettings().GetDefaultPresetIndex());
}

std::int32_t GetRows(std::span<PlayerSettingRowInfo> rows)
{
    const std::span<const PlayerSettingRow> nativeRows = PlayerSettings::GetRows();
    const std::size_t writeCount = std::min(rows.size(), nativeRows.size());
    for (std::size_t rowIndex = 0; rowIndex < writeCount; ++rowIndex)
    {
        const PlayerSettingRow& source = nativeRows[rowIndex];
        PlayerSettingRowInfo info;
        info.Index = static_cast<std::int32_t>(rowIndex);
        info.Record = FromNativeRecord(source.Record);
        info.Kind = FromNativeKind(source.Kind);
        info.Unit = FromNativeUnit(source.Unit);
        info.ChoiceCount = static_cast<std::int32_t>(source.Choices.size());
        info.Min = source.Min;
        info.Max = source.Max;
        info.Step = source.Step;
        rows[rowIndex] = info;
    }
    return static_cast<std::int32_t>(nativeRows.size());
}

std::string GetRowKey(std::int32_t rowIndex)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    return row == nullptr ? std::string() : std::string(row->Key);
}

std::string GetRowLabel(std::int32_t rowIndex)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    return row == nullptr ? std::string() : std::string(row->Label);
}

std::string GetRowDescription(std::int32_t rowIndex)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    return row == nullptr ? std::string() : std::string(row->Description);
}

std::int32_t GetRowChoiceValue(std::int32_t rowIndex, std::int32_t choiceIndex)
{
    const PlayerSettingChoice* choice = FindChoice(rowIndex, choiceIndex);
    return choice == nullptr ? 0 : choice->Value;
}

std::string GetRowChoiceLabel(std::int32_t rowIndex, std::int32_t choiceIndex)
{
    const PlayerSettingChoice* choice = FindChoice(rowIndex, choiceIndex);
    return choice == nullptr ? std::string() : std::string(choice->Label);
}

bool IsRowOverridden(std::int32_t rowIndex)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    if (row == nullptr)
        return false;
    return EngineCore::GetInstance().GetPlayerSettings().IsOverridden(*row);
}

bool IsRowInEffect(std::int32_t rowIndex, PlayerQualitySettings quality)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    if (row == nullptr)
        return false;
    if (row->InEffect == nullptr)
        return true;
    return row->InEffect(ToNativeQuality(quality));
}

double ReadRowValue(std::int32_t rowIndex, PlayerQualitySettings quality, PlayerDisplaySettings display)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    if (row == nullptr || row->Read == nullptr)
        return 0.0;
    return row->Read(ToNativeQuality(quality), ToNativeDisplay(display));
}

PlayerQualitySettings WriteQualityRow(std::int32_t rowIndex, PlayerQualitySettings quality, double value)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    if (row == nullptr || row->Record != NativeRecord::Quality || row->Write == nullptr)
        return quality;
    NativeQuality nativeQuality = ToNativeQuality(quality);
    NativeDisplay unusedDisplay;
    row->Write(nativeQuality, unusedDisplay, value);
    return FromNativeQuality(nativeQuality);
}

PlayerDisplaySettings WriteDisplayRow(std::int32_t rowIndex, PlayerDisplaySettings display, double value)
{
    const PlayerSettingRow* row = FindRow(rowIndex);
    if (row == nullptr || row->Record != NativeRecord::Display || row->Write == nullptr)
        return display;
    NativeQuality unusedQuality;
    NativeDisplay nativeDisplay = ToNativeDisplay(display);
    row->Write(unusedQuality, nativeDisplay, value);
    return FromNativeDisplay(nativeDisplay);
}

} // namespace GameEngine::Settings::Script
