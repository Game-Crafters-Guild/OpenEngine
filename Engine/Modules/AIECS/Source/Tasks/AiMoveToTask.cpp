// The engine's task "MoveTo": it orders the agent's NavigationAgent to walk to a point, succeeds when the agent
// arrives, and fails when the navigation cannot reach the point. A task only reads the world, so two order functions
// give and drop the order on the main thread (AiApplySystem). The task's memory keeps the order.

#include "AIECS/AiArgument.h"
#include "AIECS/AiCommand.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTaskDefinition.h"
#include "AIECS/Components/AiCells/AiCells.h"
#include "Components/Navigation/NavigationAgent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"

#include <bit>
#include <span>

namespace GameEngine::AIECS
{
namespace
{

const AiArgument kMoveToArguments[] = {
    {.Name = "point", .Type = AiArgumentType::Vector3, .Caption = "Point", .Unit = "m"},
};
// The place of "point" in kMoveToArguments.
constexpr size_t kPoint = 0;

// The memory of the task. The AI tick at which the task gave its last order, plus 1; 0 before its first order.
constexpr uint16 kOrderTickCell = 0;
// The point of the order as the bits of its X, Y and Z, in three cells, for ApplyMoveTo.
constexpr uint16 kPointCell = 1;
// The navigation's number of the order (NavigationAgentState::Order), which ApplyMoveTo writes.
constexpr uint16 kOrderNumberCell = 4;
constexpr uint16 kMemoryCells = 5;
// The order number that a stop names for the order of the same decision, whose number is not known yet. The
// navigation numbers its orders from 1.
constexpr uint32 kOrderOfThisDecision = 0;

// The point of the order that the task's memory holds.
Mathematics::Vector3 PointOfOrder(std::span<const uint32> memory)
{
    return {std::bit_cast<float32>(memory[kPointCell]), std::bit_cast<float32>(memory[kPointCell + 1]),
            std::bit_cast<float32>(memory[kPointCell + 2])};
}

// Gives the agent the order to walk to the point in the task's memory, whose first cell in the agent's cells is
// AiCommand::Argument, and writes the navigation's number of the order into that memory.
void ApplyMoveTo(ECS::World& world, ECS::EntityHandle agent, const AiCommand& command)
{
    const std::span<uint32> memory = FindTaskMemory(world, agent, command.Argument, kMemoryCells);
    if (memory.empty())
        return;
    if (!Navigation::SetDestination(world, agent, Mathematics::WorldPosition::FromVector3(PointOfOrder(memory))))
        return;
    memory[kOrderNumberCell] = world.GetComponent<Components::NavigationAgentState>(agent)->Order;
}

// Stops the agent and drops its order when the order is still the one that MoveTo gave: AiCommand::Argument is its
// number, or kOrderOfThisDecision. An order that other code gave since stays.
void ApplyStop(ECS::World& world, ECS::EntityHandle agent, const AiCommand& command)
{
    const auto* state = world.GetComponent<Components::NavigationAgentState>(agent);
    const uint32 order = static_cast<uint32>(command.Argument);
    if (state != nullptr && (order == kOrderOfThisDecision || state->Order == order))
        Navigation::ClearDestination(world, agent);
}

// No names: the number of each order is a cell or an order of the MoveTo task, which no other task can give.
const uint16 s_MoveToCommand = AiRegistry::Get().RegisterCommand(&ApplyMoveTo, {});
const uint16 s_StopCommand = AiRegistry::Get().RegisterCommand(&ApplyStop, {});

// Writes the point and the tick of the order into the memory and issues ApplyMoveTo. Gives no order when the memory is
// not in the agent's cells or the decision holds its most orders; the next tick tries again.
void GiveOrder(AiTaskContext& context)
{
    const uint16 first = context.GetFirstMemoryCell();
    if (first == AiTaskContext::kNoCell)
        return;
    const std::span<uint32> memory = context.GetMemory();
    const Mathematics::Vector3 point = context.GetArguments().GetVector3(kPoint);
    memory[kPointCell] = std::bit_cast<uint32>(point.x);
    memory[kPointCell + 1] = std::bit_cast<uint32>(point.y);
    memory[kPointCell + 2] = std::bit_cast<uint32>(point.z);
    if (context.IssueCommand({.Target = context.GetAgent(), .Argument = first, .Type = s_MoveToCommand}))
        memory[kOrderTickCell] = context.GetTick() + 1;
}

void EnterMoveTo(AiTaskContext& context)
{
    GiveOrder(context);
}

AiTaskStatus TickMoveTo(AiTaskContext& context)
{
    const ECS::World& world = context.GetWorld();
    const ECS::EntityHandle agent = context.GetAgent();
    if (!world.HasComponent<Components::NavigationAgent>(agent))
    {
        Logger::Log::Error("MoveTo: the agent {} has no NavigationAgent, so it cannot walk and the task fails. Add a "
                           "NavigationAgent to the agent.",
                           agent.ToString());
        return AiTaskStatus::Failed;
    }
    const std::span<uint32> memory = context.GetMemory();
    const uint32 orderTick = memory[kOrderTickCell];
    if (orderTick == 0)
    {
        GiveOrder(context);
        return AiTaskStatus::Running;
    }
    // The order applies when the decision ends: until then the status belongs to the agent's earlier order.
    if (orderTick == context.GetTick() + 1)
        return AiTaskStatus::Running;
    const Navigation::AgentStatus status = Navigation::ReadAgentStatus(world, agent);
    if (status.State == Navigation::AgentState::Idle)
    {
        // The order is gone: a game save does not keep it, and game code can drop it. Give it again.
        GiveOrder(context);
        return AiTaskStatus::Running;
    }
    const Mathematics::Vector3 point = PointOfOrder(memory);
    // The status is of another order when other code ordered the agent since: it says nothing of the task's order.
    if (world.GetComponent<Components::NavigationAgentState>(agent)->Order != memory[kOrderNumberCell])
    {
        Logger::Log::Warning("MoveTo: other code gave the agent {} another order while the task walked it to ({}, {}, "
                             "{}), so the task fails and the agent keeps the other order. Give the agent one order "
                             "at a time.",
                             agent.ToString(), point.x, point.y, point.z);
        return AiTaskStatus::Failed;
    }
    switch (status.State)
    {
    case Navigation::AgentState::Idle:
    case Navigation::AgentState::Waiting:
    case Navigation::AgentState::Walking:
        return AiTaskStatus::Running;
    case Navigation::AgentState::Arrived:
        return AiTaskStatus::Succeeded;
    case Navigation::AgentState::Failed:
        break;
    }
    Logger::Log::Warning("MoveTo: the agent {} cannot reach ({}, {}, {}), so the task fails. {}", agent.ToString(),
                         point.x, point.y, point.z, Navigation::FormatAgentStatus(status));
    return AiTaskStatus::Failed;
}

// An exit before the agent arrives drops the order that the task gave, and only that order.
void ExitMoveTo(AiTaskContext& context, AiTaskExitReason reason)
{
    const std::span<uint32> memory = context.GetMemory();
    if (reason == AiTaskExitReason::Completed || memory[kOrderTickCell] == 0)
        return;
    const bool givenNow = memory[kOrderTickCell] == context.GetTick() + 1;
    const uint32 order = givenNow ? kOrderOfThisDecision : memory[kOrderNumberCell];
    if (givenNow || order != kOrderOfThisDecision)
        context.IssueCommand({.Target = context.GetAgent(), .Argument = static_cast<int32>(order), .Type = s_StopCommand});
}

// The engine registers the task when Engine.dll loads, outside any module, so a game module cannot take the name.
[[maybe_unused]] const uint16 s_MoveToTask = AiRegistry::Get().RegisterTask({.Enter = &EnterMoveTo,
                                                                            .Tick = &TickMoveTo,
                                                                            .Exit = &ExitMoveTo,
                                                                            .Name = "MoveTo",
                                                                            .Arguments = kMoveToArguments,
                                                                            .MemoryCells = kMemoryCells});

} // namespace
} // namespace GameEngine::AIECS
