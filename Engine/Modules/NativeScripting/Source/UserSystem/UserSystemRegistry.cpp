#include "NativeScripting/UserSystemRegistry.h"

#include "UserSystemSet.h"
#include "UserSystemTypes.h"

#include "ECS/Entity.h" // World
#include "ECS/ModuleRegistration.h"
#include "ECS/Systems.h"
#include "Logger/Logger.h"
#include "Memory/ProcessLifetimeName.h"
#include "Types/FlatSet.h"

#include <algorithm>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
// Single process-wide registry, owned by Engine.dll. The user DLL registers into it across the
// DLL boundary (RegisterUserSystemType is exported). Function-local static so it is constructed on
// first use regardless of static-init order.
std::vector<RegisteredUserSystemType>& Types()
{
    static std::vector<RegisteredUserSystemType> types;
    return types;
}

// The sets of the started worlds. Never destroyed: at process exit the static objects of a user
// module are gone before those of the engine, and a destructor of a user system can read them.
std::vector<SharedPtr<UserSystemSet>>& StartedSets()
{
    static auto* const s_Sets = new std::vector<SharedPtr<UserSystemSet>>();
    return *s_Sets;
}

// The set of a started world, or null.
SharedPtr<UserSystemSet> FindSet(uint64 worldId)
{
    for (const SharedPtr<UserSystemSet>& set : StartedSets())
    {
        if (set->GetWorldId() == worldId)
            return set;
    }
    return nullptr;
}

// The run order: ascending Order, then name, then module id. It does not depend on which module
// loaded first or reloaded last, so a reload puts a module's systems back in their places.
bool RunsBefore(const RegisteredUserSystemType& a, const RegisteredUserSystemType& b)
{
    const std::string_view nameOfA = a.Type.Name, nameOfB = b.Type.Name;
    return std::tie(a.Type.Order, nameOfA, a.Module.ModuleId) < std::tie(b.Type.Order, nameOfB, b.Module.ModuleId);
}

// The registration of the module `moduleId` that runs the same user struct as `type`, or null.
const RegisteredUserSystemType* FindSameStruct(const UserSystemType& type, std::string_view moduleId)
{
    for (const RegisteredUserSystemType& registered : Types())
    {
        const std::type_info* structType = registered.Type.StructType;
        if (structType && type.StructType && *structType == *type.StructType && registered.Module.ModuleId == moduleId)
            return &registered;
    }
    return nullptr;
}

// The rate that OnFixedUpdate runs at: the declared one, or every step after a log line for a rate that is not valid.
ECS::SystemRate ValidFixedUpdateRate(const UserSystemType& type)
{
    if (!type.HasFixedUpdate)
        return ECS::SystemRate::EveryRun();
    const ECS::SystemRate& rate = type.FixedUpdateRate;
    const char* fault = ECS::RateFault(rate, ECS::SystemCadence::Simulation);
    if (!fault)
        return rate;
    Logger::Log::Error("[NativeScripting] user system '{}' has an invalid FixedUpdateRate (kind={}, hz={}, "
                       "divisor={}, maxCatchUp={}); falling back to EveryRun — {}",
                       type.Name, static_cast<uint32>(rate.Kind), rate.RateHz, rate.Divisor, rate.MaxCatchUp, fault);
    return ECS::SystemRate::EveryRun();
}

// One warning for each world, because a host ticks it each frame.
void WarnOfTickWithoutStart(const ECS::World& world)
{
    static FlatSet<uint64> s_WarnedWorldIds;
    if (!s_WarnedWorldIds.Insert(world.GetWorldId()))
        return;
    Logger::Log::Warning("[NativeScripting] TickUserSystems ran no user system, because those of world {} are not "
                         "started. Call StartUserSystems for the world first.",
                         world.GetWorldId());
}
} // namespace

const std::vector<RegisteredUserSystemType>& RegisteredUserSystemTypes()
{
    return Types();
}

