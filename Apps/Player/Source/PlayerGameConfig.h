#pragma once

#include "Engine/Build/GameConfig.h"

#include <filesystem>

namespace GameEngine {

// The configuration of this run. `configPath` is the game.config that --config names (`configFromArguments`), or the
// one that the build staged; either of them wins. With no staged file, a run on `assetRoot` (--asset-root as an
// absolute path, empty when not given) uses the settings of the project that holds that folder, its startup scene
// included. A project with no settings file keeps the defaults, and a warning says so.
GameConfig LoadPlayerGameConfig(const std::filesystem::path& configPath, bool configFromArguments,
                                const std::filesystem::path& assetRoot);

} // namespace GameEngine
