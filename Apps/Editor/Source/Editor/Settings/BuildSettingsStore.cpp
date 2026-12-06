#include "Editor/Settings/BuildSettingsStore.h"

#include "Core/Engine.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Build/BuildPlatforms.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/Build/PlayerBuildConfig.h"
#include "Projects/ProjectStartupScene.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <optional>

namespace GameEngine::Editor
{
namespace
{

constexpr const char* kGlobalBuildScenesPrefKey = "build.globalScenes";

// Whether `workspaceRoot` is a project the user opened: false when it is empty or it is the staging root
// (`isStagingRoot`, as EngineCore::IsWorkspaceRootFallback says).
bool IsProjectOpenAt(const std::filesystem::path& workspaceRoot, bool isStagingRoot)
{
    return !workspaceRoot.empty() && !isStagingRoot;
}

} // namespace

bool IsProjectOpen()
{
    const EngineCore& engine = EngineCore::GetInstance();
    return IsProjectOpenAt(engine.GetWorkspaceRoot(), engine.IsWorkspaceRootFallback());
}

namespace
{

// The engine's workspace, open or not.
std::optional<SettingsStore> OpenBuildSettingsStore()
{
    const EngineCore& engine = EngineCore::GetInstance();
    return Editor::OpenBuildSettingsStore(engine.GetWorkspaceRoot(), engine.IsWorkspaceRootFallback());
}

// One newline-separated scene list, trimmed of blank and whitespace-only lines
// so a stray trailing newline never becomes an empty scene entry.
std::vector<std::string> ParseSceneList(const std::string& raw)
{
    std::vector<std::string> out;
    for (std::string_view line : Split(raw, '\n'))
    {
        line = TrimWhitespaceView(line);
        if (!line.empty())
            out.emplace_back(line);
    }
    return out;
}

std::string JoinSceneList(const std::vector<std::string>& scenes)
{
    std::string raw;
    for (size_t i = 0; i < scenes.size(); ++i)
    {
        if (i)
            raw += '\n';
        raw += scenes[i];
    }
    return raw;
}

std::vector<std::string> LoadSceneList(const std::string& prefKey)
{
    const std::string raw = LoadBuildStringSetting(prefKey);
    if (raw.empty())
        return {};
    return ParseSceneList(raw);
}

// The scene list `prefKey` of `settings`; an absent key reads as an empty list.
std::vector<std::string> ReadSceneList(const SettingsStore& settings, const std::string& prefKey)
{
    std::string raw;
    settings.TryGetString(prefKey, raw);
    return ParseSceneList(raw);
}
} // namespace

std::string LoadBuildStringSetting(const std::string& prefKey, const std::string& defaultValue)
{
    std::optional<SettingsStore> prefs = OpenBuildSettingsStore();
    std::string value;
    if (!prefs || !prefs->TryGetString(prefKey, value) || value.empty())
        return defaultValue;
    return value;
}

void SaveBuildStringSetting(const std::string& prefKey, const std::string& value)
{
    std::optional<SettingsStore> prefs = OpenBuildSettingsStore();
    if (!prefs)
        return;
    std::string err;
    prefs->SetString(prefKey, value);
    prefs->Save(&err);
}

bool LoadBuildBoolSetting(const std::string& prefKey, bool defaultValue)
{
    std::optional<SettingsStore> prefs = OpenBuildSettingsStore();
    bool value = defaultValue;
    if (prefs)
        prefs->TryGetBool(prefKey, value);
    return value;
}

void SaveBuildBoolSetting(const std::string& prefKey, bool value)
{
    std::optional<SettingsStore> prefs = OpenBuildSettingsStore();
    if (!prefs)
        return;
    std::string err;
    prefs->SetBool(prefKey, value);
    prefs->Save(&err);
}

std::optional<SettingsStore> OpenBuildSettingsStore(const std::filesystem::path& workspaceRoot, bool isStagingRoot,
                                                    std::string* outLoadError)
{
    if (!IsProjectOpenAt(workspaceRoot, isStagingRoot))
        return std::nullopt;
    SettingsStore settings = OpenProjectSettings(workspaceRoot);
    settings.Load(outLoadError);
    return settings;
}

void ShowBuildPageRowsOnlyWithProject(SettingsCategoryDescriptor& page)
{
    const EngineCore& engine = EngineCore::GetInstance();
    ShowBuildPageRowsOnlyWithProjectAt(page, engine.GetWorkspaceRoot(), engine.IsWorkspaceRootFallback());
}

void ShowBuildPageRowsOnlyWithProjectAt(SettingsCategoryDescriptor& page, const std::filesystem::path& workspaceRoot,
                                        bool isStagingRoot)
{
    if (IsProjectOpenAt(workspaceRoot, isStagingRoot))
        return;
    page.Fields.clear();
    page.Description = kBuildSettingsNeedProjectText;
    page.DescriptionAlwaysVisible = true;
}

namespace
{
// The whole of `text` as a window width or height in pixels, or 0 when an export would not use it as written.
uint32_t ParseWindowExtent(const std::string& text)
{
    const std::optional<int64_t> value = ParseInt(TrimWhitespaceView(text));
    if (!value || static_cast<int64_t>(ExportedWindowExtent(*value, 0)) != *value)
        return 0;
    return static_cast<uint32_t>(*value);
}
} // namespace

std::string LoadBuildWindowExtent(const std::string& prefKey, uint32_t defaultValue)
{
    std::optional<SettingsStore> prefs = OpenBuildSettingsStore();
    int64_t value = defaultValue;
    if (prefs)
        prefs->TryGetInt64(prefKey, value);
    return std::to_string(ExportedWindowExtent(value, defaultValue));
}

std::string ValidateBuildWindowExtent(const std::string& text)
{
    if (ParseWindowExtent(text) != 0)
        return {};
    return "Enter a whole number of pixels from " + std::to_string(kMinExportedWindowExtent) + " to " +
           std::to_string(kMaxExportedWindowExtent) + ".";
}

void SaveBuildWindowExtent(const std::string& prefKey, const std::string& text, uint32_t defaultValue)
{
    const uint32_t value = ParseWindowExtent(text);
    if (value == 0)
        return;
    std::optional<SettingsStore> prefs = OpenBuildSettingsStore();
    if (!prefs)
        return;
    int64_t stored = defaultValue;
    prefs->TryGetInt64(prefKey, stored);
    if (stored == static_cast<int64_t>(value))
        return;
    std::string err;
    prefs->SetInt64(prefKey, value);
    prefs->Save(&err);
}

WindowMode LoadBuildPlayerWindowMode()
{
    WindowMode mode = WindowMode::Windowed;
    if (TryParseWindowMode(LoadBuildStringSetting(kProjectWindowModeKey), mode))
        return mode;
    return WindowMode::Windowed;
}

void SaveBuildPlayerWindowMode(WindowMode mode)
{
    SaveBuildStringSetting(kProjectWindowModeKey, WindowModeToString(mode));
}

std::string BuildPlatformPrefKey(const std::string& platformName, const std::string& leaf)
{
    return "build.platform." + platformName + "." + leaf;
}

std::vector<std::string> LoadBuildScenes(const std::string& platformName)
{
    return LoadSceneList(BuildPlatformPrefKey(platformName, "scenes"));
}

void SaveBuildScenes(const std::string& platformName, const std::vector<std::string>& scenes)
{
    SaveBuildStringSetting(BuildPlatformPrefKey(platformName, "scenes"), JoinSceneList(scenes));
}

std::vector<std::string> LoadGlobalBuildScenes()
{
    return LoadSceneList(kGlobalBuildScenesPrefKey);
}

void SaveGlobalBuildScenes(const std::vector<std::string>& scenes)
{
    SaveBuildStringSetting(kGlobalBuildScenesPrefKey, JoinSceneList(scenes));
}

namespace
{

// Whether `platformName` ships the global scene list. Default on, also with no settings: a fresh project ships every
// platform from the global list.
bool ReadUseGlobalScenes(const SettingsStore* settings, const std::string& platformName)
{
    bool useGlobalScenes = true;
    if (settings)
        settings->TryGetBool(BuildPlatformPrefKey(platformName, "useGlobalScenes"), useGlobalScenes);
    return useGlobalScenes;
}

// LoadEffectiveBuildScenes for the project at `projectRoot`, whose loaded settings are `settings`.
std::vector<std::string> ReadEffectiveBuildScenes(const SettingsStore& settings, const std::filesystem::path& projectRoot,
                                                  const std::string& platformName)
{
    if (ReadUseGlobalScenes(&settings, platformName))
    {
        std::vector<std::string> globalScenes = ReadSceneList(settings, kGlobalBuildScenesPrefKey);
        if (!globalScenes.empty())
            return globalScenes;
    }
    std::vector<std::string> platformScenes = ReadSceneList(settings, BuildPlatformPrefKey(platformName, "scenes"));
    if (!platformScenes.empty())
        return platformScenes;
    std::string startupScene = ReadProjectStartupScene(settings);
    if (!ResolveNamedScene(projectRoot / "Assets", startupScene, kProjectStartupSceneKey))
        return {};
    return {std::move(startupScene)};
}

} // namespace

bool LoadBuildPlatformUseGlobalScenes(const std::string& platformName)
{
    const std::optional<SettingsStore> settings = OpenBuildSettingsStore();
    return ReadUseGlobalScenes(settings ? &*settings : nullptr, platformName);
}

std::vector<std::string> LoadEffectiveBuildScenes(const std::string& platformName,
                                                  const std::filesystem::path& workspaceRoot, bool isStagingRoot)
{
    const std::optional<SettingsStore> settings = OpenBuildSettingsStore(workspaceRoot, isStagingRoot);
    if (!settings)
        return {};
    return ReadEffectiveBuildScenes(*settings, workspaceRoot, platformName);
}

std::string LoadBuildGlobalIcon()
{
    return LoadBuildStringSetting(kGlobalBuildIconPrefKey);
}

std::string LoadBuildPlatformIcon(const std::string& platformName)
{
    return LoadBuildStringSetting(BuildPlatformPrefKey(platformName, "icon"));
}

bool LoadBuildPlatformUseGlobalIcon(const std::string& platformName)
{
    return LoadBuildBoolSetting(BuildPlatformPrefKey(platformName, "useGlobalIcon"), true);
}

namespace
{

// The `rendering.activeRenderPipeline` object member of the settings, when it is a string.
std::optional<std::string> ReadActiveRenderPipeline(const SettingsStore& settings)
{
    const nlohmann::json& rootJson = settings.Json();
    if (!rootJson.is_object())
        return std::nullopt;
    const auto itRendering = rootJson.find("rendering");
    if (itRendering == rootJson.end() || !itRendering->is_object())
        return std::nullopt;
    const auto itPipeline = itRendering->find("activeRenderPipeline");
    if (itPipeline == itRendering->end() || !itPipeline->is_string())
        return std::nullopt;
    return itPipeline->get<std::string>();
}

// One platform's row of the project at `projectRoot`. With no settings (no project open) every value is its default
// and every scene list is empty.
nlohmann::json DescribePlatform(const BuildPlatformInfo& info, const SettingsStore* settings,
                                const std::filesystem::path& projectRoot)
{
    const std::string platform(info.Name);
    nlohmann::json platformSettings = nlohmann::json::object();
    platformSettings["name"] = platform;
    if (info.DisplayName != info.Name)
        platformSettings["displayName"] = std::string(info.DisplayName);

    std::string outputDir;
    std::string buildConfig;
    std::vector<std::string> platformScenes;
    std::vector<std::string> effectiveScenes;
    if (settings)
    {
        settings->TryGetString(BuildPlatformPrefKey(platform, "outputDir"), outputDir);
        settings->TryGetString(BuildPlatformPrefKey(platform, "buildConfig"), buildConfig);
        platformScenes = ReadSceneList(*settings, BuildPlatformPrefKey(platform, "scenes"));
        effectiveScenes = ReadEffectiveBuildScenes(*settings, projectRoot, platform);
    }
    platformSettings["useGlobalScenes"] = ReadUseGlobalScenes(settings, platform);
    platformSettings["platformScenes"] = platformScenes;
    platformSettings["effectiveScenes"] = effectiveScenes;
    platformSettings["outputDir"] = outputDir;
    platformSettings["buildConfig"] = buildConfig;
    // The configuration a build uses. The stored value stays empty until someone edits the field.
    platformSettings["effectiveBuildConfig"] =
        buildConfig.empty() ? std::string(DefaultPlayerBuildConfig()) : buildConfig;
    return platformSettings;
}

} // namespace

nlohmann::json DescribeBuildSettings(const std::filesystem::path& workspaceRoot, bool isStagingRoot)
{
    std::string settingsError;
    const std::optional<SettingsStore> settings = OpenBuildSettingsStore(workspaceRoot, isStagingRoot, &settingsError);

    nlohmann::json buildSettings = nlohmann::json::object();
    if (settings)
    {
        buildSettings["settingsPath"] = PathToUtf8(settings->GetFilePath());
        if (!settingsError.empty())
            buildSettings["settingsError"] = settingsError;
        buildSettings["globalScenes"] = ReadSceneList(*settings, kGlobalBuildScenesPrefKey);
        if (std::optional<std::string> pipeline = ReadActiveRenderPipeline(*settings))
            buildSettings["activeRenderPipeline"] = std::move(*pipeline);
    }
    else
    {
        buildSettings["globalScenes"] = nlohmann::json::array();
    }

    nlohmann::json platforms = nlohmann::json::array();
    for (const BuildPlatformInfo& info : GetBuildPlatforms())
        platforms.push_back(DescribePlatform(info, settings ? &*settings : nullptr, workspaceRoot));
    buildSettings["platforms"] = std::move(platforms);

    nlohmann::json result = nlohmann::json::object();
    result["workspaceRoot"] = PathToUtf8(workspaceRoot);
    result["projectOpen"] = settings.has_value();
    result["buildSettings"] = std::move(buildSettings);
    return result;
}

} // namespace GameEngine::Editor
