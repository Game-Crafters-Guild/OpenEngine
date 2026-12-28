#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "EditorChangeNotifications.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Hierarchy/HierarchyReparent.h"
#include "UndoRedo/History/HistoryValueFormatter.h"
#include "UndoRedo/IEditorCommand.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Scene/PrefabAuthoring.h"

namespace GameEngine::Editor
{
// Some Windows SDK headers define an `Undo` macro which breaks qualified enum values like
// `EditorChangeNotifications::ChangeKind::Undo`.
#if defined(Undo)
#undef Undo
#endif

// Reparent and reorder entities as a single undoable command.
// Uses Components::Parent and Components::HierarchyOrder to persist the hierarchy + sibling order.
class ReparentReorderEntitiesCommand final : public IEditorCommand
{
  public:
    // The per-entity state a move changes; captured by the hierarchy helpers that perform the move.
    using EntityState = HierarchyEntityState;

    /// `moved` holds the entities the user moved; `states` also holds the siblings the move renumbered.
    ReparentReorderEntitiesCommand(std::string name,
                                  ECS::World* world,
                                  EditorChangeNotifications* notifications,
                                  std::span<const ECS::EntityHandle> moved,
                                  HierarchyMoveStates states)
        : m_Name(std::move(name))
        , m_World(world)
        , m_Notifications(notifications)
        , m_States(std::move(states))
    {
        if (!m_World)
            return;
        const std::vector<ECS::EntityHandle> reparented = ReparentedEntities();
        m_Reparented = HistoryValueFormatter::ObjectList(EntityRootDisplayNames(*m_World, reparented));
        Scene::HoldPrefabsOf(*m_World, m_States.PartsBefore);
        m_Reordered = HistoryValueFormatter::ObjectList(EntityRootDisplayNames(*m_World, moved));
    }

    const char* GetName() const override { return m_Name.c_str(); }
    /// "Reparented: Lamp" names the entities that have a new parent. A move that only reorders is
    /// "Reordered: Lamp", named by the moved entities; with none, the name.
    std::string GetTitle() const override
    {
        if (!m_Reparented.empty())
            return "Reparented: " + m_Reparented;
        return m_Reordered.empty() ? m_Name : "Reordered: " + m_Reordered;
    }
    void Do() override { Redo(); }

    void Undo() override
    {
        if (!m_World)
            return;
        ApplyStates(m_States.Before);
        Scene::RestorePartPlaces(*m_World, m_States.PartsBefore);
        NotifyWorldStructure(m_Notifications, m_World);
    }
    void Redo() override
    {
        if (!m_World)
            return;
        ApplyStates(m_States.After);
        NotifyWorldStructure(m_Notifications, m_World);
    }

  private:
    // The entities whose parent differs between the states before and after the move.
    std::vector<ECS::EntityHandle> ReparentedEntities() const
    {
        std::vector<ECS::EntityHandle> entities;
        for (const EntityState& after : m_States.After)
        {
            const auto before =
                std::find_if(m_States.Before.begin(), m_States.Before.end(),
                             [&after](const EntityState& state) { return state.entity == after.entity; });
            const ECS::EntityHandle oldParent = before != m_States.Before.end() && before->hadParent
                                                    ? before->parent.Entity
                                                    : ECS::EntityHandle{};
            const ECS::EntityHandle newParent = after.hadParent ? after.parent.Entity : ECS::EntityHandle{};
            if (oldParent != newParent)
                entities.push_back(after.entity);
        }
        return entities;
    }

    void ApplyStates(const std::vector<EntityState>& states)
    {
        for (const auto& s : states)
        {
            if (!s.entity.IsValid() || !m_World->IsValid(s.entity))
                continue;

            if (s.hadParent && s.parent.Entity.IsValid())
            {
                m_World->AddComponentImmediate(s.entity, s.parent);
            }
            else
            {
                m_World->RemoveComponentImmediate<Components::Parent>(s.entity);
            }

            if (s.hadOrder)
            {
                m_World->AddComponentImmediate(s.entity, s.order);
            }
            else
            {
                m_World->RemoveComponentImmediate<Components::HierarchyOrder>(s.entity);
            }

            if (s.hadTransform)
                m_World->AddComponentImmediate(s.entity, s.transform);
        }
    }

  private:
    std::string m_Name;
    std::string m_Reparented;
    std::string m_Reordered;
    ECS::World* m_World = nullptr;                       // not owned
    EditorChangeNotifications* m_Notifications = nullptr; // not owned
    HierarchyMoveStates m_States;
};

} // namespace GameEngine::Editor

