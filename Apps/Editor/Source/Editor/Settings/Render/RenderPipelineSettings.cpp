#include "Editor/Settings/Render/RenderPipelineSettings.h"
#include "Editor/Assets/AssetRelativePath.h"
#include "Editor/Settings/SettingsStore.h"

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace
{

std::filesystem::path TryExtractRenderPipelinesTail(const std::filesystem::path& absolutePath)
{
    if (absolutePath.empty())
        return {};

    std::filesystem::path tail;
    bool foundRenderPipelines = false;
    for (const auto& part : absolutePath)
    {
        const std::string segment = part.generic_string();
        if (!foundRenderPipelines)
        {
            if (!GameEngine::EqualsIgnoreCase(segment, "RenderPipelines"))
                continue;
            foundRenderPipelines = true;
        }

        tail /= part;
    }

    if (!foundRenderPipelines)
        return {};
    return tail.lexically_normal();
}

bool DoesRelativeAssetExist(const GameEngine::AssetManager& assetManager,
                            const std::filesystem::path& relativeAssetPath)
{
    if (relativeAssetPath.empty() || relativeAssetPath.is_absolute())
        return false;

    const std::filesystem::path resolvedPath = assetManager.ResolveAssetPath(relativeAssetPath);
    if (resolvedPath.empty())
        return false;

    std::error_code ec;
    return std::filesystem::exists(resolvedPath, ec);
}

} // namespace

namespace GameEngine::Editor
{

std::filesystem::path NormalizeConfiguredRenderPipelinePath(const std::filesystem::path& configuredPath,
                                                           const AssetManager& assetManager,
                                                           bool& outWasMigrated)
{
    outWasMigrated = false;
    if (configuredPath.empty())
        return {};

    std::filesystem::path normalized = configuredPath.lexically_normal();
    if (!normalized.is_absolute())
    {
        std::string generic = normalized.generic_string();
        constexpr const char* kAssetsPrefix = "Assets/";
        if (generic.starts_with(kAssetsPrefix))
        {
            normalized = std::filesystem::path(generic.substr(std::char_traits<char>::length(kAssetsPrefix))).lexically_normal();
            outWasMigrated = true;
        }

        generic = normalized.generic_string();
        if (generic.empty() || generic == "." || generic.starts_with(".."))
            return {};
        return normalized;
    }

    outWasMigrated = true;

    // A path that is an asset root itself names no pipeline.
    if (const std::string relative = TryMakeAssetRelativePathString(assetManager, normalized);
        !relative.empty() && relative != ".")
        return std::filesystem::path(relative).lexically_normal();

    if (const std::filesystem::path tail = TryExtractRenderPipelinesTail(normalized); !tail.empty() &&
        DoesRelativeAssetExist(assetManager, tail))
    {
        return tail;
    }

    if (!normalized.filename().empty())
    {
        const std::filesystem::path byName = (std::filesystem::path("RenderPipelines") / normalized.filename()).lexically_normal();
        if (DoesRelativeAssetExist(assetManager, byName))
            return byName;
    }

    return {};
}

bool PersistActiveRenderPipelinePathToProjectSettings(SettingsStore& store,
                                                      const std::filesystem::path& pipelinePath,
                                                      const char* contextLabel)
{
    auto& root = store.Json();
    if (!root.is_object())
        root = nlohmann::json::object();

    auto& rendering = root["rendering"];
    if (!rendering.is_object())
        rendering = nlohmann::json::object();

    rendering["activeRenderPipeline"] = pipelinePath.generic_string();

    std::string saveErr;
    if (!store.Save(&saveErr))
    {
        Logger::Log::Warning("Editor: {} failed to persist active render pipeline setting '{}': {}",
                             contextLabel ? contextLabel : "active-render-pipeline-save",
                             pipelinePath.generic_string(),
                             saveErr);
        return false;
    }
    return true;
}

std::filesystem::path LoadActiveRenderPipelinePathFromProjectSettings(const std::filesystem::path& workspaceRoot)
{
    SettingsStore store = OpenProjectSettings(workspaceRoot);
    std::string err;
    (void)store.Load(&err);

    const auto& root = store.Json();
    if (!root.is_object())
        return {};

    const auto itR = root.find("rendering");
    if (itR == root.end() || !itR->is_object())
        return {};

    std::filesystem::path configuredPath;
    const auto& r = *itR;
    try
    {
        const auto itP = r.find("activeRenderPipeline");
        if (itP != r.end() && itP->is_string())
        {
            const std::string s = itP->get<std::string>();
            if (!s.empty())
                configuredPath = std::filesystem::path(s);
        }
    }
    catch (...)
    {
    }

    if (configuredPath.empty())
        return {};

    auto& assetManager = EngineCore::GetInstance().GetAssetManager();
    bool wasMigrated = false;
    const std::filesystem::path normalizedPath =
        NormalizeConfiguredRenderPipelinePath(configuredPath, assetManager, wasMigrated);

    if (normalizedPath.empty())
    {
        if (configuredPath.is_absolute())
        {
            const std::filesystem::path fallback = std::filesystem::path("RenderPipelines/ForwardPlus.rendergraph");
            Logger::Log::Warning(
                "Editor: active render pipeline setting '{}' is absolute and cannot be resolved in current asset roots; "
                "falling back to '{}'.",
                configuredPath.generic_string(),
                fallback.generic_string());
            (void)PersistActiveRenderPipelinePathToProjectSettings(store, fallback, "active-render-pipeline-fallback");
            return fallback;
        }

        Logger::Log::Warning("Editor: ignoring invalid active render pipeline setting '{}'.",
                             configuredPath.generic_string());
        return {};
    }

    const std::string configuredValue = configuredPath.lexically_normal().generic_string();
    const std::string normalizedValue = normalizedPath.generic_string();
    if (wasMigrated || configuredValue != normalizedValue)
    {
        Logger::Log::Info("Editor: normalized active render pipeline setting '{}' -> '{}'.",
                          configuredValue,
                          normalizedValue);
        (void)PersistActiveRenderPipelinePathToProjectSettings(store, normalizedPath, "active-render-pipeline-migrate");
    }

    return normalizedPath;
}

} // namespace GameEngine::Editor
