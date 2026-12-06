#pragma once

#include "AiDecisionRow.h"
#include "AiScriptCommand/AiScriptCommandCalls.h"
#include "ECS/Systems.h"

#include <memory>
#include <vector>

namespace GameEngine::AIECS
{

class AiCommandData;
class AiRegistry;

/// Carries out the orders of this AI tick's decisions through the registered command functions,
/// on the main thread, in entity order, so the result does not depend on the job split. The orders of
/// commands of script code run after the walk, in one call for each such command (AiScriptCommandCalls).
class AiApplySystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    /// `commandData` is the data of the orders of the tasks of script code that AiDecideSystem fills.
    AiApplySystem(const AiRegistry& registry, std::shared_ptr<std::vector<AiDecisionRow>> rows,
                  std::shared_ptr<AiCommandData> commandData);

    void Update(ECS::World& world, float32 deltaTime) override;
    const char* GetName() const override { return "AiApplySystem"; }
    bool RequiresExclusiveUpdate() const override { return true; }

private:
    // Logs one error for each command type that a task issued and that is not registered.
    void ReportUnregisteredCommand(uint16 type);

    const AiRegistry& m_Registry;
    std::shared_ptr<std::vector<AiDecisionRow>> m_Rows;
    std::shared_ptr<AiCommandData> m_CommandData;
    AiScriptCommandCalls m_ScriptCommands;
    std::vector<uint16> m_ReportedCommands;
};

} // namespace GameEngine::AIECS
