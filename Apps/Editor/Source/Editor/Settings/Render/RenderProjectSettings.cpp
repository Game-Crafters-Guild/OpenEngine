#include "Editor/Settings/Render/RenderProjectSettings.h"

#include "Editor/Settings/DynamicResolutionProjectSettings.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/AntiAliasingProjectSettings.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/RenderLayerNames.h"
#include "Inspectors/RenderLayers/RenderLayerField.h"
#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/DynamicResolutionController.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Settings/PlayerSettingsHost.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <string>

namespace GameEngine::Editor
{
namespace
{

const nlohmann::json& FindRenderingSettings(const SettingsStore& store)
{
    const auto& root = store.Json();
    if (root.is_object())
        if (const auto it = root.find("rendering"); it != root.end() && it->is_object())
            return *it;

    static const nlohmann::json kEmptyRendering = nlohmann::json::object();
    return kEmptyRendering;
}

// The one value rendering.aaMode could carry that named a per-frame device
// resolution rather than a mode. Retired; understood here and nowhere else, so
// a project still carrying it migrates on its next open and the token is then
// gone. AntiAliasingProjectSettings::ReadFrom reads it as "never chose", which
// is what routes such a project into the materializer below.
constexpr const char* kRetiredAutoAAModeSettingValue = "auto";

// The rendering.msaa value exactly as stored, for a file that has the key at
// all. AntiAliasingProjectSettings::SamplesChosen says whether the parser could
// read it; this says whether there was anything to read, and gives the log
// something to name. The two together separate "named nothing" from "named
// something unusable" without restating the count vocabulary here.
std::optional<std::string> StoredSampleCountValue(const SettingsStore& store)
{
    const nlohmann::json& rendering = FindRenderingSettings(store);
    const auto it = rendering.find("msaa");
    if (it == rendering.end())
        return std::nullopt;
    return it->dump();
}

bool CarriesRetiredAutoToken(const SettingsStore& store)
{
    const nlohmann::json& rendering = FindRenderingSettings(store);
    const auto it = rendering.find("aaMode");
    if (it == rendering.end() || !it->is_string())
        return false;
    std::string value = it->get<std::string>();
    value.erase(std::remove_if(value.begin(), value.end(),
                               [](unsigned char ch) { return std::isspace(ch) != 0; }),
                value.end());
    value = ToLowerAscii(value);
    return value == kRetiredAutoAAModeSettingValue;
}

// Names an unusable stored sun shadow setting once for each read of the project file. Each window's apply reads
// the same store without a warning.
void ReportUnusableDirectionalShadowSettings(const SettingsStore& store)
{
    (void)Rendering::DirectionalShadowProjectSettings::ReadFrom(FindRenderingSettings(store), store.GetFilePath());
}

// Loads the settings of a project that opens. One that never chose an anti-aliasing mode gets one in its file. A broken
// file can hold a choice, so it gets none.
SettingsStore LoadAndRepairSettings(const std::filesystem::path& projectRoot,
                                    Engine::Renderer::AntiAliasingDeviceCaps caps)
{
    SettingsStore store = OpenProjectSettings(projectRoot);
    std::string error;
    (void)store.Load(&error);
    if (error.empty())
        (void)MaterializeDefaultAntiAliasing(store, caps);
    ReportUnusableDirectionalShadowSettings(store);
    return store;
}

} // namespace

bool MaterializeDefaultAntiAliasing(SettingsStore& store,
                                    Engine::Renderer::AntiAliasingDeviceCaps caps)
{
    Rendering::AntiAliasingProjectSettings settings = GetAntiAliasingSettings(store);

    // Two retirements with two different triggers, because they need different
    // things to answer them. The MODE needs a device. The COUNT does not: the
    // parser already answered an unusable one against the vocabulary alone, and
    // SetDefaultMSAASampleCount clamps whatever lands per machine — so a stored
    // "auto" is rewritten even under a mode the project HAS chosen, which is
    // the case that would otherwise keep the retired token in the file forever.
    const std::optional<std::string> storedCount = StoredSampleCountValue(store);
    const bool writesMode = !settings.ModeChosen && caps.MaxMsaaSamples != 0u;
    const bool rewritesCount = storedCount.has_value() && !settings.SamplesChosen;
    if (!writesMode && !rewritesCount)
        return false;

    const bool migrating = CarriesRetiredAutoToken(store);
    bool msaa = false;
    if (writesMode)
    {
        const Engine::Renderer::ResolvedAntiAliasing resolved =
            Engine::Renderer::ResolveDefaultAntiAliasing(caps);
        settings.ModeChosen = true;
        settings.AAMode = resolved.Mode;
        // ResolveDefaultAntiAliasing yields MSAA or TAA and never Off. The count
        // is honoured only in msaa mode, so the TAA rung leaves the parsed count
        // alone rather than rewriting a count the user may have set.
        msaa = resolved.Mode == Engine::Renderer::AntiAliasingMode::MSAA;
        if (msaa)
            settings.MsaaSamples = resolved.SampleCount;
    }
    SetAntiAliasingSettings(store, settings);

    std::string error;
    if (!store.Save(&error))
    {
        Logger::Log::Error(
            "Editor: could not write the project's anti-aliasing default to '{}': {}",
            PathToUtf8(store.GetFilePath()), error.empty() ? "unknown error" : error);
        return false;
    }

    if (!writesMode)
    {
        Logger::Log::Warning(
            "Editor: project '{}' stored an unusable MSAA sample count {}; rewrote it as {}x. "
            "The count is a concrete stored setting from now on and travels with the project.",
            PathToUtf8(store.GetFilePath()), *storedCount, settings.MsaaSamples);
        return true;
    }

    const std::string chosen =
        msaa ? ("MSAA " + std::to_string(settings.MsaaSamples) + "x") : std::string("TAA");
    if (migrating)
        Logger::Log::Warning(
            "Editor: project '{}' carried the retired anti-aliasing mode 'auto'; rewrote it as "
            "{} for this device ({}x MSAA max). The mode is a concrete stored setting from now "
            "on and travels with the project.",
            PathToUtf8(store.GetFilePath()), chosen, caps.MaxMsaaSamples);
    else
        Logger::Log::Info(
            "Editor: project '{}' had never chosen an anti-aliasing mode; wrote {} for this "
            "device ({}x MSAA max).",
            PathToUtf8(store.GetFilePath()), chosen, caps.MaxMsaaSamples);
    return true;
}

uint32_t GetDirectionalShadowResolution(const SettingsStore& store)
{
    using Rendering::DirectionalShadowProjectSettings;
    return DirectionalShadowProjectSettings::ReadFrom(FindRenderingSettings(store), {}).EffectiveResolution();
}

void SetDirectionalShadowResolution(SettingsStore& store, uint32_t resolution)
{
    nlohmann::json rendering = FindRenderingSettings(store);
    auto settings = Rendering::DirectionalShadowProjectSettings::ReadFrom(rendering, {});
    settings.Resolution = Rendering::DirectionalShadowProjectSettings::NearestResolutionStep(resolution);
    settings.WriteTo(rendering);
    store.SetJson("rendering", rendering);
}

bool GetDirectionalShadowStableProjection(const SettingsStore& store)
{
    return Rendering::DirectionalShadowProjectSettings::ReadFrom(FindRenderingSettings(store), {}).StableProjection;
}

void SetDirectionalShadowStableProjection(SettingsStore& store, bool stable)
{
    nlohmann::json rendering = FindRenderingSettings(store);
    auto settings = Rendering::DirectionalShadowProjectSettings::ReadFrom(rendering, {});
    settings.StableProjection = stable;
    settings.WriteTo(rendering);
    store.SetJson("rendering", rendering);
}

void ApplyProjectRenderSettings(Engine::Renderer::RenderServices& renderServices,
                                const SettingsStore& store)
{
    const nlohmann::json& rendering = FindRenderingSettings(store);

    Rendering::DirectionalShadowProjectSettings::ReadFrom(rendering, {}).ApplyTo(renderServices);

    // AA + render scale, from the struct that owns their serialized shape —
    // including which env overrides outrank it and how far each one reaches,
    // which is the struct's business because every host needs the same answer.
    //
    // A project that has never chosen a mode takes the capability default,
    // which owns the mode AND the sample count together; ApplyAntiAliasingTo
    // resolves that against this RenderServices' device.
    // MaterializeDefaultAntiAliasing writes the same answer into the file when
    // a project is opened, making the in-memory resolve the fallback for a
    // store applied without one: a device-less host, or a window built before
    // the write landed.
    Rendering::AntiAliasingProjectSettings::ReadFrom(rendering).ApplyTo(renderServices);

    Rendering::LodProjectSettings::ReadFrom(rendering, store.GetFilePath()).ApplyTo(renderServices);

    // No project key holds these limits, but a game can lower them in Play.
    const Settings::PlayerQualitySettings engineDefaults{};
    renderServices.SetReflectionsLimit(engineDefaults.ReflectionsLimit);
    renderServices.SetAmbientOcclusionLimit(engineDefaults.AmbientOcclusionLimit);

    // The render layer names are one table for the process, not per RenderServices, so every window's
    // apply sets the same names.
    Rendering::SetRenderLayerNames(Rendering::RenderLayerNames::ReadFrom(rendering));
    RefreshRenderLayerFields();

    Logger::Log::Info(
        "Editor: applied project render settings from '{}': MSAA {} sample(s), AA mode {}",
        PathToUtf8(store.GetFilePath()), renderServices.GetDefaultMSAASampleCount(),
        static_cast<uint32_t>(renderServices.GetDefaultAntiAliasingMode()));
}

Rendering::AntiAliasingProjectSettings GetAntiAliasingSettings(const SettingsStore& store)
{
    return Rendering::AntiAliasingProjectSettings::ReadFrom(FindRenderingSettings(store));
}

void SetAntiAliasingSettings(SettingsStore& store,
                             const Rendering::AntiAliasingProjectSettings& settings)
{
    nlohmann::json rendering = FindRenderingSettings(store);
    settings.WriteTo(rendering);
    store.SetJson("rendering", rendering);
}

Rendering::AntiAliasingProjectSettings LoadProjectAntiAliasingSettings(
    const std::filesystem::path& workspaceRoot)
{
    SettingsStore store = OpenProjectSettings(workspaceRoot);
    std::string error;
    (void)store.Load(&error);
    return GetAntiAliasingSettings(store);
}

bool SaveProjectAntiAliasingSettings(const std::filesystem::path& workspaceRoot,
                                     const Rendering::AntiAliasingProjectSettings& settings)
{
    if (workspaceRoot.empty())
        return false;

    SettingsStore store = OpenProjectSettings(workspaceRoot);
    std::string error;
    (void)store.Load(&error);
    SetAntiAliasingSettings(store, settings);
    if (!store.Save(&error))
    {
        Logger::Log::Error("Editor: failed to save project anti-aliasing settings: {}", error);
        return false;
    }
    return true;
}

void ApplyProjectRenderSettings(Engine::Renderer::RenderServices& renderServices,
                                const std::filesystem::path& projectRoot)
{
    const SettingsStore store = LoadAndRepairSettings(projectRoot, renderServices.GetAntiAliasingDeviceCaps());
    ApplyProjectRenderSettings(renderServices, store);
}

void ApplyProjectRenderSettingsToWindows(
    const std::filesystem::path& projectRoot,
    const std::vector<Engine::Renderer::RenderServices*>& renderers,
    Settings::PlayerSettings& playerSettings,
    std::function<std::vector<Engine::Renderer::RenderServices*>()> windowRenderers)
{
    if (renderers.empty() || renderers.front() == nullptr)
        return;
    Engine::Renderer::RenderServices& mainRenderServices = *renderers.front();
    // Every window's device is the same GPU, so the main one answers for all of them.
    const Engine::Renderer::AntiAliasingDeviceCaps caps =
        mainRenderServices.GetAntiAliasingDeviceCaps();
    const SettingsStore store = LoadAndRepairSettings(projectRoot, caps);
    for (Engine::Renderer::RenderServices* renderServices : renderers)
        ApplyProjectRenderSettings(*renderServices, store);

    // The editor has no game window: the display values are not applied. VSync still reads as the exported
    // game starts with it.
    Settings::PlayerDisplaySettings shippedDisplay;
    if (bool vsync = false; store.TryGetBool(kProjectWindowVsyncKey, vsync))
        shippedDisplay.VerticalSync = vsync;
    Settings::PlayerSettingsHost::SetShippedValues(
        playerSettings,
        Settings::PlayerSettingsHost::QualityFromProjectSettings(
            GetAntiAliasingSettings(store), mainRenderServices.GetLODErrorBudgetPx(), caps),
        shippedDisplay, caps);
    Settings::PlayerSettingsHost::SetTargets(
        playerSettings, [windowRenderers = std::move(windowRenderers)]
        { return Settings::PlayerSettingsTargets{windowRenderers()}; });
}

void StopApplyingPlayerSettingsToWindows(Settings::PlayerSettings& playerSettings)
{
    Settings::PlayerSettingsHost::SetTargets(playerSettings, {});
}

} // namespace GameEngine::Editor
