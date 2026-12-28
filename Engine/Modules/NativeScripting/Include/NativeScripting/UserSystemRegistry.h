#pragma once

// User C++ system registry — the engine-side contract a hot-reloaded user DLL registers its
// system types into, and the lifecycle that a host runs for the systems of a world during play.
//
// A user authors a system as an ECS::SystemBase-derived struct (see <GameSDK/System.h>); the
// build-time scanner generates a registration TU that describes each one (ECS::DescribeUserSystem)
// and calls RegisterUserSystemType at module load. StartUserSystems makes one object of each
// registered type for a world and StopUserSystems destroys it, so the members of a system start
// fresh at each Play, and each started world runs objects of its own.
//
// Every hook visits the systems of a world by ascending order (UserSystemType::Order), and systems
// of equal order by name.
//
// Registrations carry the stamp of the module that loads (ECS::GetActiveRegistrationModule), so
// reloading one module (the project's, or one package's) clears and re-registers ONLY that module's
// systems while every other loaded module's systems survive.

#include "ECS/RateSchedule.h"

#include <string_view>
#include <typeinfo>

namespace GameEngine
{
namespace ECS
{
class World;
}

namespace NativeScripting
{

// Type-erased interface the bridge calls: the hooks of one system object of one world. Concrete
// impls (UserSystemAdapter<T>) live in the user DLL and forward to the user struct's optional
// lifecycle hooks. The facts about the type are in UserSystemType.
class IUserSystem
{
public:
    virtual ~IUserSystem() = default;
    virtual void OnStart(ECS::World& world) = 0;
    virtual void OnUpdate(ECS::World& world, float dt) = 0;
    virtual void OnDestroy(ECS::World& world) = 0;
    // Optional presentation preparation after engine movement and transforms,
    // before extraction. Runs exclusively on the world's calling thread.
    // Derive extraction inputs (for example renderer membership) from current
    // state; do not advance simulation, change scenes, or rewrite terrain or
    // hierarchy inputs already consumed earlier in this schedule.
    // The hook runs after both transform hierarchy passes. The host draws the
    // camera from its WorldTransform after the schedule, so a camera write here
    // shows in this frame when it reaches WorldTransform.
    // Deferred component commands remain deferred; no implicit flush occurs.
    virtual void OnPostSimulation(ECS::World&, float) {}
    // Optional fixed-step simulation hook, ticked once per fixed step (or at the type's
    // FixedUpdateRate) before the character controller and the physics step.
    virtual void OnFixedUpdate(ECS::World&, float) {}
};

// The facts about one user system type. ECS::DescribeUserSystem<T> fills them from the user struct.
struct UserSystemType
{
    // The registry copies the text, so it only has to live as long as the registration call.
    const char* Name = nullptr;
    // The user's struct, or null when the type runs none. A module registers each struct once.
    const std::type_info* StructType = nullptr;
    int Order = 0;
    // OnFixedUpdate and OnPostSimulation run only on a type that declares them.
    bool HasFixedUpdate = false;
    ECS::SystemRate FixedUpdateRate{};
    bool HasPostSimulation = false;
    // Make and free one object. Both run in the module, so the object lives on the module's own heap.
    IUserSystem* (*Create)() = nullptr;
    void (*Destroy)(IUserSystem*) = nullptr;
};

// Register a user system type for the module that loads now, at its place in the run order: ascending
// Order, then Name in character order, then module id. A started world runs it from its next start.
//
// Returns false, with a log line, for a type without a name, Create or Destroy, and for a struct that
// the module has registered already, because it would run twice. Main thread only, like the others here.
bool RegisterUserSystemType(const UserSystemType& type);

// Drop the system types of ONE module, before its code is replaced or unmapped. In each started world,
// the module's systems get OnDestroy and are destroyed before this returns. Not from a hook.
void ClearUserSystems(std::string_view moduleId);

// Drop ALL registered types and end the systems of every world, as a test does between cases. Not
// from a hook.
void ClearUserSystems();

// Main thread only, for all worlds: a start or a stop of one world changes what a tick of another one reads.
//
// Play-mode lifecycle: the editor's PlayModeManager (and the standalone Player around its game
// loop) call StartUserSystems on play-enter, TickUserSystems each play frame, and StopUserSystems
// on play-exit — so user systems run ONLY during play. Each is crash-isolated: a throwing hook is
// logged (by name) and the rest still run, and on Windows a hard fault (access violation) in a hook
// is caught — the faulting object is logged and gets no more calls, rather than taking down the host
// (passthrough on other platforms). The next StartUserSystems makes a new object.
// OnStart/OnUpdate/OnDestroy are forwarded to the user struct only if it declares them.
// Each hook has a CPU profiler row (UserSystems.<hook>, for example UserSystems.OnUpdate) with one
// child row for each system that it calls, named after the system. The late hook calls only the
// systems whose type has HasPostSimulation; UserSystems.OnFixedUpdate, once a step, only the systems
// that run in the step.
//
// Makes the world's objects, one of each registered type, then calls OnStart on them. A system whose
// constructor throws is left out until the next start. What a constructor registers belongs to its
// module, as during the load. A world that is started already keeps its systems, with a warning.
//
// Call StopUserSystems before the world is destroyed: OnDestroy takes the world, and a system that got
// OnStart is never destroyed without OnDestroy.
void StartUserSystems(ECS::World& world);
// Ticks every user system's OnUpdate with the world's gameplay delta from `dt`:
// clamped to SimulationClock::kMaxFrameDeltaSeconds, scaled by time scale and drift dilation, and 0 while paused.
// Runs nothing, with one warning, for a world that is not started.
void TickUserSystems(ECS::World& world, float dt);
/// Ticks registered user systems that declare OnFixedUpdate, for the current step of the world's SimulationClock.
/// No-op unless StartUserSystems was called for `world`. Honors each type's FixedUpdateRate, counted from the
/// clock's tick.
void TickUserSimulationSystems(ECS::World& world);
// Calls OnDestroy on the world's systems in run order, then destroys them. No other hook runs after
// that. Runs nothing for a world that is not started. A hook can stop its own world: the tick ends
// after the hook, and the objects are destroyed then.
void StopUserSystems(ECS::World& world);
// True between StartUserSystems and StopUserSystems for this world, across its resets. An engine
// system can ask on any thread: no world starts or stops its systems while other systems run.
bool AreUserSystemsStarted(const ECS::World& world);

// Consume the latest completed native tick for this exact world/reset once.
// A different view/world does not consume it. Stop, module replacement and an
// in-place world reset revoke it. No tick means no post hook (edit/pause/redraw).
// Uses the gameplay delta computed by TickUserSystems. Returns true when a late hook ran.
// Ordinary deferred ECS command semantics apply: this is not a command flush.
bool PostSimulateUserSystems(ECS::World& world);

} // namespace NativeScripting
} // namespace GameEngine
