#include "Core/Engine.h"
#include "Editor/Settings/DynamicResolutionProjectSettings.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/Render/RenderProjectSettings.h"
#include "Engine/Rendering/AntiAliasingProjectSettings.h"
#include "Engine/Rendering/DynamicResolutionController.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
using Option = SettingsFieldDescriptor::DropdownField::Option;
using Engine::Renderer::AntiAliasingMode;
using Engine::Renderer::DynamicResolutionMode;

// Any render scale above this counts as a deliberate supersample rather than a
// leftover slider value near native.
constexpr float kSupersampleScaleThreshold = 1.01f;
constexpr float kMinRenderScale = 0.5f;
constexpr float kMaxRenderScale = 2.0f;
constexpr float kRenderScaleStep = 0.01f;
constexpr float kNativeScaleTolerance = 0.005f;
constexpr float kTargetFpsStep = 1.0f;
// The SSAA Scale row's choices. A stored scale up to kSsaaSnapTolerance below a
// choice shows as that choice.
constexpr float kSsaaMinScale = 1.25f;
constexpr float kSsaaDefaultScale = 1.5f;
constexpr float kSsaaMaxScale = 2.0f;
constexpr float kSsaaSnapTolerance = 0.01f;
// Keeps the GPU-time division finite for a stored target below one frame a second.
constexpr float kLowestDividedTargetFps = 1.0f;
// Sample-count cap used when no device reports its own.
constexpr uint32_t kFallbackMaxMsaaSamples = 8u;

// The mode the Anti-Aliasing row shows and the saved render scale mode. The
// rows that show by mode read them on every layout, so they live here and no
// file is read for the poll.
struct PageState
{
    std::string AAMode;
    DynamicResolutionMode ScaleMode = DynamicResolutionMode::Off;
    std::function<void()> ApplyToAllWindows;
};

Rendering::AntiAliasingProjectSettings Load()
{
    return LoadProjectAntiAliasingSettings(EngineCore::GetInstance().GetWorkspaceRoot());
}

void ApplySavedSettings(const PageState& state)
{
    if (state.ApplyToAllWindows)
    {
        state.ApplyToAllWindows();
        return;
    }
    if (auto* renderServices = EngineCore::GetInstance().GetRenderServices())
        ApplyProjectRenderSettings(*renderServices, EngineCore::GetInstance().GetWorkspaceRoot());
}

// Edits the settings as one snapshot, saves them and applies them. Returns
// false when there is no workspace root to write to. Several rows change the
// scale mode, so each save keeps the page's copy of it current.
template <typename Mutate>
bool SaveAndApply(PageState& state, const char* what, Mutate&& mutate)
{
    const auto& workspaceRoot = EngineCore::GetInstance().GetWorkspaceRoot();
    Rendering::AntiAliasingProjectSettings settings = LoadProjectAntiAliasingSettings(workspaceRoot);
    mutate(settings);
    if (!SaveProjectAntiAliasingSettings(workspaceRoot, settings))
    {
        Logger::Log::Warning("AntiAliasingSettings: cannot save {} -- no workspace root", what);
        return false;
    }
    state.ScaleMode = settings.ScaleMode;
    ApplySavedSettings(state);
    return true;
}

// SSAA is not a stored mode: it is engine mode Off with a supersampling render
// scale. Both FXAA modes share the "fxaa" entry; FXAA Frames picks between them.
std::string ShownAAMode(const Rendering::AntiAliasingProjectSettings& settings)
{
    if (settings.AAMode == AntiAliasingMode::Off && settings.RenderScale > kSupersampleScaleThreshold)
        return "ssaa";
    if (settings.AAMode == AntiAliasingMode::TemporalFXAA)
        return "fxaa";
    return Rendering::ToAAModeToken(settings.AAMode);
}

