#pragma once

#include <nlohmann/json.hpp>

namespace GameEngine::ECS
{
class SystemManager;
}

namespace GameEngine::Editor
{

// The ecsSystems rows of get_render_stats: one row for each sequential system of `systems` that updated since
// performance tracking began, with its name, its last, average and slowest update in milliseconds, and runsNow
// (SystemManager::RunsNow: false for a disabled system and for a Play-only system in edit mode). Tracking is on.
nlohmann::json BuildEcsSystemTimesReport(const ECS::SystemManager& systems);

} // namespace GameEngine::Editor
