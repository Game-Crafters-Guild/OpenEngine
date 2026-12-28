#pragma once

#include "ECS/ModuleRegistration.h"
#include "NativeScripting/UserSystemRegistry.h"

#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

/// A registered user system type and the module load that owns it. Type.Name is a copy that stays valid for the life of
/// the process (Memory::ProcessLifetimeName), so a frame that the CPU profiler keeps outlives a reload.
struct RegisteredUserSystemType
{
    UserSystemType Type;
    ECS::ModuleRegistrationStamp Module;
};

/// The registered types in the order their systems run: by Order, then Name, then module id.
const std::vector<RegisteredUserSystemType>& RegisteredUserSystemTypes();

} // namespace NativeScripting
} // namespace GameEngine
