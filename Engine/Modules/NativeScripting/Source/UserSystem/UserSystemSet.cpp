#include "UserSystemSet.h"

#include "Core/CpuProfiler.h"
#include "ECS/Entity.h" // World
#include "ECS/ModuleRegistration.h"
#include "ECS/SimulationClock.h"
#include "GuardedUserInvoke.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <exception>
#include <utility>

#ifdef _WIN32
#include <excpt.h>
#endif

namespace GameEngine
{
namespace NativeScripting
{

#ifdef _WIN32
// The only statement in the __try is an indirect call, so no C++ object needs unwinding (C2712 under
// /EHsc). A hard fault in the thunk returns false and the caller disables the system. The thunk's
// callable catches C++ exceptions, so __except sees hardware faults only.
bool GuardedInvokeRaw(GuardedThunk thunk, void* context) noexcept
{
    __try
    {
        thunk(context);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
#endif

// A lifecycle hook: its name in log lines and the name of its CPU profiler row.
struct UserSystemHook
{
    const char* Name;
    const char* ScopeName;
};

namespace
{
constexpr UserSystemHook kStartHook{"OnStart", "UserSystems.OnStart"};
constexpr UserSystemHook kUpdateHook{"OnUpdate", "UserSystems.OnUpdate"};
constexpr UserSystemHook kFixedUpdateHook{"OnFixedUpdate", "UserSystems.OnFixedUpdate"};
constexpr UserSystemHook kPostSimulationHook{"OnPostSimulation", "UserSystems.OnPostSimulation"};
constexpr UserSystemHook kDestroyHook{"OnDestroy", "UserSystems.OnDestroy"};

// Calls user code of the system `name`, isolated so a buggy script can't take down the host (most
// importantly not during play-exit teardown, where a crash would lose unsaved scene edits). Two
// layers: the inner try/catch logs a thrown C++ exception and lets the rest run; GuardedUserInvoke
// additionally catches a HARD fault (access violation) on Windows and, on fault, logs it and sets
// `object` to null. The faulty object is not destroyed, because its state is not known.
// Off Windows the guard is a passthrough — a hard fault dies via the process signal handlers.
template <class Fn>
void InvokeIsolated(IUserSystem*& object, const char* name, const char* call, Fn&& invoke)
{
    const bool completed = GuardedUserInvoke(
        [&]
        {
            try
            {
                invoke();
            }
            catch (const std::exception& e)
            {
                Logger::Log::Error("[NativeScripting] user system '{}' {} threw: {}", name, call, e.what());
            }
            catch (...)
            {
                Logger::Log::Error("[NativeScripting] user system '{}' {} threw a non-standard exception", name, call);
            }
        });
    if (!completed)
    {
        Logger::Log::Error("[NativeScripting] user system '{}' {} hard-faulted (access violation); "
                           "it stays disabled until the systems of its world start again — fix required",
                           name, call);
        object = nullptr;
    }
}
} // namespace

UserSystemSet::UserSystemSet(ECS::World& world)
    : m_World(world)
    , m_WorldId(world.GetWorldId())
{
    const std::vector<RegisteredUserSystemType>& types = RegisteredUserSystemTypes();
    m_Systems.reserve(types.size());
    for (const RegisteredUserSystemType& type : types)
        m_Systems.push_back(UserSystem{type});
}

UserSystemSet::~UserSystemSet()
{
    for (UserSystem& system : m_Systems)
        DestroyObject(system);
}

// Calls a hook on every system that has an object and that `runs` accepts, each one isolated. The
// hook's CPU profiler row holds one row for each system that it calls.
template <class Runs, class Invoke>
void UserSystemSet::ForEachSystem(const UserSystemHook& hook, Runs&& runs, Invoke&& invoke)
{
    const Profiling::ScopedCpuProfile hookScope(hook.ScopeName);
    for (UserSystem& system : m_Systems)
    {
        if (!system.Object || !runs(system))
            continue;
        const char* name = system.Registration.Type.Name;
        const Profiling::ScopedCpuProfile systemScope(name);
        InvokeIsolated(system.Object, name, hook.Name, [&] { invoke(*system.Object); });
    }
}

void UserSystemSet::Start()
{
    m_IsStarted = true;
    for (UserSystem& system : m_Systems)
    {
        // A constructor can stop the world.
        if (!m_IsStarted)
            break;
        const UserSystemType& type = system.Registration.Type;
        const ECS::ModuleRegistrationStamp& module = system.Registration.Module;
        const ECS::ActiveRegistrationModuleScope moduleScope(module.ModuleId, module.Generation);
        InvokeIsolated(system.Object, type.Name, "constructor", [&] { system.Object = type.Create(); });
    }
    ForEachSystem(
        kStartHook, [this](const UserSystem&) { return m_IsStarted; },
        [this](IUserSystem& system) { system.OnStart(m_World); });
}

void UserSystemSet::Tick(float dt)
{
    const uint64 resetGeneration = m_World.GetLifecycleResetGeneration();
    const float gameplayDelta =
        static_cast<float>(m_World.GetSimulationClock().ComputeGameplayDeltaSeconds(static_cast<float64>(dt)));
    m_PendingPostSimulation.reset();
    ForEachSystem(
        kUpdateHook, [this](const UserSystem&) { return m_IsStarted; },
        [this, gameplayDelta](IUserSystem& system) { system.OnUpdate(m_World, gameplayDelta); });
    // A scene transition inside OnUpdate must not deliver a late callback
    // against a different scene from the one whose tick just began.
    if (RunsSince(resetGeneration))
        m_PendingPostSimulation = PostSimulationTick{resetGeneration, gameplayDelta};
}

void UserSystemSet::TickSimulation()
{
    const uint64 resetGeneration = m_World.GetLifecycleResetGeneration();
    ECS::SystemRateStep step{};
    ForEachSystem(
        kFixedUpdateHook,
        [this, resetGeneration, &step](UserSystem& system)
        {
            if (!system.Registration.Type.HasFixedUpdate || !RunsSince(resetGeneration))
                return false;
            step = NextStep(system);
            return step.Steps > 0u;
        },
        [this, resetGeneration, &step](IUserSystem& system)
        {
            for (uint32 stepIndex = 0u; stepIndex < step.Steps && RunsSince(resetGeneration); ++stepIndex)
                system.OnFixedUpdate(m_World, step.StepDelta);
        });
}

bool UserSystemSet::PostSimulate()
{
    // Consumed before any user code runs.
    const std::optional<PostSimulationTick> tick = std::exchange(m_PendingPostSimulation, std::nullopt);
    if (!tick || !RunsSince(tick->ResetGeneration))
        return false;
    bool dispatched = false;
    ForEachSystem(
        kPostSimulationHook,
        [this, &tick](const UserSystem& system)
        { return system.Registration.Type.HasPostSimulation && RunsSince(tick->ResetGeneration); },
        [this, &tick, &dispatched](IUserSystem& system)
        {
            dispatched = true;
            system.OnPostSimulation(m_World, tick->DeltaTime);
        });
    return dispatched;
}

void UserSystemSet::Stop()
{
    m_IsStarted = false;
    CallOnDestroy([](const UserSystem&) { return true; });
}

void UserSystemSet::RemoveModule(std::string_view moduleId)
{
    const auto isOfModule = [moduleId](const UserSystem& system)
    { return system.Registration.Module.ModuleId == moduleId; };
    m_PendingPostSimulation.reset();
    CallOnDestroy(isOfModule);
    for (UserSystem& system : m_Systems)
    {
        if (isOfModule(system))
            DestroyObject(system);
    }
    std::erase_if(m_Systems, isOfModule);
}

template <class Runs>
void UserSystemSet::CallOnDestroy(Runs&& runs)
{
    if (!ECS::World::FindLiveEntityHandleEpoch(m_WorldId))
    {
        if (std::ranges::none_of(m_Systems, [](const UserSystem& system) { return system.Object != nullptr; }))
            return;
        Logger::Log::Error("[NativeScripting] world {} was destroyed while its user systems ran, so they get no "
                           "OnDestroy and their objects stay in memory. Call StopUserSystems before a world is "
                           "destroyed.",
                           m_WorldId);
        for (UserSystem& system : m_Systems)
            system.Object = nullptr;
        return;
    }
    // An OnDestroy that stops the world comes back here, for the systems that got no OnDestroy yet.
    ForEachSystem(
        kDestroyHook,
        [&runs](UserSystem& system) { return runs(system) && !std::exchange(system.GotOnDestroy, true); },
        [this](IUserSystem& system) { system.OnDestroy(m_World); });
}

void UserSystemSet::DestroyObject(UserSystem& system)
{
    IUserSystem* object = std::exchange(system.Object, nullptr);
    if (!object)
        return;
    const UserSystemType& type = system.Registration.Type;
    InvokeIsolated(object, type.Name, "destructor", [&] { type.Destroy(object); });
}

bool UserSystemSet::RunsSince(uint64 resetGeneration) const
{
    return m_IsStarted && m_World.GetLifecycleResetGeneration() == resetGeneration;
}

ECS::SystemRateStep UserSystemSet::NextStep(UserSystem& system) const
{
    const UserSystemType& type = system.Registration.Type;
    const ECS::SimulationClock& clock = m_World.GetSimulationClock();
    const ECS::SystemRateStep step =
        ECS::SimulationRateStep(type.FixedUpdateRate, clock.GetTick(), clock.GetFixedDeltaSeconds());
    if (step.LosesTime && !system.LostTimeLogged)
    {
        system.LostTimeLogged = true;
        Logger::Log::Warning("[NativeScripting] user system '{}' at {} Hz has more than {} runs in a fixed step "
                             "of {} s, and the runs over that number are lost; lower FixedUpdateRate, or raise "
                             "its maxCatchUp",
                             type.Name, type.FixedUpdateRate.RateHz, type.FixedUpdateRate.MaxCatchUp,
                             clock.GetFixedDeltaSeconds());
    }
    return step;
}

} // namespace NativeScripting
} // namespace GameEngine
