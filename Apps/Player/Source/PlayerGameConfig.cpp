#include "PlayerGameConfig.h"

#include "Engine/Build/PackagedGameLayout.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <system_error>

namespace GameEngine {

GameConfig LoadPlayerGameConfig(const std::filesystem::path& configPath, bool configFromArguments,
                                const std::filesystem::path& assetRoot)
{
    std::error_code ec;
    if (configFromArguments || assetRoot.empty() || std::filesystem::exists(configPath, ec))
        return LoadGameConfig(configPath);

    const std::filesystem::path projectRoot = ProjectRootForAssetRoot(assetRoot);
    const std::filesystem::path settingsPath = ProjectSettingsFilePath(projectRoot);
    if (!std::filesystem::exists(settingsPath, ec))
    {
        Logger::Log::Warning("Player: the project has no settings file '{}', so this run uses the default settings. "
                             "Name its scene with --scene, or name a game.config with --config",
                             PathToUtf8(settingsPath));
        return {};
    }

    GameConfig config = LoadProjectGameConfig(projectRoot);
    Logger::Log::Info("Player: uses the project settings '{}' (game='{}', scene='{}', pipeline='{}')",
                      PathToUtf8(settingsPath), config.gameName, config.startupScene, config.renderPipeline);
    return config;
}

} // namespace GameEngine