// Entering SSAA drives the Fixed render scale above 1.0 and leaving it returns
// to native. Other changes leave the scale alone: a TAA plus supersample scale
// set on the Render Scale row is not this row's to undo.
void ApplyAAModeChoice(Rendering::AntiAliasingProjectSettings& settings, const std::string& value)
{
    const bool wasSsaa =
        settings.AAMode == AntiAliasingMode::Off && settings.RenderScale > kSupersampleScaleThreshold;
    settings.ModeChosen = true;
    if (value == "ssaa")
    {
        settings.AAMode = AntiAliasingMode::Off;
        // A scale near native is a leftover slider value, not a supersample step.
        if (settings.RenderScale < kSsaaMinScale - kSsaaSnapTolerance)
            settings.RenderScale = kSsaaDefaultScale;
        settings.ScaleMode = DynamicResolutionMode::Fixed;
        return;
    }
    // Keep a stored two-frame FXAA choice when FXAA is picked again.
    const bool keepTemporal = value == "fxaa" && settings.AAMode == AntiAliasingMode::TemporalFXAA;
    if (!keepTemporal)
        settings.AAMode = Rendering::ParseAAModeToken(value);
    if (wasSsaa)
    {
        settings.RenderScale = 1.0f;
        settings.ScaleMode = DynamicResolutionMode::Off;
    }
}

uint32_t DeviceMaxMsaaSamples()
{
    uint32_t maxSamples = kFallbackMaxMsaaSamples;
    if (auto* renderServices = EngineCore::GetInstance().GetRenderServices())
    {
        if (auto* device = renderServices->GetDevice())
            maxSamples = std::max(1u, device->GetCapabilities().maxMSAASamples);
    }
    return maxSamples;
}

// Only counts that multisample and that this device can create: the
// Anti-Aliasing row owns on and off.
std::vector<Option> MsaaOptions()
{
    std::vector<Option> options;
    for (uint32_t samples = 2u; samples <= DeviceMaxMsaaSamples(); samples *= 2u)
        options.push_back(Option{std::to_string(samples), std::to_string(samples) + "x"});
    return options;
}

// The stored count clamped to this device; a stored 1 shows as 2x. The file
// changes only when the user picks.
std::string ShownMsaaSamples()
{
    const uint32_t maxSamples = DeviceMaxMsaaSamples();
    uint32_t samples = std::max(2u, static_cast<uint32_t>(Load().MsaaSamples));
    while (samples > maxSamples && samples > 2u)
        samples /= 2u;
    return std::to_string(samples);
}

std::string ShownFxaaQuality()
{
    return Load().FxaaQualityValue == Engine::Renderer::FxaaQuality::Fast ? "fast" : "quality";
}

std::string ShownFxaaFrames()
{
    return Load().AAMode == AntiAliasingMode::TemporalFXAA ? "two" : "single";
}

std::string ShownSsaaScale()
{
    const float scale = Load().RenderScale;
    if (scale <= kSupersampleScaleThreshold)
        return "1.5";
    if (scale >= kSsaaMaxScale - kSsaaSnapTolerance)
        return "2";
    return scale >= kSsaaDefaultScale - kSsaaSnapTolerance ? "1.5" : "1.25";
}

void SetAAMode(PageState& state, const std::string& value)
{
    // Opening the page is not an edit: a value the row already shows saves nothing.
    if (value == ShownAAMode(Load()))
    {
        state.AAMode = value;
        return;
    }
    if (!SaveAndApply(state, "Anti-Aliasing setting",
                      [&value](Rendering::AntiAliasingProjectSettings& s) { ApplyAAModeChoice(s, value); }))
        return;
    state.AAMode = value;
    Logger::Log::Info("AntiAliasingSettings: applied Anti-Aliasing setting '{}'", value);
}

void SetMsaaSamples(PageState& state, const std::string& value)
{
    if (value == ShownMsaaSamples())
        return;
    const uint32_t samples = static_cast<uint32_t>(std::atoi(value.c_str()));
    if (!SaveAndApply(state, "MSAA setting",
                      [samples](Rendering::AntiAliasingProjectSettings& s) { s.MsaaSamples = samples; }))
        return;
    Logger::Log::Info("AntiAliasingSettings: applied MSAA setting '{}'", value);
}

