#include "Scene/SavedEntityIds.h"

#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneDoc.h"
#include "Scene/WorldRecords.h"
#include "Types/StringHash.h"

#include <array>
#include <cstdint>

namespace GameEngine::Scene
{

namespace
{

struct SavedId
{
    std::string Id;
    std::uint64_t WorldIdHash = 0; // of the id in the world at the save
};

WorldRecords<FastHashMap<ECS::EntityHandle, SavedId, ECS::EntityHandleHash>> s_LastSave;

std::uint64_t HashIdInWorld(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    return StringHash{}(tag ? tag->View() : std::string_view{});
}

} // namespace

void StartFromSavedEntityIds(const ECS::World& world, std::vector<ECS::EntityHandle>& entities, SceneTagMap& ids)
{
    const auto* last = s_LastSave.Find(world);
    if (!last)
        return;
    // Saved with the id in the world, not saved, saved with another id.
    std::array<std::vector<ECS::EntityHandle>, 3> byClaim;
    for (const ECS::EntityHandle entity : entities)
    {
        const std::uint64_t inWorld = HashIdInWorld(world, entity);
        const auto saved = last->find(entity);
        std::size_t claim = 1;
        if (saved != last->end() && saved->second.WorldIdHash == inWorld)
        {
            // The save makes the id of a part from its place in the instance, so the file's id of a part is not used.
            const bool isPart = IsMemberTag(saved->second.Id);
            claim = isPart || StringHash{}(saved->second.Id) == inWorld ? 0 : 2;
            if (!isPart)
                ids[entity] = saved->second.Id;
        }
        byClaim[claim].push_back(entity);
    }
    entities.clear();
    for (const std::vector<ECS::EntityHandle>& group : byClaim)
        entities.insert(entities.end(), group.begin(), group.end());
}

void KeepSavedEntityIds(const ECS::World& world, const SceneTagMap& ids)
{
    auto& last = s_LastSave.Of(world);
    last.clear();
    for (const auto& [entity, id] : ids)
        last[entity] = {id, HashIdInWorld(world, entity)};
}

} // namespace GameEngine::Scene
