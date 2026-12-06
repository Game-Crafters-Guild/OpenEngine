#pragma once

#include "Engine/Build/GameConfig.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

struct SettingsCategoryDescriptor;
class SettingsStore;

// Build settings persist in the open project's ProjectSettings.json, the file an export reads. With no project
// open, every load gives its default and every save writes nothing.
//
// An empty stored value reads as absent, so a cleared field falls back to its
// default rather than to "".
std::string LoadBuildStringSetting(const std::string& prefKey, const std::string& defaultValue = {});
void SaveBuildStringSetting(const std::string& prefKey, const std::string& value);
bool LoadBuildBoolSetting(const std::string& prefKey, bool defaultValue);
void SaveBuildBoolSetting(const std::string& prefKey, bool value);

// Whether the engine's workspace is a project the user opened. The Editor starts without one on a staging root,
// which no export reads and no project setting is saved to.
bool IsProjectOpen();

// The build settings of the project at `workspaceRoot`, loaded, or none while no project is open there (the root is
// empty or it is the staging root, `isStagingRoot`). The functions above pass the engine's workspace. With a project
// open, `outLoadError` (when given) receives what SettingsStore::Load says about the file.
std::optional<SettingsStore> OpenBuildSettingsStore(const std::filesystem::path& workspaceRoot, bool isStagingRoot,
                                                    std::string* outLoadError = nullptr);

// The workspace and build part of the `get_build_settings` debug reply: {workspaceRoot, projectOpen, buildSettings}.
// With no project open `buildSettings` holds each platform's defaults and no `settingsPath`: no file of the staging
// root is read. With a project open every value, the scene lists too, comes from the settings of `workspaceRoot`.
nlohmann::json DescribeBuildSettings(const std::filesystem::path& workspaceRoot, bool isStagingRoot);

// The card a Build page shows in place of its rows while no project is open.
inline constexpr const char* kBuildSettingsNeedProjectText = "Open a project to edit its build settings.";
// The PrepareFields of the Build page and its platform pages: with no project open in the engine's workspace,
// `page` keeps no row and shows kBuildSettingsNeedProjectText, also while explanatory cards are hidden.
void ShowBuildPageRowsOnlyWithProject(SettingsCategoryDescriptor& page);
// The same for the workspace `workspaceRoot`, open or not as OpenBuildSettingsStore reads it.
// Only the no-project test calls this form, with a folder of its own as the root.
void ShowBuildPageRowsOnlyWithProjectAt(SettingsCategoryDescriptor& page, const std::filesystem::path& workspaceRoot,
                                        bool isStagingRoot);

// Pref keys the Build page, the Build panel and the exporters share. The keys an export reads are in GameConfig.h.
inline constexpr const char* kGlobalBuildIconPrefKey = "build.globalIcon";

// The exported game's window mode (kProjectWindowModeKey): windowed when unset or not a mode.
WindowMode LoadBuildPlayerWindowMode();
void SaveBuildPlayerWindowMode(WindowMode mode);

// A stored window width or height, as text, by the export's rule (ExportedWindowExtent): a value below 1 gives
// `defaultValue`, any other value is clamped to kMinExportedWindowExtent and kMaxExportedWindowExtent.
std::string LoadBuildWindowExtent(const std::string& prefKey, uint32_t defaultValue);
// Why `text` is not a window width or height (a whole number of pixels from kMinExportedWindowExtent to
// kMaxExportedWindowExtent), or an empty string when it is one.
std::string ValidateBuildWindowExtent(const std::string& text);
// Stores an accepted `text` as a number of pixels. A refused one, or one equal to the stored value (else
// `defaultValue`), writes nothing.
void SaveBuildWindowExtent(const std::string& prefKey, const std::string& text, uint32_t defaultValue);

std::string BuildPlatformPrefKey(const std::string& platformName, const std::string& leaf);

// Scene lists are stored newline-separated under a single key.
std::vector<std::string> LoadBuildScenes(const std::string& platformName);
void SaveBuildScenes(const std::string& platformName, const std::vector<std::string>& scenes);
std::vector<std::string> LoadGlobalBuildScenes();
void SaveGlobalBuildScenes(const std::vector<std::string>& scenes);

// Reads that own a non-false default; the matching writes go through
// SaveBuildBoolSetting so the default has exactly one home.
bool LoadBuildPlatformUseGlobalScenes(const std::string& platformName);
bool LoadBuildPlatformUseGlobalIcon(const std::string& platformName);

// The scenes a build for `platformName` ships, asset-relative, in build order: the
// global list when the platform uses it and it holds a scene, else the platform's own
// list, else the project's startup scene when that scene file exists. Empty when none applies.
// Reads only the settings of the workspace `workspaceRoot`, open or not as OpenBuildSettingsStore reads it, so a
// job can call it with a copy of the root and of its flag. Empty while no project is open.
std::vector<std::string> LoadEffectiveBuildScenes(const std::string& platformName,
                                                  const std::filesystem::path& workspaceRoot, bool isStagingRoot);

std::string LoadBuildGlobalIcon();
std::string LoadBuildPlatformIcon(const std::string& platformName);

} // namespace GameEngine::Editor
