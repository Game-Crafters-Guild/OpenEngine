#include "Engine/Rendering/LodProjectSettings.h"

#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace GameEngine::Rendering
{
namespace
{
std::optional<float> ReadClampedNumber(const nlohmann::json& rendering, const char* key, float minValue,
                                       float maxValue)
{
    const auto it = rendering.find(key);
    if (it == rendering.end() || !it->is_number())
        return std::nullopt;
    return std::clamp(it->get<float>(), minValue, maxValue);
}

// A view class's override pair. Absent keys leave the default (disabled at
// 100%), which resolves to the global budget unchanged — so a project that
// never opened the page behaves exactly as one with no override keys.
LodViewBudgetOverride ReadViewBudget(const nlohmann::json& rendering,
                                     const char* enabledKey, const char* percentKey)
{
    LodViewBudgetOverride result;
    if (const auto it = rendering.find(enabledKey); it != rendering.end() && it->is_boolean())
        result.Enabled = it->get<bool>();
    if (const auto percent = ReadClampedNumber(rendering, percentKey,
                                               LodProjectSettings::kMinBudgetPercent,
                                               LodProjectSettings::kMaxBudgetPercent))
        result.BudgetPercent = *percent;
    return result;
}

// Written only while enabled, matching the absent-key contract the optionals
// encode: a project that never turned an override on carries no override keys.
// Disabling ERASES the pair rather than storing "false", so the file never
// accumulates dead settings.
void WriteViewBudget(nlohmann::json& rendering, const char* enabledKey, const char* percentKey,
                     const LodViewBudgetOverride& budget)
{
    if (budget.Enabled)
    {
        rendering[enabledKey] = true;
        rendering[percentKey] = budget.BudgetPercent;
        return;
    }
    rendering.erase(enabledKey);
    rendering.erase(percentKey);
}

// The file and the text of the lodFarMatch value that the last read found; the text is empty when the key was absent.
struct LastFarMatchRead
{
    std::mutex Mutex;
    std::string Key;
};

LastFarMatchRead s_LastFarMatchRead;

// True when the read finds another file or value than the last read did. The settings page reads the file once per
// row, so one value in the file is read many times and must warn only once.
bool FarMatchReadChanged(std::string key)
{
    const std::scoped_lock lock(s_LastFarMatchRead.Mutex);
    if (s_LastFarMatchRead.Key == key)
        return false;
    s_LastFarMatchRead.Key = std::move(key);
    return true;
}

// The match preset of the key; an unknown token reads as absent. The warning names the tokens that read, once for each
// file and value that a read finds in place of another.
std::optional<Engine::Renderer::FarMatchPreset> ReadFarMatch(const nlohmann::json& rendering,
                                                             const std::filesystem::path& sourceFile)
{
    using Engine::Renderer::FarMatchPreset;
    const auto it = rendering.find(LodProjectSettings::kFarMatchKey);
    const bool changed =
        FarMatchReadChanged(PathToUtf8(sourceFile) + '\n' + (it == rendering.end() ? std::string() : it->dump()));
    if (it == rendering.end())
        return std::nullopt;
    FarMatchPreset preset = FarMatchPreset::Default;
    if (it->is_string() && Engine::Renderer::TryParseFarMatchPreset(it->get<std::string>(), preset))
        return preset;
    if (!changed)
        return std::nullopt;
    // The row of Settings > Level of Detail that writes the key is named Impostor Match.
    Logger::Log::Warning("Project Settings: Impostor Match ({}.{}) is {}. Use \"{}\", \"{}\" or \"{}\". Using \"{}\".",
                         LodProjectSettings::kRenderingKey, LodProjectSettings::kFarMatchKey, it->dump(),
                         Engine::Renderer::ToString(FarMatchPreset::Strict),
                         Engine::Renderer::ToString(FarMatchPreset::Default),
                         Engine::Renderer::ToString(FarMatchPreset::Loose),
                         Engine::Renderer::ToString(FarMatchPreset::Default));
    return std::nullopt;
}
} // namespace

LodProjectSettings LodProjectSettings::ReadFrom(const nlohmann::json& rendering,
                                                const std::filesystem::path& sourceFile)
{
    LodProjectSettings settings{};
    if (!rendering.is_object())
        return settings;

    if (const auto it = rendering.find(kModeKey); it != rendering.end() && it->is_string())
    {
        // An unrecognized token leaves the default standing rather than picking
        // a mode nobody asked for; the warning is what makes the typo findable.
        const std::string token = it->get<std::string>();
        if (!TryParseLodSelectionMode(token, settings.SelectionMode))
        {
            Logger::Log::Warning(
                "LodProjectSettings: rendering.{} is '{}', expected '{}', '{}' or '{}' — using '{}'",
                kModeKey, token, kLodSelectionModeOffToken, kLodSelectionModeCoverageToken,
                kLodSelectionModeSseToken, ToString(settings.SelectionMode));
        }
    }
    settings.ErrorBudgetPx =
        ReadClampedNumber(rendering, kErrorBudgetPxKey, kMinErrorBudgetPx, kMaxErrorBudgetPx);
    settings.SkinnedBudgetScale = ReadClampedNumber(rendering, kSkinnedBudgetScaleKey,
                                                    kMinSkinnedBudgetScale, kMaxSkinnedBudgetScale);
    settings.GameViewBudget =
        ReadViewBudget(rendering, kGameViewBudgetEnabledKey, kGameViewBudgetPercentKey);
    settings.SceneViewBudget =
        ReadViewBudget(rendering, kSceneViewBudgetEnabledKey, kSceneViewBudgetPercentKey);
    settings.CrossfadeDuration = ReadClampedNumber(rendering, kCrossfadeDurationKey,
                                                   kMinCrossfadeDuration, kMaxCrossfadeDuration);
    settings.HysteresisBand = ReadClampedNumber(rendering, kHysteresisBandKey,
                                                kMinHysteresisBand, kMaxHysteresisBand);
    settings.GlobalBias =
        ReadClampedNumber(rendering, kGlobalBiasKey, kMinLodGlobalBias, kMaxLodGlobalBias);
    settings.ShadowCasterDetail = ReadClampedNumber(rendering, kShadowCasterDetailKey,
                                                    kMinShadowCasterDetail, kMaxShadowCasterDetail);
    settings.SizeCullPx =
        ReadClampedNumber(rendering, kSizeCullPxKey, kMinLodSizeCullPx, kMaxLodSizeCullPx);
    settings.DensityBudget =
        ReadClampedNumber(rendering, kDensityBudgetKey, kMinLodDensityBudget, kMaxLodDensityBudget);
    settings.FarMatch = ReadFarMatch(rendering, sourceFile);
    return settings;
}

void LodProjectSettings::WriteTo(nlohmann::json& rendering) const
{
    rendering[kModeKey] = std::string(ToString(SelectionMode));
    if (ErrorBudgetPx.has_value())
        rendering[kErrorBudgetPxKey] = *ErrorBudgetPx;
    if (SkinnedBudgetScale.has_value())
        rendering[kSkinnedBudgetScaleKey] = *SkinnedBudgetScale;
    WriteViewBudget(rendering, kGameViewBudgetEnabledKey, kGameViewBudgetPercentKey,
                    GameViewBudget);
    WriteViewBudget(rendering, kSceneViewBudgetEnabledKey, kSceneViewBudgetPercentKey,
                    SceneViewBudget);
    if (CrossfadeDuration.has_value())
        rendering[kCrossfadeDurationKey] = *CrossfadeDuration;
    if (HysteresisBand.has_value())
        rendering[kHysteresisBandKey] = *HysteresisBand;
    if (GlobalBias.has_value())
        rendering[kGlobalBiasKey] = *GlobalBias;
    if (ShadowCasterDetail.has_value())
        rendering[kShadowCasterDetailKey] = *ShadowCasterDetail;
    if (SizeCullPx.has_value())
        rendering[kSizeCullPxKey] = *SizeCullPx;
    if (DensityBudget.has_value())
        rendering[kDensityBudgetKey] = *DensityBudget;
    if (FarMatch.has_value())
        rendering[kFarMatchKey] = std::string(Engine::Renderer::ToString(*FarMatch));
}

LodProjectSettings LodProjectSettings::Load(const std::filesystem::path& workspaceRoot)
{
    LodProjectSettings settings{};
    if (workspaceRoot.empty())
        return settings;

    const std::filesystem::path settingsPath = ProjectSettingsFilePath(workspaceRoot);
    std::ifstream file(settingsPath);
    if (!file.is_open())
        return settings;

    // A malformed settings file must not take the renderer's LOD state with it:
    // every other rendering.* consumer of this file survives a bad parse on its
    // own defaults, and a built game has no editor to repair it in.
    const nlohmann::json root = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
    if (root.is_discarded() || !root.is_object())
    {
        Logger::Log::Warning("LodProjectSettings: '{}' is not readable JSON — using defaults",
                             PathToUtf8(settingsPath));
        return settings;
    }

    const auto rendering = root.find(kRenderingKey);
    if (rendering == root.end())
        return settings;
    return ReadFrom(*rendering, settingsPath);
}

float LodProjectSettings::EffectiveErrorBudgetPx() const
{
    return ErrorBudgetPx.value_or(kDefaultLodErrorBudgetPx);
}

float LodProjectSettings::EffectiveSkinnedBudgetScale() const
{
    return SkinnedBudgetScale.value_or(kDefaultLodSkinnedBudgetScale);
}

float LodProjectSettings::EffectiveCrossfadeDuration() const
{
    return CrossfadeDuration.value_or(kDefaultCrossfadeDuration);
}

float LodProjectSettings::EffectiveHysteresisBand() const
{
    return HysteresisBand.value_or(kDefaultHysteresisBand);
}

float LodProjectSettings::EffectiveGlobalBias() const
{
    return GlobalBias.value_or(kDefaultLodGlobalBias);
}

float LodProjectSettings::EffectiveShadowCasterDetail() const
{
    return ShadowCasterDetail.value_or(kDefaultShadowCasterDetail);
}

float LodProjectSettings::EffectiveSizeCullPx() const
{
    return SizeCullPx.value_or(kDefaultLodSizeCullPx);
}

float LodProjectSettings::EffectiveDensityBudget() const
{
    return DensityBudget.value_or(kDefaultLodDensityBudget);
}

Engine::Renderer::FarMatchPreset LodProjectSettings::EffectiveFarMatch() const
{
    return FarMatch.value_or(Engine::Renderer::FarMatchPreset::Default);
}

void LodProjectSettings::ApplyTo(Engine::Renderer::RenderServices& renderServices) const
{
    // Every knob, always -- an absent key applies the engine default rather
    // than skipping the setter. On a project switch the renderer already holds
    // the OUTGOING project's values, so a skip would leak them into a project
    // whose settings page reports the default (EffectiveErrorBudgetPx).
    renderServices.SetLODErrorBudgetPx(EffectiveErrorBudgetPx());
    renderServices.SetLODSkinnedBudgetScale(EffectiveSkinnedBudgetScale());
    // Both classes always, for the same reason: an incoming project with no
    // override keys must CLEAR the outgoing project's override, not inherit it.
    renderServices.SetLODViewBudgetOverride(ViewPurpose::Game, GameViewBudget);
    renderServices.SetLODViewBudgetOverride(ViewPurpose::EditorScene, SceneViewBudget);
    Engine::Renderer::ViewLodPolicy& policy = renderServices.GetViewLodPolicy();
    policy.SetCrossfadeDuration(EffectiveCrossfadeDuration());
    policy.SetHysteresisBand(EffectiveHysteresisBand());
    policy.SetGlobalBias(EffectiveGlobalBias());
    policy.SetShadowCasterDetail(EffectiveShadowCasterDetail());
    policy.SetSizeCullPx(EffectiveSizeCullPx());
    policy.SetDensityBudget(EffectiveDensityBudget());
    policy.SetFarMatchPreset(EffectiveFarMatch());
    renderServices.GetMeshGPURegistry().SetLodSelectionMode(SelectionMode);
}

} // namespace GameEngine::Rendering
