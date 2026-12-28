#include "Doors.h"

#include <GameSDK/System.h>

namespace Game
{
void DoorStatistics::OnUpdate(ECS::World& world, float dt)
{
    OnStat(Last + 1);
}

void DoorBolts::OnUpdate(ECS::World& world, float dt)
{
    EntitySystem::OnUpdate(world, dt);
}

namespace
{
// This file registers the systems and the component below itself.
struct HandRegistered : ECS::SystemBase
{
    void OnUpdate(ECS::World& world, float dt) {}
};
#define GAME_REGISTER(System) GameEngine::NativeScripting::RegisterUserSystemType(ECS::DescribeUserSystem<System>(#System))
const bool g_Registered[] = {GAME_REGISTER(HandRegistered), GAME_REGISTER(DoorLights), GAME_REGISTER(Castle::Gate),
                             GAME_REGISTER(DoorCounter)};
}

struct Hinge : ECS::ComponentBase
{
    float Friction = 0.1f;
};

void MeasureDoors()
{
    struct Local : ECS::SystemBase
    {
        void OnUpdate(ECS::World& world, float dt) {}
    } local;
}
}
GE_REGISTER_COMPONENT(Game::Hinge, Friction);
