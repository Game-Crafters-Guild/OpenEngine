#pragma once

#include "Types/Types.h"
#include "UserSystemTypes.h"

#include <optional>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace ECS
{
class World;
}

namespace NativeScripting
{

struct UserSystemHook;

/// The user C++ systems of one started world: one object of each type that was registered at the start, in run order.
/// A hook can stop its own world, so a caller holds the set while hooks run, and the objects live until it lets go.
class UserSystemSet
{
public:
    explicit UserSystemSet(ECS::World& world);
    /// Destroys the objects that got OnDestroy, each with the function of its own module.
    ~UserSystemSet();
    UserSystemSet(const UserSystemSet&) = delete;
    UserSystemSet& operator=(const UserSystemSet&) = delete;

    uint64 GetWorldId() const { return m_WorldId; }

    /// Makes the objects, then calls OnStart on them.
    void Start();
    void Tick(float dt);
    void TickSimulation();
    /// Returns true when OnPostSimulation of a system ran.
    bool PostSimulate();
    /// Calls OnDestroy. The set calls no other hook after that.
    void Stop();
    /// Calls OnDestroy on the systems of one module and destroys them. Not from a hook.
    void RemoveModule(std::string_view moduleId);

private:
    struct UserSystem
    {
        RegisteredUserSystemType Registration;
        // Null when the constructor threw, or when a hard fault disabled the system.
        IUserSystem* Object = nullptr;
        bool GotOnDestroy = false;   // the object gets no second OnDestroy
        bool LostTimeLogged = false; // the log has the message for ECS::SystemRateStep::LosesTime
    };
    // The last completed tick, until its OnPostSimulation runs.
    struct PostSimulationTick
    {
        uint64 ResetGeneration;
        float DeltaTime;
    };

    template <class Runs, class Invoke>
    void ForEachSystem(const UserSystemHook& hook, Runs&& runs, Invoke&& invoke);
    template <class Runs>
    void CallOnDestroy(Runs&& runs);
    void DestroyObject(UserSystem& system);
    // False after a stop, and after a reset of the world since `resetGeneration`.
    bool RunsSince(uint64 resetGeneration) const;
    ECS::SystemRateStep NextStep(UserSystem& system) const;

    ECS::World& m_World;
    // The world's id, readable after the world is destroyed.
    uint64 m_WorldId;
    std::vector<UserSystem> m_Systems;
    std::optional<PostSimulationTick> m_PendingPostSimulation;
    bool m_IsStarted = false;
};

} // namespace NativeScripting
} // namespace GameEngine