void SetFxaaQuality(PageState& state, const std::string& value)
{
    if (value == ShownFxaaQuality())
        return;
    const auto quality =
        value == "fast" ? Engine::Renderer::FxaaQuality::Fast : Engine::Renderer::FxaaQuality::Quality;
    if (!SaveAndApply(state, "FXAA quality setting",
                      [quality](Rendering::AntiAliasingProjectSettings& s) { s.FxaaQualityValue = quality; }))
        return;
    Logger::Log::Info("AntiAliasingSettings: applied FXAA quality setting '{}'", value);
}

void SetFxaaFrames(PageState& state, const std::string& value)
{
    if (value == ShownFxaaFrames())
        return;
    const auto mode = value == "two" ? AntiAliasingMode::TemporalFXAA : AntiAliasingMode::FXAA;
    if (!SaveAndApply(state, "FXAA frames setting",
                      [mode](Rendering::AntiAliasingProjectSettings& s)
                      {
                          s.ModeChosen = true;
                          s.AAMode = mode;
                      }))
        return;
    Logger::Log::Info("AntiAliasingSettings: applied FXAA frames setting '{}'", value);
}

void SetSsaaScale(PageState& state, const std::string& value)
{
    if (value == ShownSsaaScale())
        return;
    const float scale = std::clamp(static_cast<float>(std::atof(value.c_str())), kSsaaMinScale, kSsaaMaxScale);
    if (!SaveAndApply(state, "SSAA scale",
                      [scale](Rendering::AntiAliasingProjectSettings& s)
                      {
                          s.RenderScale = scale;
                          s.ScaleMode = DynamicResolutionMode::Fixed;
                      }))
        return;
    Logger::Log::Info("AntiAliasingSettings: applied SSAA scale {}", scale);
}

void SetRenderScaleMode(PageState& state, const std::string& value)
{
    const DynamicResolutionMode savedMode = Load().ScaleMode;
    if (value == Engine::Renderer::ToString(savedMode))
    {
        state.ScaleMode = savedMode;
        return;
    }
    const auto mode = Engine::Renderer::ResolveStartupDynamicResolutionMode(value, 1.0f);
    if (!SaveAndApply(state, "render scale mode",
                      [mode](Rendering::AntiAliasingProjectSettings& s) { s.ScaleMode = mode; }))
        return;
    Logger::Log::Info("AntiAliasingSettings: applied render scale mode '{}'", Engine::Renderer::ToString(mode));
}

// Drag preview: the renderer only; the release saves and applies everywhere.
void PreviewRenderScale(float value)
{
    if (auto* renderServices = EngineCore::GetInstance().GetRenderServices())
        renderServices->SetDefaultRenderScale(value);
}

void SetRenderScale(PageState& state, float value)
{
    if (Load().RenderScale == value)
        return;
    SaveAndApply(state, "render scale",
                 [value](Rendering::AntiAliasingProjectSettings& s)
                 {
                     s.RenderScale = value;
                     // Native pins the scale to 1.0, so a dragged non-native
                     // scale moves Native to Fixed. Dynamic keeps its mode.
                     if (std::abs(value - 1.0f) > kNativeScaleTolerance && s.ScaleMode == DynamicResolutionMode::Off)
                         s.ScaleMode = DynamicResolutionMode::Fixed;
                 });
}

// The main window's controller only, with no fan-out: a fan-out would restart
// a running Dynamic controller from the file's scale.
void ApplyTargetFpsToMainWindow(float value)
{
    if (auto* renderServices = EngineCore::GetInstance().GetRenderServices())
    {
        auto config = renderServices->GetDynamicResolutionConfig();
        const float secondInMilliseconds = std::chrono::duration<float, std::milli>(std::chrono::seconds{1}).count();
        config.TargetGpuMs = secondInMilliseconds / std::max(value, kLowestDividedTargetFps);
        renderServices->SetDynamicResolutionConfig(config);
    }
}

