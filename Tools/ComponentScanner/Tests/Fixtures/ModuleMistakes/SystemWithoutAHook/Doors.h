#pragma once
#include <GameSDK/GameSDK.h>

struct Doors : ECS::SystemBase
{
    static constexpr int MAX_DOORS = 4;
    ECS::Entity Target;
    AABB A, B;
    ~Doors() {}
    void Load(const GameEngine::GUID& key) {}
    void Update(ECS::World& world, float dt) { world.Destroy(Target); GAME_LOG("update"); }
};
