#include "Scripting/NativeSimulationSystem.h"

#include "NativeScripting/UserSystemRegistry.h"

namespace GameEngine
{
void NativeSimulationSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    NativeScripting::TickUserSimulationSystems(world);
}
} // namespace GameEngine
