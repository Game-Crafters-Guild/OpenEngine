#pragma once
namespace Game::Combat {
struct Weapon : public ECS::ComponentBase { float Damage = 1.0f; int Ammo; };
struct Helper { int X; };
struct Mover : ECS::EntitySystem<Mover> { void ForEach(Weapon& weapon, float dt); static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation; };
}
struct TickSystem : public ECS::SystemBase
{
    int Count;
    void OnStart(ECS::World& world);
    void OnUpdate(ECS::World& world, float dt);
    void OnFixedUpdate(ECS::World& world, float dt);
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(3);
};
struct IAlarm { virtual void OnStart() = 0; virtual void OnDestroy(int reason) = 0; virtual void OnFixedUpdate(float dt) = 0; };
struct AlarmSystem : public ECS::SystemBase, public IAlarm
{
    void OnUpdate(ECS::World& world, float dt);
    void OnStart() override;
    void OnDestroy(int reason) final;
    void OnFixedUpdate(float dt) override;
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);
};
