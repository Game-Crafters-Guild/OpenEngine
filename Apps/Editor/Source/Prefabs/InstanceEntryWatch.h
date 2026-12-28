#pragma once

#include "EditorChangeNotifications.h"
#include "UI/UIElement.h"

#include "ECS/ECS.h"

#include <functional>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// Stands where the PrefabBar goes on an entity that is in no prefab instance, and shows nothing. When the entity comes
/// into an instance, for example by Create Prefab or the undo of an Unpack, it asks for the rebuild that brings the bar.
class InstanceEntryWatch final : public UIElement
{
  public:
    /// `notifications` may be null: the watch then never asks. `requestRebuild` rebuilds the Inspector later.
    InstanceEntryWatch(ECS::World& world, ECS::EntityHandle entity, EditorChangeNotifications* notifications,
                       std::function<void()> requestRebuild);
    ~InstanceEntryWatch() override;

    InstanceEntryWatch(const InstanceEntryWatch&) = delete;
    InstanceEntryWatch& operator=(const InstanceEntryWatch&) = delete;

  private:
    void OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& change);

    ECS::World& m_World;
    ECS::EntityHandle m_Entity;
    EditorChangeNotifications* m_Notifications = nullptr;
    EditorChangeNotifications::SubscriptionToken m_StructureToken{};
    std::function<void()> m_RequestRebuild;
};

} // namespace GameEngine::Editor
