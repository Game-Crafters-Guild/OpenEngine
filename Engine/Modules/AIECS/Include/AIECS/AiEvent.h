#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <array>
#include <type_traits>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AIECS
{

/// A message to one agent or one group, or a signal. Each addressed agent gets it once, at its first step after
/// Tick, whatever its cadence; it stays for the largest cadence of the world's agents. A transition "on": "event"
/// or "on": "signal" fires on it.
struct AiEvent
{
    /// The id that AiRegistry::RegisterEventType returned for the event name, or a signal's number
    /// (kSignalTypeBit set) that AiRegistry::FindSignal returned.
    uint16 Type = 0;
    /// The entity that posted the event; an invalid handle for game code with no entity.
    ECS::EntityHandle Source;
    /// An agent, or a group entity: each agent whose AiAgent::Group is the target gets the event. Invalid for a
    /// signal: each agent whose program waits for it gets it.
    ECS::EntityHandle Target;
    /// The AI tick of the post. PostAiEvent and AiTaskContext::PostEvent set it.
    uint32 Tick = 0;
    /// Two values that the game gives a meaning to, for the tasks that read the event.
    std::array<uint32, 2> Payload{};
};

static_assert(std::is_trivially_copyable_v<AiEvent>);

/// The bit of AiEvent::Type that marks the number of a signal (AIECS/AiSignal.h). An event type never has it.
inline constexpr uint16 kSignalTypeBit = 0x8000;

/// True when `type` is the number of a signal, not the type of an event.
constexpr bool IsSignalType(uint16 type)
{
    return (type & kSignalTypeBit) != 0;
}

/// Posts an event from game code on the main thread, while no AI system runs. Sets AiEvent::Tick to the
/// world's AI tick. Events of one tick reach the agents ordered by Source, then in post order.
/// @return false when the world has no AiClock singleton or the type is a signal's number; an error names the fix.
/// An accepted event waits for the next AI tick of the world. A world without AI systems never delivers it.
bool PostAiEvent(ECS::World& world, AiEvent event);

/// Sends `signal` (from AiRegistry::FindSignal) on the main thread, as PostAiEvent posts, to each agent of the world
/// whose program waits for it. `source` is the sender or an invalid handle.
/// @return false, with an error that names the fix, for a world with no AI systems, kNoId or an event's type.
bool SendAiSignal(ECS::World& world, uint16 signal, ECS::EntityHandle source, std::array<uint32, 2> payload = {});

} // namespace GameEngine::AIECS
