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

    /// `moved` holds the entities the user moved; `before` and `after` also hold the siblings the move renumbered.
    ReparentReorderEntitiesCommand(std::string name,
                                  ECS::World* world,
                                  EditorChangeNotifications* notifications,
                                  std::span<const ECS::EntityHandle> moved,
                                  std::vector<EntityState> before,
                                  std::vector<EntityState> after)
        : m_Name(std::move(name))
        , m_World(world)
        , m_Notifications(notifications)
        , m_Before(std::move(before))
        , m_After(std::move(after))
    {
        if (!m_World)
            return;
        m_Reparented = HistoryValueFormatter::ObjectList(EntityRootDisplayNames(*m_World, ReparentedEntities()));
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

    // Some Windows headers define `Undo` macros that also interfere with qualified enum values.
    // The change notification kind is best-effort; use Commit for both directions for now.
    void Undo() override { ApplyStates(m_Before, /*kind=*/EditorChangeNotifications::ChangeKind::Commit); }
    void Redo() override { ApplyStates(m_After, /*kind=*/EditorChangeNotifications::ChangeKind::Commit); }

  private:
    // The entities whose parent differs between the states before and after the move.
    std::vector<ECS::EntityHandle> ReparentedEntities() const
    {
        std::vector<ECS::EntityHandle> entities;
        for (const EntityState& after : m_After)
        {
            const auto before = std::find_if(m_Before.begin(), m_Before.end(), [&after](const EntityState& state)
                                             { return state.entity == after.entity; });
            const ECS::EntityHandle oldParent = before != m_Before.end() && before->hadParent ? before->parent.Entity
                                                                                              : ECS::EntityHandle{};
            const ECS::EntityHandle newParent = after.hadParent ? after.parent.Entity : ECS::EntityHandle{};
            if (oldParent != newParent)
                entities.push_back(after.entity);
        }
        return entities;
    }

    void ApplyStates(const std::vector<EntityState>& states, EditorChangeNotifications::ChangeKind kind)
    {
        if (!m_World)
            return;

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

        if (m_Notifications)
        {
            EditorChangeNotifications::WorldStructureChangedEvent e{};
            e.world = m_World;
            e.kind = kind;
            m_Notifications->NotifyWorldStructureChanged(e);
        }
    }

  private:
    std::string m_Name;
    std::string m_Reparented;
    std::string m_Reordered;
    ECS::World* m_World = nullptr;                       // not owned
    EditorChangeNotifications* m_Notifications = nullptr; // not owned
    std::vector<EntityState> m_Before;
    std::vector<EntityState> m_After;
};

} // namespace GameEngine::Editor

