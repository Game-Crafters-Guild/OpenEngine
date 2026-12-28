#pragma once

#include "Components/Rendering/Ocean.h"
#include "Components/Transform.h"

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Ocean
{

// The world pose takes priority over the local pose. A surface with no transform uses its authored sea level.
inline Mathematics::WorldPosition ResolveOceanOrigin(const Components::OceanSurface& ocean,
                                                       const Components::Transform* transform,
                                                       const Components::WorldTransform* worldTransform)
{
    if (worldTransform && worldTransform->HoldsPose(transform != nullptr))
        return worldTransform->GetPosition();
    if (transform)
        return transform->GetPosition();
    return {0.0, ocean.SeaLevel, 0.0};
}

inline float ResolveOceanSeaLevel(const Components::OceanSurface& ocean, const Components::Transform* transform,
                                  const Components::WorldTransform* worldTransform)
{
    return (ResolveOceanOrigin(ocean, transform, worldTransform) - Mathematics::WorldPosition{}).y;
}

/// True when the world has water: an OceanSurface, and no OceanRenderer or a switched-on one on an
/// active entity. A renderer that is switched off or on an inactive entity turns the ocean off.
bool HasOceanWater(ECS::World& world);

/// The entity of the OceanSurface that is the sea of the world: of several, the one that the Hierarchy lists first.
/// Invalid when the world has no water (HasOceanWater).
ECS::EntityHandle FindSea(ECS::World& world);

} // namespace GameEngine::Ocean