void SetDynamicTargetFps(PageState& state, float value)
{
    if (Load().DrsTargetFps == value)
    {
        ApplyTargetFpsToMainWindow(value);
        return;
    }
    SaveAndApply(state, "dynamic target FPS",
                 [value](Rendering::AntiAliasingProjectSettings& s) { s.DrsTargetFps = value; });
}

// The panel hands the stored value back when it builds the row: that is not an
// edit, so an unchanged value writes nothing.
void SetDrawWorldAtFullDensity(PageState& state, bool value)
{
    if (Load().DrawWorldAtFullDensity == value)
        return;
    SaveAndApply(state, "full-density drawing",
                 [value](Rendering::AntiAliasingProjectSettings& s) { s.DrawWorldAtFullDensity = value; });
}

SettingsFieldDescriptor MakeRow(const char* label, const char* keywords, const char* description)
{
    SettingsFieldDescriptor row;
    row.Label = label;
    row.SearchKeywords = keywords;
    row.SectionDescription = description;
    return row;
}

SettingsFieldDescriptor MakeDropdownRow(const char* label, const char* keywords, const char* description,
                                        std::vector<Option> options, std::function<std::string()> get,
                                        std::function<void(const std::string&)> set)
{
    SettingsFieldDescriptor row = MakeRow(label, keywords, description);
    SettingsFieldDescriptor::DropdownField dropdown;
    dropdown.OptionsProvider = [options = std::move(options)]() { return options; };
    dropdown.Get = std::move(get);
    dropdown.Set = std::move(set);
    row.Control = std::move(dropdown);
    return row;
}

// The default of each dropdown and slider is the value it shows when the page
// opens, so a reset on these rows writes nothing. The full-density toggle
// resets to its engine default, Off, as toggles do on every settings page.
void PreparePage(SettingsCategoryDescriptor& page, PageState& state)
{
    const Rendering::AntiAliasingProjectSettings settings = Load();
    state.AAMode = ShownAAMode(settings);
    state.ScaleMode = settings.ScaleMode;
    for (SettingsFieldDescriptor& field : page.Fields)
    {
        if (auto* dropdown = std::get_if<SettingsFieldDescriptor::DropdownField>(&field.Control))
            dropdown->DefaultValue = dropdown->Get();
        else if (auto* slider = std::get_if<SettingsFieldDescriptor::SliderField>(&field.Control))
            slider->DefaultValue = slider->Get();
    }
}

std::function<bool()> ShownInMode(const std::shared_ptr<PageState>& state, const char* mode)
{
    return [state, mode]() { return state->AAMode == mode; };
}
} // namespace

