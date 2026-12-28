namespace Game
{
inline void DoorHandles::OnStart(ECS::World& world)
{
    OnUpdated(world);
}
inline void DoorChimes::OnUpdate(ECS::World& world, float dt)
{
    RingAll(dt);
}
}
