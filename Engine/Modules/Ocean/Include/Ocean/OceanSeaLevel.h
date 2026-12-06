#pragma once

#include "Components/Rendering/Ocean.h"
#include "Components/Transform.h"

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Ocean
{

// The world height of an ocean's calm surface: its entity's world placement (the WorldTransform when it
// holds the pose, else the Transform), else the surface's authored SeaLevel for an ocean with no transform.
inline float ResolveOceanSeaLevel(const Components::OceanSurface& ocean, const Components::Transform* transform,
                                  const Components::WorldTransform* worldTransform)
{
    if (worldTransform && worldTransform->HoldsPose(transform != nullptr))
        return (worldTransform->GetPosition() - Mathematics::WorldPosition{}).y;
    if (transform)
        return (transform->GetPosition() - Mathematics::WorldPosition{}).y;
    return ocean.SeaLevel;
}

/// True when the world has water: an OceanSurface, and no OceanRenderer or a switched-on one on an
/// active entity. A renderer that is switched off or on an inactive entity turns the ocean off.
bool HasOceanWater(ECS::World& world);

} // namespace GameEngine::Ocean
