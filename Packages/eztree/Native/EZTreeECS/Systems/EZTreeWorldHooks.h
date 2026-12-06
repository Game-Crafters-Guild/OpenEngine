#pragma once

#include "Types/ScopedSubscription.h"

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::EZTreeECS
{

/// Scoped handles for the EZTree add and remove component hooks registered on one world.
struct EZTreeWorldHookSubscriptions
{
    ScopedSubscription OnAdd;
    ScopedSubscription OnRemove;

    void Reset()
    {
        OnAdd.Reset();
        OnRemove.Reset();
    }
};

/// Registers the EZTree component add and removal hooks on `world`.
/// The returned subscriptions detach both hooks on reset or destruction.
[[nodiscard]] EZTreeWorldHookSubscriptions RegisterEZTreeWorldHooks(ECS::World& world);

} // namespace GameEngine::EZTreeECS
