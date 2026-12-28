#pragma once

// User C++ systems of a test: the registration of a type as a module's load does it, and an object of the test as
// the system of a world.

#include "ECS/Entity.h" // World
#include "ECS/ModuleRegistration.h"
#include "ECS/SimulationClock.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "Types/Types.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine
{
namespace NativeScripting
{

// Registers `type` as the load `generation` of the module does.
inline bool RegisterUserSystemTypeIn(std::string_view moduleId, const UserSystemType& type, uint64 generation = 1)
{
    const ECS::ActiveRegistrationModuleScope load(moduleId, generation);
    return RegisterUserSystemType(type);
}

// One frame with one fixed step: a system with the default rate gets each hook of the frame once.
inline void RunFrame(ECS::World& world)
{
    TickUserSystems(world, 1.0f / 60.0f);
    ECS::SimulationClock& clock = world.GetSimulationClock();
    clock.Advance(clock.GetFixedDeltaSeconds());
    while (clock.BeginStep())
        TickUserSimulationSystems(world);
    PostSimulateUserSystems(world);
}

// Runs an object of the test as a system while the scope lives, so that the test reads its members. Declare the object
// before its scope, and start one world at a time. The end of the scope drops all types of the module `moduleId`.
class ScopedUserSystem
{
public:
    // `type` gives the name, the order and the declared hooks of the system.
    ScopedUserSystem(IUserSystem& system, UserSystemType type, std::string moduleId = {})
        : m_ModuleId(std::move(moduleId))
    {
        while (m_Slot < kSlots && s_Systems[m_Slot])
            ++m_Slot;
        if (m_Slot == kSlots)
        {
            ADD_FAILURE() << "ScopedUserSystem has no free slot for '" << type.Name << "'. Raise kSlots.";
            return;
        }
        s_Systems[m_Slot] = &system;
        type.Create = CreateFunctions(std::make_index_sequence<kSlots>{})[m_Slot];
        type.Destroy = [](IUserSystem*) {};
        EXPECT_TRUE(RegisterUserSystemTypeIn(m_ModuleId, type)) << type.Name;
    }
    ~ScopedUserSystem()
    {
        ClearUserSystems(m_ModuleId);
        if (m_Slot < kSlots)
            s_Systems[m_Slot] = nullptr;
    }
    ScopedUserSystem(const ScopedUserSystem&) = delete;
    ScopedUserSystem& operator=(const ScopedUserSystem&) = delete;

private:
    // UserSystemType::Create takes no context, so each slot has a function of its own.
    static constexpr std::size_t kSlots = 8;
    static inline std::array<IUserSystem*, kSlots> s_Systems{};
    template <std::size_t Slot>
    static IUserSystem* SystemOf()
    {
        return s_Systems[Slot];
    }
    template <std::size_t... Slots>
    static std::array<IUserSystem* (*)(), kSlots> CreateFunctions(std::index_sequence<Slots...>)
    {
        return {&SystemOf<Slots>...};
    }

    std::string m_ModuleId;
    std::size_t m_Slot = 0;
};

} // namespace NativeScripting
} // namespace GameEngine
