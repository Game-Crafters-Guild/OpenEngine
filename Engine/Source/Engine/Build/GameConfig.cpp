#include "Engine/Build/GameConfig.h"
#include "Engine/GameUI/UIScaleProjectSettings.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <system_error>

namespace GameEngine {

using json = nlohmann::json;

static std::string NormalizeWindowModeToken(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    for (char& c : text)
    {
        if (c == '_' || c == ' ')
            c = '-';
    }
    return text;
}

bool TryParseWindowMode(std::string_view text, WindowMode& outMode)
{
    const std::string mode = NormalizeWindowModeToken(std::string(text));
    if (mode == "windowed")
    {
        outMode = WindowMode::Windowed;
        return true;
    }
    if (mode == "borderless" || mode == "borderless-fullscreen" || mode == "fullscreen")
    {
        outMode = WindowMode::BorderlessFullscreen;
        return true;
    }
    if (mode == "exclusive" || mode == "exclusive-fullscreen")
    {
        outMode = WindowMode::ExclusiveFullscreen;
        return true;
    }
    return false;
}

const char* WindowModeToString(WindowMode mode)
{
    switch (mode)
    {
    case WindowMode::BorderlessFullscreen: return "borderless";
    case WindowMode::ExclusiveFullscreen:  return "exclusive";
    default:                               return "windowed";
    }
}

static Rendering::HdrSwapchainBitDepth ParseHdrSwapchainBitDepth(const json& value)
{
    if (value.is_number_integer())
        return value.get<int>() == 16 ? Rendering::HdrSwapchainBitDepth::Float16 : Rendering::HdrSwapchainBitDepth::Bit10;
    if (value.is_string())
    {
        std::string text = value.get<std::string>();
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        text.erase(std::remove_if(text.begin(), text.end(), [](char c) {
            return c == '-' || c == '_' || c == ' ';
        }), text.end());
        if (text == "16" || text == "float16" || text == "fp16" || text == "rgba16f")
            return Rendering::HdrSwapchainBitDepth::Float16;
    }
    return Rendering::HdrSwapchainBitDepth::Bit10;
}

// A missing key or a value that is not a number keeps `out`.
static void ReadHdrMetadataFloat(const json& metadata, const char* key, float& out)
{
    if (const auto it = metadata.find(key); it != metadata.end() && it->is_number())
        out = it->get<float>();
}

// The HDR output keys, one form in a game.config's "hdr" and in a project's "rendering.hdr".
static void ReadHdrOutput(const json& hdr, GameConfig& cfg)
{
    if (hdr.contains("enabled") && hdr["enabled"].is_boolean())
        cfg.hdrEnabled = hdr["enabled"].get<bool>();
    if (hdr.contains("mode") && hdr["mode"].is_string())
        cfg.hdrMode = Rendering::HdrOutputModeFromString(hdr["mode"].get<std::string>());
    if (hdr.contains("swapchainBitDepth"))
        cfg.hdrSwapchainBitDepth = ParseHdrSwapchainBitDepth(hdr["swapchainBitDepth"]);
    if (hdr.contains("targetDisplay") && hdr["targetDisplay"].is_number_integer())
        cfg.hdrTargetDisplay = hdr["targetDisplay"].get<int>();
    if (hdr.contains("metadata") && hdr["metadata"].is_object())
    {
        const auto& metadata = hdr["metadata"];
        ReadHdrMetadataFloat(metadata, "maxMasteringLuminance", cfg.hdrStaticMetadata.maxMasteringLuminance);
        ReadHdrMetadataFloat(metadata, "minMasteringLuminance", cfg.hdrStaticMetadata.minMasteringLuminance);
        ReadHdrMetadataFloat(metadata, "maxContentLightLevel", cfg.hdrStaticMetadata.maxContentLightLevel);
        ReadHdrMetadataFloat(metadata, "maxFrameAverageLightLevel", cfg.hdrStaticMetadata.maxFrameAverageLightLevel);
        ReadHdrMetadataFloat(metadata, "paperWhiteNits", cfg.hdrStaticMetadata.paperWhiteNits);
    }
}

// The Player opens no window side outside the exported window bound. A size it changes is named in one warning with
// the size it uses.
static void ClampWindowExtent(const char* key, const std::filesystem::path& path, uint32_t& extent)
{
    const uint32_t used = std::clamp(extent, kMinExportedWindowExtent, kMaxExportedWindowExtent);
    if (used != extent)
        Logger::Log::Warning("GameConfig: {} is {} in '{}', not a whole number of pixels from {} to {}; the Player uses {}",
                             key, extent, PathToUtf8(path), kMinExportedWindowExtent, kMaxExportedWindowExtent, used);
    extent = used;
}

GameConfig LoadGameConfig(const std::filesystem::path& path)
{
    GameConfig cfg;

    std::ifstream file(path);
    if (!file.is_open())
    {
        Logger::Log::Warning("GameConfig: Could not open '{}', using defaults", PathToUtf8(path));
        return cfg;
    }

    json doc;
    try
    {
        doc = json::parse(file);
    }
    catch (const json::parse_error& e)
    {
        Logger::Log::Error("GameConfig: Parse error in '{}': {}", PathToUtf8(path), e.what());
        return cfg;
    }

    if (doc.contains("gameName") && doc["gameName"].is_string())
        cfg.gameName = doc["gameName"].get<std::string>();

    if (doc.contains("startupScene") && doc["startupScene"].is_string())
        cfg.startupScene = doc["startupScene"].get<std::string>();

    if (doc.contains("renderPipeline") && doc["renderPipeline"].is_string())
        cfg.renderPipeline = doc["renderPipeline"].get<std::string>();

    if (doc.contains("scriptAssemblyPath") && doc["scriptAssemblyPath"].is_string())
        cfg.scriptAssemblyPath = doc["scriptAssemblyPath"].get<std::string>();

    if (doc.contains("appIcon") && doc["appIcon"].is_string())
        cfg.appIconPath = doc["appIcon"].get<std::string>();

    if (const auto uiScale = doc.find(UIScaleProjectSettings::kUIScaleKey); uiScale != doc.end())
        cfg.uiScale = UIScaleProjectSettings::ReadFrom(*uiScale);

    if (doc.contains("window") && doc["window"].is_object())
    {
        const auto& w = doc["window"];
        if (w.contains("width") && w["width"].is_number_unsigned())
            cfg.windowWidth = w["width"].get<uint32_t>();
        if (w.contains("height") && w["height"].is_number_unsigned())
            cfg.windowHeight = w["height"].get<uint32_t>();
        if (w.contains("mode") && w["mode"].is_string())
        {
            WindowMode parsed = WindowMode::Windowed;
            if (TryParseWindowMode(w["mode"].get<std::string>(), parsed))
                cfg.windowMode = parsed;
            else
                Logger::Log::Warning("GameConfig: Unknown window mode '{}', using windowed", w["mode"].get<std::string>());
        }
        if (w.contains("vsync") && w["vsync"].is_boolean())
            cfg.vsync = w["vsync"].get<bool>();
    }

    if (doc.contains("hdr") && doc["hdr"].is_object())
        ReadHdrOutput(doc["hdr"], cfg);

    if (doc.contains("lod") && doc["lod"].is_object())
    {
        const auto& l = doc["lod"];
        if (l.contains("autoGenerate") && l["autoGenerate"].is_boolean())
            cfg.lod.autoGenerate = l["autoGenerate"].get<bool>();
        if (l.contains("count") && l["count"].is_number_unsigned())
            cfg.lod.count = std::clamp<uint32_t>(l["count"].get<uint32_t>(), 1u, 4u);
        if (l.contains("borderRule") && l["borderRule"].is_number_unsigned())
        {
            // Reject out-of-range values instead of clamping: clamping mapped
            // garbage to Free (the least-safe rule); an unknown value keeps
            // the SeamPlanes default, matching LodAssetSettings::Load.
            const uint32_t rule = l["borderRule"].get<uint32_t>();
            if (rule <= 2u)
                cfg.lod.borderRule = rule;
        }
        auto readFloatArray = [](const json& arr, float* out, size_t n) {
            if (!arr.is_array()) return;
            for (size_t i = 0; i < n && i < arr.size(); ++i)
                if (arr[i].is_number()) out[i] = arr[i].get<float>();
        };
        if (l.contains("ratios")) readFloatArray(l["ratios"], cfg.lod.ratios, 4);
        if (l.contains("errors")) readFloatArray(l["errors"], cfg.lod.errors, 4);
    }

    // The same "rendering" object, with the same keys, that the project this
    // was cooked from stores in .Editor/ProjectSettings.json —
    // Rendering::LodProjectSettings owns both ends, so the two cannot drift.
    if (doc.contains("rendering"))
    {
        cfg.lodSelection = Rendering::LodProjectSettings::ReadFrom(doc["rendering"], path);
        cfg.renderQuality = Rendering::AntiAliasingProjectSettings::ReadFrom(doc["rendering"]);
        cfg.directionalShadows = Rendering::DirectionalShadowProjectSettings::ReadFrom(doc["rendering"], path);
        cfg.renderLayerNames = Rendering::RenderLayerNames::ReadFrom(doc["rendering"]);
    }

    ClampWindowExtent("window.width", path, cfg.windowWidth);
    ClampWindowExtent("window.height", path, cfg.windowHeight);

    Logger::Log::Info("GameConfig: Loaded '{}' (game='{}', scene='{}', pipeline='{}')",
                      PathToUtf8(path), cfg.gameName, cfg.startupScene, cfg.renderPipeline);
    return cfg;
}

bool SaveGameConfig(const std::filesystem::path& path, const GameConfig& cfg)
{
    json doc = json::object();
    doc["gameName"] = cfg.gameName;
    UIScaleProjectSettings::WriteTo(cfg.uiScale, doc[UIScaleProjectSettings::kUIScaleKey]);
    doc["startupScene"] = cfg.startupScene;
    doc["renderPipeline"] = cfg.renderPipeline;
    doc["scriptAssemblyPath"] = cfg.scriptAssemblyPath;

    if (!cfg.appIconPath.empty())
        doc["appIcon"] = cfg.appIconPath;

    json window = json::object();
    window["width"] = cfg.windowWidth;
    window["height"] = cfg.windowHeight;
    window["mode"] = WindowModeToString(cfg.windowMode);
    window["vsync"] = cfg.vsync;
    doc["window"] = window;

    json hdr = json::object();
    hdr["enabled"] = cfg.hdrEnabled;
    hdr["mode"] = Rendering::HdrOutputModeToString(cfg.hdrMode);
    hdr["swapchainBitDepth"] = cfg.hdrSwapchainBitDepth == Rendering::HdrSwapchainBitDepth::Float16 ? 16 : 10;
    hdr["targetDisplay"] = cfg.hdrTargetDisplay;
    json metadata = json::object();
    metadata["redPrimary"] = cfg.hdrStaticMetadata.redPrimary;
    metadata["greenPrimary"] = cfg.hdrStaticMetadata.greenPrimary;
    metadata["bluePrimary"] = cfg.hdrStaticMetadata.bluePrimary;
    metadata["whitePoint"] = cfg.hdrStaticMetadata.whitePoint;
    metadata["maxMasteringLuminance"] = cfg.hdrStaticMetadata.maxMasteringLuminance;
    metadata["minMasteringLuminance"] = cfg.hdrStaticMetadata.minMasteringLuminance;
    metadata["maxContentLightLevel"] = cfg.hdrStaticMetadata.maxContentLightLevel;
    metadata["maxFrameAverageLightLevel"] = cfg.hdrStaticMetadata.maxFrameAverageLightLevel;
    metadata["paperWhiteNits"] = cfg.hdrStaticMetadata.paperWhiteNits;
    hdr["metadata"] = metadata;
    doc["hdr"] = hdr;

    json lod = json::object();
    lod["autoGenerate"] = cfg.lod.autoGenerate;
    lod["count"] = cfg.lod.count;
    lod["ratios"] = {cfg.lod.ratios[0], cfg.lod.ratios[1], cfg.lod.ratios[2], cfg.lod.ratios[3]};
    lod["errors"] = {cfg.lod.errors[0], cfg.lod.errors[1], cfg.lod.errors[2], cfg.lod.errors[3]};
    lod["borderRule"] = cfg.lod.borderRule;
    doc["lod"] = lod;

    json rendering = json::object();
    cfg.lodSelection.WriteTo(rendering);
    cfg.renderQuality.WriteTo(rendering);
    cfg.directionalShadows.WriteTo(rendering);
    cfg.renderLayerNames.WriteTo(rendering);
    doc["rendering"] = rendering;

    std::ofstream file(path);
    if (!file.is_open())
    {
        Logger::Log::Error("GameConfig: Could not write '{}'", PathToUtf8(path));
        return false;
    }

    file << doc.dump(4) << '\n';
    return file.good();
}

uint32_t ExportedWindowExtent(int64_t stored, uint32_t defaultValue)
{
    if (stored < 1)
        return defaultValue;
    return static_cast<uint32_t>(std::clamp<int64_t>(stored, kMinExportedWindowExtent, kMaxExportedWindowExtent));
}

// The settings store writes integers as signed JSON numbers. A stored value that the export does not use as written
// is named in a warning with the value the game uses.
static void ReadProjectWindowExtent(const json& doc, const char* key, const std::filesystem::path& path, uint32_t& out)
{
    const auto it = doc.find(key);
    if (it == doc.end())
        return;
    const bool whole = it->is_number_integer();
    const uint32_t used = whole ? ExportedWindowExtent(it->get<int64_t>(), out) : out;
    if (!whole || static_cast<int64_t>(used) != it->get<int64_t>())
        Logger::Log::Warning("GameConfig: {} is {} in '{}', not a whole number of pixels from {} to {}; the game uses {}",
                             key, it->dump(), PathToUtf8(path), kMinExportedWindowExtent, kMaxExportedWindowExtent,
                             used);
    out = used;
}

static void ReadProjectBool(const json& doc, const char* key, bool& out)
{
    if (const auto it = doc.find(key); it != doc.end() && it->is_boolean())
        out = it->get<bool>();
}

// A missing key or a value that is not a string reads as an empty string.
static std::string ReadProjectString(const json& doc, const char* key)
{
    const auto it = doc.find(key);
    return it != doc.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::vector<std::string> ParseProjectSceneList(std::string_view list)
{
    std::vector<std::string> scenes;
    for (std::string_view line : Split(list, '\n'))
    {
        line = TrimWhitespaceView(line);
        if (!line.empty())
            scenes.emplace_back(line);
    }
    return scenes;
}

GameConfig LoadProjectGameConfig(const std::filesystem::path& projectRoot)
{
    GameConfig cfg;
    if (projectRoot.empty())
        return cfg;

    const std::filesystem::path path = ProjectSettingsFilePath(projectRoot);
    json doc = json::object();
    if (std::ifstream file(path); file.is_open())
    {
        doc = json::parse(file, nullptr, /*allow_exceptions=*/false);
        if (!doc.is_object())
        {
            Logger::Log::Warning("GameConfig: '{}' is not a JSON object, so the game uses the default settings; fix the "
                                 "file or delete it", PathToUtf8(path));
            doc = json::object();
        }
    }
    else if (std::error_code ec; std::filesystem::exists(path, ec))
    {
        Logger::Log::Warning("GameConfig: could not open '{}', so the game uses the default settings; make the file "
                             "readable for this user", PathToUtf8(path));
    }

    if (std::string name = ReadProjectString(doc, kProjectGameNameKey); !name.empty())
        cfg.gameName = std::move(name);
    else if (!projectRoot.filename().empty())
        cfg.gameName = PathToUtf8(projectRoot.filename());

    const std::vector<std::string> buildScenes = ParseProjectSceneList(ReadProjectString(doc, kProjectBuildScenesKey));
    cfg.startupScene = buildScenes.empty() ? ReadProjectString(doc, kProjectStartupSceneKey) : buildScenes.front();

    if (WindowMode mode = WindowMode::Windowed; TryParseWindowMode(ReadProjectString(doc, kProjectWindowModeKey), mode))
        cfg.windowMode = mode;
    ReadProjectWindowExtent(doc, kProjectWindowWidthKey, path, cfg.windowWidth);
    ReadProjectWindowExtent(doc, kProjectWindowHeightKey, path, cfg.windowHeight);
    ReadProjectBool(doc, kProjectWindowVsyncKey, cfg.vsync);
    ReadProjectBool(doc, kProjectAutoGenerateLodsKey, cfg.lod.autoGenerate);

    if (const auto rendering = doc.find("rendering"); rendering != doc.end() && rendering->is_object())
    {
        if (const auto hdr = rendering->find("hdr"); hdr != rendering->end() && hdr->is_object())
            ReadHdrOutput(*hdr, cfg);
        cfg.renderPipeline = ReadProjectString(*rendering, "activeRenderPipeline");
        cfg.lodSelection = Rendering::LodProjectSettings::ReadFrom(*rendering, path);
        cfg.renderQuality = Rendering::AntiAliasingProjectSettings::ReadFrom(*rendering);
        cfg.directionalShadows = Rendering::DirectionalShadowProjectSettings::ReadFrom(*rendering, path);
        cfg.renderLayerNames = Rendering::RenderLayerNames::ReadFrom(*rendering);
    }
    if (const auto uiScale = doc.find(UIScaleProjectSettings::kUIScaleKey); uiScale != doc.end())
        cfg.uiScale = UIScaleProjectSettings::ReadFrom(*uiScale);
    return cfg;
}

std::filesystem::path ProjectSettingsFilePath(const std::filesystem::path& projectRoot)
{
    return (projectRoot / ".Editor" / "ProjectSettings.json").lexically_normal();
}

} // namespace GameEngine
