#pragma once

// The fields the user set on the entities of prefab instances, kept for each world: a recorded field is
// an override even when its value equals the prefab's (design prefabs-a 2.6). Private to the scene IO
// sources.

#include "ECS/ECS.h"
#include "Scene/WorldRecords.h"
#include "Types/Types.h"

#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

// A record is the key of a "Component.field" line of the scene saver, compared without case. The
// records belong to one run of the entity handles of the world (WorldRecords). A record holds the full name of its
// component (SceneSchemaRegistry::FullComponentName), because a module that loads can change the scene token; Find
// gives the token of now. Record, Forget and Find read the schemas, so they run on the main thread; the others on any
// thread.
class PrefabOverrideRecords
{
  public:
    using KeysByEntity = FastHashMap<ECS::EntityHandle, std::vector<std::string>, ECS::EntityHandleHash>;

    static PrefabOverrideRecords& Get();

    /// Records the field `field` of the component `component` (its scene token) on `entity`. False when the record
    /// was there before.
    bool Record(const ECS::World& world, ECS::EntityHandle entity, std::string_view component, std::string_view field);
    /// Drops the record of `field` of `component` on `entity`. An empty `field` drops every field of `component`; an
    /// empty `component` drops every record of `entity`. False when no record was dropped.
    bool Forget(const ECS::World& world, ECS::EntityHandle entity, std::string_view component, std::string_view field);
    /// Gives `to` the records of `from` in place of its own.
    void Copy(const ECS::World& world, ECS::EntityHandle from, ECS::EntityHandle to);
    /// The line keys recorded on `entity`; empty when it has none.
    std::vector<std::string> Find(const ECS::World& world, ECS::EntityHandle entity) const;
    /// Every record of `world`, for ReplaceAll at the restore of the world.
    KeysByEntity All(const ECS::World& world) const;
    void ReplaceAll(const ECS::World& world, KeysByEntity records);

    /// The key of a saver line "Component.field = value": the text before the first '=', without the spaces
    /// around it. A key has no '=', so a value with one keeps its key.
    static std::string_view LineKey(std::string_view line);
    /// True when `keys` (from Find) holds the key of the saver line `line`.
    static bool HoldsLine(std::span<const std::string> keys, std::string_view line);

  private:
    mutable std::mutex m_Mutex;
    WorldRecords<KeysByEntity> m_ByWorld; // under the lock
};

} // namespace GameEngine::Scene