void RegisterAntiAliasingSettingsCategory(std::function<void()> onProjectRenderSettingsChanged)
{
    auto state = std::make_shared<PageState>();
    state->ApplyToAllWindows = std::move(onProjectRenderSettingsChanged);

    SettingsCategoryDescriptor page;
    page.CategoryId = "antiAliasing";
    page.Title = "Anti-Aliasing and Render Scale";
    page.Group = SettingsCategoryGroup::ProjectSettings;
    page.SearchKeywords =
        "anti aliasing antialiasing render scale resolution msaa fxaa taa smaa ssaa pixel density retina hidpi";
    page.PrepareFields = [state](SettingsCategoryDescriptor& p) { PreparePage(p, *state); };

    SettingsFieldDescriptor mode = MakeDropdownRow(
        "Anti-Aliasing",
        "scene view anti aliasing taa msaa fxaa temporal two-frame smaa ssaa supersample multisample off 4x 2x",
        "MSAA multisamples geometry edges using the MSAA Samples count. "
        "TAA accumulates jittered frames over time (sharp stills, stable edges in motion). "
        "FXAA smooths edges in post (cheapest, softens detail); the FXAA Frames row picks "
        "single-frame or two-frame temporal. "
        "SMAA reconstructs edge shapes in post without jitter (temporally stable). "
        "SSAA supersamples at the SSAA Scale (best quality, quadratic cost). "
        "The modes are mutually exclusive. A new project starts on the best mode its "
        "machine can run — 4x MSAA, else 2x, else TAA — and keeps whatever is chosen "
        "here from then on.",
        {Option{"off", "Off"}, Option{"msaa", "MSAA"}, Option{"taa", "TAA"}, Option{"fxaa", "FXAA"},
         Option{"smaa", "SMAA"}, Option{"ssaa", "SSAA"}},
        []() { return ShownAAMode(Load()); }, [state](const std::string& value) { SetAAMode(*state, value); });
    mode.SectionHeader = "Anti-Aliasing";
    page.Fields.push_back(std::move(mode));

    SettingsFieldDescriptor msaa = MakeDropdownRow(
        "MSAA Samples", "scene view multisample anti aliasing msaa samples 2x 4x 8x",
        "The sample count that MSAA uses in the editor's views and in the built game. A game camera "
        "can set its own count in the Camera component inspector.",
        {}, ShownMsaaSamples, [state](const std::string& value) { SetMsaaSamples(*state, value); });
    std::get<SettingsFieldDescriptor::DropdownField>(msaa.Control).OptionsProvider = MsaaOptions;
    msaa.IsVisible = ShownInMode(state, "msaa");
    page.Fields.push_back(std::move(msaa));

    SettingsFieldDescriptor fxaaQuality = MakeDropdownRow(
        "FXAA Quality", "scene view fxaa quality fast anti aliasing",
        "Quality runs the FXAA 3.11 edge search (better long edges); Fast is the 5-tap "
        "filter. In the two-frame mode it feeds the temporal resolve.",
        {Option{"quality", "Quality"}, Option{"fast", "Fast"}}, ShownFxaaQuality,
        [state](const std::string& value) { SetFxaaQuality(*state, value); });
    fxaaQuality.IsVisible = ShownInMode(state, "fxaa");
    page.Fields.push_back(std::move(fxaaQuality));

    SettingsFieldDescriptor fxaaFrames = MakeDropdownRow(
        "FXAA Frames", "scene view fxaa frames single two temporal anti aliasing",
        "Single-frame is classic FXAA: one frame in, one frame out, bit-stable when nothing "
        "moves. Two-frame jitters the raster between two sub-pixel positions and blends "
        "consecutive frames 50/50, reconstructing sub-pixel detail at a small cost in "
        "motion.",
        {Option{"single", "Single-frame"}, Option{"two", "Two-frame (temporal)"}}, ShownFxaaFrames,
        [state](const std::string& value) { SetFxaaFrames(*state, value); });
    fxaaFrames.IsVisible = ShownInMode(state, "fxaa");
    page.Fields.push_back(std::move(fxaaFrames));

    SettingsFieldDescriptor ssaa = MakeDropdownRow(
        "SSAA Scale", "ssaa supersampling scale 1.25x 1.5x 2x anti aliasing",
        "Supersamples at this scale and filters back down. Quadratic cost: 2x is 4x the "
        "work.",
        {Option{"1.25", "1.25x"}, Option{"1.5", "1.5x"}, Option{"2", "2x"}}, ShownSsaaScale,
        [state](const std::string& value) { SetSsaaScale(*state, value); });
    ssaa.IsVisible = ShownInMode(state, "ssaa");
    page.Fields.push_back(std::move(ssaa));

    SettingsFieldDescriptor scaleMode = MakeDropdownRow(
        "Render Scale Mode", "render scale mode native fixed dynamic resolution drs",
        "Native renders the world at full viewport resolution. Fixed renders it at the scale "
        "below and resamples back. Dynamic moves that scale automatically to hold the target "
        "below, and gives the resolution back when it measures that scaling is not buying "
        "frames (a geometry-bound view, for instance). Both work with every anti-aliasing "
        "mode.",
        {Option{"off", "Native (1.0)"}, Option{"fixed", "Fixed scale"},
         Option{"dynamic", "Dynamic (hold target FPS)"}},
        []() -> std::string { return Engine::Renderer::ToString(Load().ScaleMode); },
        [state](const std::string& value) { SetRenderScaleMode(*state, value); });
    scaleMode.SectionHeader = "Render Scale";
    page.Fields.push_back(std::move(scaleMode));

    SettingsFieldDescriptor scale = MakeRow(
        "Render Scale", "render scale supersampling ssaa upscale downsample internal resolution taau",
        "The Fixed mode's value, and the starting point for Dynamic. Below 1.0 the world "
        "renders smaller and is upscaled back — faster, softer. 1.0 is native. Above 1.0 it "
        "is supersampled (SSAA): the best anti-aliasing available, at quadratic cost (2.0 is "
        "4x the fill and shading work). The crossing back to display resolution is the "
        "temporal resolve under TAA and a spatial filter otherwise. Later post-processing, "
        "the UI, and gizmos stay at full resolution, and texture sharpness compensation "
        "(mip bias) applies live.");
    SettingsFieldDescriptor::SliderField scaleSlider;
    scaleSlider.MinValue = kMinRenderScale;
    scaleSlider.MaxValue = kMaxRenderScale;
    scaleSlider.Step = kRenderScaleStep;
    scaleSlider.Get = []() { return Load().RenderScale; };
    scaleSlider.Set = [state](float value) { SetRenderScale(*state, value); };
    scaleSlider.Preview = PreviewRenderScale;
    scale.Control = std::move(scaleSlider);
    page.Fields.push_back(std::move(scale));

    SettingsFieldDescriptor fullDensity = MakeRow(
        "Full sharpness on high-density screens",
        "high density retina hidpi full sharpness pixel density render scale",
        "On a high-density screen, such as a Retina screen, On draws the game's world at every pixel. Off draws "
        "the world at the screen's usual resolution and costs less GPU time: on a 2x screen that is a quarter of "
        "the pixels. Text and menus stay sharp either way. On Windows, and on Linux with X11, display scaling does "
        "not change how the world is drawn, and this setting has no effect. This is the value the game ships with. "
        "A game's settings screen can change it for its players. The editor's views always draw at every pixel. "
        "The setting acts in the game.");
    SettingsFieldDescriptor::ToggleField fullDensityToggle;
    fullDensityToggle.DefaultValue = Rendering::AntiAliasingProjectSettings{}.DrawWorldAtFullDensity;
    fullDensityToggle.Get = []() { return Load().DrawWorldAtFullDensity; };
    fullDensityToggle.Set = [state](bool value) { SetDrawWorldAtFullDensity(*state, value); };
    fullDensity.Control = std::move(fullDensityToggle);
    page.Fields.push_back(std::move(fullDensity));

    SettingsFieldDescriptor targetFps = MakeRow(
        "Dynamic Target FPS", "dynamic resolution drs target fps frame rate",
        "The target is GPU time, so hitting it does not by itself guarantee "
        "this frame rate — CPU cost and present pacing sit outside what render scale can "
        "control.");
    SettingsFieldDescriptor::SliderField targetSlider;
    targetSlider.MinValue = kMinDrsTargetFps;
    targetSlider.MaxValue = kMaxDrsTargetFps;
    targetSlider.Step = kTargetFpsStep;
    targetSlider.Get = []() { return Load().DrsTargetFps; };
    targetSlider.Set = [state](float value) { SetDynamicTargetFps(*state, value); };
    targetSlider.Preview = ApplyTargetFpsToMainWindow;
    targetFps.Control = std::move(targetSlider);
    targetFps.IsVisible = [state]() { return state->ScaleMode == DynamicResolutionMode::Dynamic; };
    page.Fields.push_back(std::move(targetFps));

    EditorSettingsRegistry::Get().RegisterCategory(std::move(page));
}
} // namespace GameEngine::Editor
