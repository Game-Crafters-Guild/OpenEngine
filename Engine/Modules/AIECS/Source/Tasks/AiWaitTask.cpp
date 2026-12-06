// The engine's task "Wait": it succeeds when the number of AI ticks of its argument has passed since it entered. Its
// memory keeps the tick at which it entered, so a game save keeps the count, and a Wait that a sequence enters after
// another task counts from its own entry.

#include "AIECS/AiArgument.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTaskDefinition.h"

namespace GameEngine::AIECS
{
namespace
{

const AiArgument kWaitArguments[] = {
    {.Name = "ticks", .Type = AiArgumentType::WholeNumber, .Caption = "Wait time", .Unit = "ticks"},
};
// The place of "ticks" in kWaitArguments.
constexpr size_t kTicks = 0;
// The memory cell that holds the AI tick at which the task entered.
constexpr size_t kStartTickCell = 0;
constexpr uint16 kMemoryCells = 1;

void EnterWait(AiTaskContext& context)
{
    context.GetMemory()[kStartTickCell] = context.GetTick();
}

// Succeeds at the first step at or after the tick of its entry plus "ticks"; an agent with a cadence above 1 steps
// only every few ticks, so its Wait can end later than the count.
AiTaskStatus TickWait(AiTaskContext& context)
{
    uint32& start = context.GetMemory()[kStartTickCell];
    // A start after the current tick comes from a load into a world with an earlier AI tick: the count starts again.
    if (start > context.GetTick())
        start = context.GetTick();
    const uint32 waited = context.GetTick() - start;
    return waited >= context.GetArguments().GetWholeNumber(kTicks) ? AiTaskStatus::Succeeded : AiTaskStatus::Running;
}

// The engine registers the task when Engine.dll loads, outside any module, so a game module cannot take the name.
[[maybe_unused]] const uint16 s_WaitTask = AiRegistry::Get().RegisterTask({.Enter = &EnterWait,
                                                                          .Tick = &TickWait,
                                                                          .Name = "Wait",
                                                                          .Arguments = kWaitArguments,
                                                                          .MemoryCells = kMemoryCells});

} // namespace
} // namespace GameEngine::AIECS
