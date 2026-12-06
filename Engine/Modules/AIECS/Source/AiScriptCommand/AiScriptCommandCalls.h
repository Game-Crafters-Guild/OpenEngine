#pragma once

#include "AIECS/AiScriptCommand/AiScriptCommand.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AIECS
{

class AiCommandData;
class AiRegistry;
struct AiCommand;

// The calls of the commands of script code of one AI tick. The walk of AiApplySystem collects their orders in entity
// order; after the walk, Run makes one call for each command that has orders, in the order of the command names.
class AiScriptCommandCalls
{
public:
    explicit AiScriptCommandCalls(const AiRegistry& registry);

    // Adds `order` of `agent` to the call of its command `script`. `hasStructData` is true when a task of script code
    // gave the order with its bytes in `data` (AiDecisionRow::StructDataSlots). Drops an order of a command that takes a
    // struct of its class and has no such bytes (a C++ task gave it), with one error for the command.
    void Collect(ECS::EntityHandle agent, const AiCommand& order, const AiScriptCommand& script,
                 const AiCommandData& data, bool hasStructData);
    // Makes the calls on the calling thread, then empties the lists and keeps their memory.
    void Run(ECS::World& world);

private:
    // The orders of one command in one AI tick: Data holds DataSize bytes for each agent.
    struct Orders
    {
        std::vector<ECS::EntityHandle> Agents;
        std::vector<uint8> Data;
    };

    // Logs one error for each command whose order from a C++ task has no data that fits.
    void ReportOrderWithoutData(uint16 command, const AiScriptCommand& script);

    const AiRegistry& m_Registry;
    // By command id.
    std::vector<Orders> m_Orders;
    // The commands that have orders in this AI tick, each once.
    std::vector<uint16> m_Pending;
    std::vector<uint16> m_Reported;
};

} // namespace GameEngine::AIECS
