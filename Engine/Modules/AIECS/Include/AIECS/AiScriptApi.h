#pragma once

// The Ai script API: what a game's scripts ask of the AI entities that run an AI program. Every marked declaration
// is generated into the C# binding (Ai, and entity.Ai); a native script calls the same functions. Call them on the
// main thread, outside the AI systems: in a C# system's update or a native system's OnUpdate.

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::AIECS::Script
{

/// Posts the AI event `eventName` to this AI entity, or to each AI entity of the group when this entity is a group.
/// Each one gets the event once, at its first AI step after the next AI tick, and a transition that waits for the
/// event fires. `source` is the entity that posts the event, or no entity; its tasks read `source`, `payload0` and
/// `payload1`, two numbers that your game gives a meaning to. Returns false, with an error in the log, when no loaded
/// code registers the event name or the world runs no AI.
// @ge-script @ge-context
bool PostEvent(ECS::World& world, ECS::EntityHandle target, std::string_view eventName, ECS::EntityHandle source,
               std::uint32_t payload0 = 0, std::uint32_t payload1 = 0);

/// Sends the signal `signal`, a name of the game's list of signals (upper and lower case do not matter), to each AI
/// entity of the world whose program waits for it. Each one gets it once, at its first AI step after the next AI
/// tick. `source` is the entity that sends it, or no entity; `payload0` and `payload1` are two numbers that your game
/// gives a meaning to. Returns false, with an error in the log, when the list has no signal of that name or the
/// world runs no AI.
// @ge-script @ge-context
bool SendSignal(ECS::World& world, std::string_view signal, ECS::EntityHandle source, std::uint32_t payload0 = 0,
                std::uint32_t payload1 = 0);

/// True when a state named `state` is active in this AI entity: its deepest active state or a state above it, so
/// "Flee" is true while the entity runs "Flee > Hide". A state with no name in the file reads as "State <id>". The
/// answer is the path of the entity's last AI step, also after SetProgram until the new program's first step. False
/// for an entity with no state-tree program. A name that the program does not have, such as the old name of a renamed
/// state, answers false and logs one warning for the program and the name.
// @ge-script @ge-context
bool IsInState(ECS::World& world, ECS::EntityHandle mover, std::string_view state);

/// The name in the program file of this AI entity's deepest active state, after its last AI step. A state with no
/// name in the file reads as "State <id>". Empty for an entity with no active state-tree path: before its first step,
/// after its program was cleared, and for a utility program.
// @ge-script @ge-context
std::string GetActiveState(ECS::World& world, ECS::EntityHandle mover);

/// Makes `program`, the GUID of a .scribe or .aioptions asset, this AI entity's program; the null GUID clears it.
/// At the entity's next AI step, the tasks of its active states exit with Preempted and the new program starts at its
/// root. An asset that is not loaded yet loads first: until then the entity does not decide and its states wait, and
/// when the load or the compile fails the entity stays without a decision, with an error in the log that names the
/// asset. An event or a signal posted before the new program's first step reaches it only when that step comes while
/// the event stays (the largest cadence of the world's AI entities), so a post while the asset loads can lapse.
/// Setting the program that the entity runs changes nothing. A former GUID of a renamed asset gives the program of its
/// current GUID. Returns false, with an error in the log that names the fix, and changes nothing when the entity has
/// no AiAgent, when no AI program and no asset of the project has the GUID, when the asset is not a .scribe or
/// .aioptions asset, and when the registry is full for programs of that kind.
// @ge-script @ge-context
bool SetProgram(ECS::World& world, ECS::EntityHandle mover, const GUID& program);

} // namespace GameEngine::AIECS::Script