bool RegisterUserSystemType(const UserSystemType& type)
{
    const ECS::ModuleRegistrationStamp& module = ECS::GetActiveRegistrationModule();
    if (!type.Name || !type.Create || !type.Destroy)
    {
        Logger::Log::Error("[NativeScripting] module '{}' registers a user system ('{}') without a name, Create or "
                           "Destroy; it is not registered. Fix: fill the record with ECS::DescribeUserSystem.",
                           module.ModuleId, type.Name ? type.Name : "");
        return false;
    }
    if (const RegisteredUserSystemType* same = FindSameStruct(type, module.ModuleId))
    {
        Logger::Log::Warning("[NativeScripting] module '{}' registers one user system twice, as '{}' and as '{}'; the "
                             "second is refused, and the system runs once. Fix: register it once. The build already "
                             "registers a system that a header declares.",
                             module.ModuleId, same->Type.Name, type.Name);
        return false;
    }
    if (!StartedSets().empty())
    {
        Logger::Log::Info("[NativeScripting] user system '{}' registers while the systems of a world run. It runs in "
                          "that world from the next start of its systems.",
                          type.Name);
    }
    RegisteredUserSystemType registered{type, module};
    registered.Type.Name = Memory::ProcessLifetimeName(type.Name);
    registered.Type.FixedUpdateRate = ValidFixedUpdateRate(type);
    // Kept sorted as it grows, so a world's systems are made in the order they run.
    std::vector<RegisteredUserSystemType>& types = Types();
    const auto at = std::upper_bound(types.begin(), types.end(), registered, RunsBefore);
    types.insert(at, std::move(registered));
    return true;
}

void ClearUserSystems(std::string_view moduleId)
{
    // The types go first, so a world that an OnDestroy starts makes no object of this module.
    std::erase_if(Types(),
                  [moduleId](const RegisteredUserSystemType& type) { return type.Module.ModuleId == moduleId; });
    // By id, because an OnDestroy can also stop a world and destroy it.
    std::vector<uint64> worldIds;
    for (const SharedPtr<UserSystemSet>& set : StartedSets())
        worldIds.push_back(set->GetWorldId());
    for (const uint64 worldId : worldIds)
    {
        if (const SharedPtr<UserSystemSet> set = FindSet(worldId))
            set->RemoveModule(moduleId);
    }
}

void ClearUserSystems()
{
    Types().clear();
    // One world at a time, because an OnDestroy can stop another one.
    while (!StartedSets().empty())
    {
        const SharedPtr<UserSystemSet> set = StartedSets().front();
        StartedSets().erase(StartedSets().begin());
        set->Stop();
    }
}

void StartUserSystems(ECS::World& world)
{
    if (AreUserSystemsStarted(world))
    {
        Logger::Log::Warning("[NativeScripting] the user systems of world {} run already, so StartUserSystems keeps "
                             "them. Call StopUserSystems first for a fresh start.",
                             world.GetWorldId());
        return;
    }
    const SharedPtr<UserSystemSet> set = MakeShared<UserSystemSet>(world);
    StartedSets().push_back(set);
    set->Start();
}

void TickUserSystems(ECS::World& world, float dt)
{
    if (const SharedPtr<UserSystemSet> set = FindSet(world.GetWorldId()))
        set->Tick(dt);
    else
        WarnOfTickWithoutStart(world);
}

void TickUserSimulationSystems(ECS::World& world)
{
    if (const SharedPtr<UserSystemSet> set = FindSet(world.GetWorldId()))
        set->TickSimulation();
}

bool AreUserSystemsStarted(const ECS::World& world)
{
    return std::ranges::any_of(StartedSets(), [&world](const SharedPtr<UserSystemSet>& set)
                               { return set->GetWorldId() == world.GetWorldId(); });
}

void StopUserSystems(ECS::World& world)
{
    const SharedPtr<UserSystemSet> set = FindSet(world.GetWorldId());
    if (!set)
        return;
    std::erase(StartedSets(), set);
    set->Stop();
}

bool PostSimulateUserSystems(ECS::World& world)
{
    const SharedPtr<UserSystemSet> set = FindSet(world.GetWorldId());
    return set && set->PostSimulate();
}

} // namespace NativeScripting
} // namespace GameEngine
