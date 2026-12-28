#pragma once

#include "Engine/Rendering/AntiAliasingProjectSettings.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/RenderLayerNames.h"
#include "Rendering/Core/Device.h"
#include "Types/Types.h"
#include "UI/UIScaleSettings.h"
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine {

enum class WindowMode : uint8_t
{
    Windowed,
    BorderlessFullscreen,
    ExclusiveFullscreen
};

// Project-global LOD import defaults shipped to the packaged Player. Seeds the
// engine's LODImportSettings singleton at boot (the editor seeds it from its
// SettingsStore instead). Per-asset overrides travel separately in the staged
// .assetmanifest kv.
struct LodImportConfig
{
    // Default-on so packaged builds match the editor default.
    bool autoGenerate = true;
    uint32_t count = 4;
    float ratios[4] = {1.0f, 0.5f, 0.25f, 0.10f};
    float errors[4] = {0.0f, 0.06f, 0.16f, 0.35f};
    // MeshLODBorderRule value: 0 = SeamPlanes (lock only kit-seam borders on
    // the AABB face planes), 1 = LockAll, 2 = Free. Matches the editor /
    // engine default (see MeshLODConfig).
    uint32_t borderRule = 0;
};

struct GameConfig
{
    std::string gameName = "My Game";
    std::string startupScene;       // asset-relative, e.g. "Scenes/Main.scene"
    std::string renderPipeline;     // asset-relative, e.g. "RenderPipelines/ForwardPlus.rendergraph"

    LodImportConfig lod;

    // Runtime LOD SELECTION, distinct from the import defaults above: which
    // mapping seeds each mesh's switch points and how much error it may spend.
    // Authored per project as rendering.lod* and copied here at package time
    // (BuildPipeline::WriteGameConfig), because `.Editor/` never ships. The
    // Player applies it to RenderServices at startup.
    Rendering::LodProjectSettings lodSelection;

    // The project's anti-aliasing, render-scale and pixel-density defaults (the rendering.* keys), copied at
    // package time and applied to RenderServices at startup, so the game draws as the editor previewed, SSAA
    // included. A Camera's own overrides still win for its view.
    Rendering::AntiAliasingProjectSettings renderQuality;

    // The size and projection of the sun's shadow map (rendering.directionalShadow*), copied from the project at
    // package time and applied at startup, so a built game draws the sun's shadow at the size the editor used.
    Rendering::DirectionalShadowProjectSettings directionalShadows;

    // The project's render layer names (rendering.renderLayerNames), copied from the project at
    // package time; the Player sets them at startup, so a game's RenderLayers.Find answers with them.
    Rendering::RenderLayerNames renderLayerNames;

    // Window: the size and mode the runtime creates its window with at startup.
    uint32_t windowWidth = 1920;
    uint32_t windowHeight = 1080;
    WindowMode windowMode = WindowMode::Windowed;
    bool vsync = true;
    UI::UIScaleSettings uiScale;

    // HDR output for shipped builds. HDR10 PQ is the default mode when enabled.
    bool hdrEnabled = false;
    Rendering::HdrOutputMode hdrMode = Rendering::HdrOutputMode::HDR10_PQ;
    Rendering::HdrSwapchainBitDepth hdrSwapchainBitDepth = Rendering::HdrSwapchainBitDepth::Bit10;
    int hdrTargetDisplay = -1;
    Rendering::HdrStaticMetadata hdrStaticMetadata{};

    // The C# script assembly, absolute or relative to the Player's content root (the executable's
    // folder, Contents/Resources in a macOS bundle), also when --config names another game.config.
    // Empty: the game has no C# scripts. A package names the assembly that its build staged.
    std::string scriptAssemblyPath;

    // Branding
    std::string appIconPath; // optional, for exe icon / macOS bundle
};

/// Parse a window mode string (game.config, CLI, env). Accepts windowed, borderless,
/// fullscreen (alias for borderless), exclusive, and hyphenated variants.
bool TryParseWindowMode(std::string_view text, WindowMode& outMode);

/// Serialize a window mode for game.config and build settings.
const char* WindowModeToString(WindowMode mode);

/// Load a GameConfig from a JSON file. Returns default config on parse failure.
GameConfig LoadGameConfig(const std::filesystem::path& path);

/// Save a GameConfig to a JSON file.
bool SaveGameConfig(const std::filesystem::path& path, const GameConfig& cfg);

/// The path of the project settings file of the project at `projectRoot`: the file that the Editor's settings
/// panels write and the Engine's readers read. Returns `<projectRoot>/.Editor/ProjectSettings.json`,
/// lexically normalized; a relative or empty root gives a relative path. The file does not have to exist.
std::filesystem::path ProjectSettingsFilePath(const std::filesystem::path& projectRoot);

// The keys of a project's settings file that LoadProjectGameConfig reads and the Editor's settings rows write.
inline constexpr const char* kProjectGameNameKey = "build.gameName";
inline constexpr const char* kProjectWindowModeKey = "build.player.windowMode";
inline constexpr const char* kProjectWindowWidthKey = "window.width";
inline constexpr const char* kProjectWindowHeightKey = "window.height";
inline constexpr const char* kProjectWindowVsyncKey = "window.vsync";
inline constexpr const char* kProjectAutoGenerateLodsKey = "import.autoGenerateLODs";
/// The project's scenes in build order: one asset-relative path ("Scenes/Main.scene") on each line.
inline constexpr const char* kProjectBuildScenesKey = "build.globalScenes";
/// The scene the Editor opens with a project that has no build scenes, asset-relative.
inline constexpr const char* kProjectStartupSceneKey = "project.startupScene";

/// The scenes of a stored scene list, such as the value of kProjectBuildScenesKey: one on each line, without the
/// whitespace around it. Blank lines give no scene.
std::vector<std::string> ParseProjectSceneList(std::string_view list);

/// The largest width or height, in pixels, of a recorded movie's frame (--movie-width, --movie-height, the Editor's
/// movie recorder). The Player's window has its own bound, below.
inline constexpr uint32_t kMaxPlayerFrameExtent = 16384;

/// The smallest and the largest width or height, in pixels, of the window the Player opens from a `game.config`:
/// LoadGameConfig clamps the window to them, the Build page's rows store no size outside them, and an export ships
/// none.
inline constexpr uint32_t kMinExportedWindowExtent = 320;
inline constexpr uint32_t kMaxExportedWindowExtent = 7680;

/// The window width or height an export uses for a `stored` one: below 1 gives `defaultValue`; any other value is
/// clamped to kMinExportedWindowExtent and kMaxExportedWindowExtent.
uint32_t ExportedWindowExtent(int64_t stored, uint32_t defaultValue);

/// The game config of the project at `projectRoot`, read from its project settings file (the keys above): what a
/// Player started on the project's Assets folder uses, and what an export ships with the scene and the render pipeline
/// of that build. The startup scene is the first build scene, else kProjectStartupSceneKey; the files do not have to
/// exist. A missing file or key, or a value of the wrong type, keeps the default. A file that cannot be opened or is
/// not a JSON object, and a window size not used as written, log a warning. An empty root gives the defaults, named
/// "My Game".
GameConfig LoadProjectGameConfig(const std::filesystem::path& projectRoot);

} // namespace GameEngine
