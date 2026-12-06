#include "ModifierStack/TerrainModifierBakeOrder.h"

#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Types/Fnv1a.h"

namespace GameEngine::TerrainECS
{

TerrainBakeOrderKey MakeTerrainBakeOrderKey(const ECS::World& world, ECS::EntityHandle entity, float32 priority)
{
    TerrainBakeOrderKey key;
    key.Priority = priority;
    key.Entity = entity;
    if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity))
    {
        key.HasSceneId = true;
        key.SceneIdHash = Hashing::Fnv1a64(tag->View());
    }
    return key;
}

bool BakesBefore(const TerrainBakeOrderKey& a, const TerrainBakeOrderKey& b)
{
    if (a.Priority != b.Priority)
        return a.Priority < b.Priority;
    if (a.HasSceneId != b.HasSceneId)
        return a.HasSceneId;
    if (a.SceneIdHash != b.SceneIdHash)
        return a.SceneIdHash < b.SceneIdHash;
    return a.Entity < b.Entity;
}

} // namespace GameEngine::TerrainECS
