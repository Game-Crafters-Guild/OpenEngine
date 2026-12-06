#include "DebugServer/EcsSystemTimesReport.h"

#include "ECS/Systems.h"

namespace GameEngine::Editor
{

nlohmann::json BuildEcsSystemTimesReport(const ECS::SystemManager& systems)
{
    nlohmann::json rows = nlohmann::json::array();
    const auto& performance = systems.GetPerformanceData();
    // With tracking on, the performance data has one entry for each sequential slot, in slot order.
    for (size_t slot = 0; slot < performance.size(); ++slot)
    {
        const auto& perf = performance[slot];
        if (perf.UpdateCount == 0)
            continue;
        rows.push_back({{"name", perf.Name},
                        {"lastMs", perf.LastTime},
                        {"avgMs", perf.AverageTime},
                        {"maxMs", perf.MaxTime},
                        {"runsNow", systems.RunsNow(slot)}});
    }
    return rows;
}

} // namespace GameEngine::Editor
