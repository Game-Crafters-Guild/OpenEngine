#include "Prefabs/InstanceEntryWatch.h"

#include "Prefabs/PrefabHierarchyRows.h"

#include "UI/StyleProperties.h"

#include <utility>

namespace GameEngine::Editor
{

InstanceEntryWatch::InstanceEntryWatch(ECS::World& world, ECS::EntityHandle entity,
                                       EditorChangeNotifications* notifications, std::function<void()> requestRebuild)
    : m_World(world), m_Entity(entity), m_Notifications(notifications), m_RequestRebuild(std::move(requestRebuild))
{
    Style().Set(Style::Display, DisplayMode::None);
    if (!m_Notifications)
        return;
    m_StructureToken = m_Notifications->SubscribeWorldStructureChanged(
        [this](const EditorChangeNotifications::WorldStructureChangedEvent& change)
        { OnWorldStructureChanged(change); });
}

InstanceEntryWatch::~InstanceEntryWatch()
{
    if (m_Notifications)
        m_Notifications->Unsubscribe(m_StructureToken);
}

void InstanceEntryWatch::OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& change)
{
    if (m_RequestRebuild && change.world == &m_World && FindInstanceRoot(m_World, m_Entity).IsValid())
        m_RequestRebuild();
}

} // namespace GameEngine::Editor
