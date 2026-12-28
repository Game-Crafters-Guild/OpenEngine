#include "VersionControl/Ui/SceneIdScan.h"

#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"

#include <algorithm>

namespace GameEngine::Editor
{

void SceneIdScan::Start(const ECS::World& world, const std::vector<std::string_view>& sceneIds)
{
    m_EntityById.clear();
    for (const std::string_view sceneId : sceneIds)
        m_EntityById.try_emplace(std::string(sceneId));
    world.GetAliveEntitiesSnapshot(m_Alive);
    m_Next = 0;
}

void SceneIdScan::Stop()
{
    m_EntityById.clear();
    m_Alive.clear();
    m_Next = 0;
}

bool SceneIdScan::Step(const ECS::World& world, size_t maxEntities)
{
    if (!IsRunning())
        return false;
    const size_t end = std::min(m_Alive.size(), m_Next + maxEntities);
    for (; m_Next < end; ++m_Next)
    {
        const ECS::EntityHandle entity = m_Alive[m_Next];
        const auto* tag = world.IsValid(entity) ? world.GetComponent<Components::SceneEntityTag>(entity) : nullptr;
        if (!tag)
            continue;
        if (const auto wanted = m_EntityById.find(tag->View()); wanted != m_EntityById.end())
            wanted->second = entity;
    }
    return !IsRunning();
}

ECS::EntityHandle SceneIdScan::Find(std::string_view sceneId) const
{
    const auto found = m_EntityById.find(sceneId);
    return found == m_EntityById.end() ? ECS::EntityHandle{} : found->second;
}

void SceneIdScan::Record(std::string_view sceneId, ECS::EntityHandle entity)
{
    m_EntityById.insert_or_assign(std::string(sceneId), entity);
}

} // namespace GameEngine::Editor
