#pragma once

#include "EditorChangeNotifications.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/SavedReferences.h"

#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/Entity.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

// Undo/Redo command that swaps the entire ECS World state using the built-in
// binary snapshot path (World::SerializeWorld / DeserializeWorld).
class WorldSnapshotCommand final : public IEditorCommand
{
  public:
    WorldSnapshotCommand(std::string name,
                         ECS::World* world,
                         EditorChangeNotifications* notifications,
                         std::vector<std::uint8_t> before,
                         std::vector<std::uint8_t> after)
        : m_Name(std::move(name)),
          m_World(world),
          m_Notifications(notifications),
          m_Before(std::move(before)),
          m_After(std::move(after))
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }
    const char* GetTypeName() const override { return "WorldSnapshotCommand"; }

    void Do() override { Redo(); }

    void Undo() override { if (TryUndo() == ReplayResult::Written) NotifyReplay(); }
    void Redo() override { if (TryRedo() == ReplayResult::Written) NotifyReplay(); }
    ReplayResult TryUndo() override { return Apply(m_After, m_Before) ? ReplayResult::Written : ReplayResult::Refused; }
    ReplayResult TryRedo() override { return Apply(m_Before, m_After) ? ReplayResult::Written : ReplayResult::Refused; }
    std::size_t EstimateMemoryBytes() const override { return m_Before.size() + m_After.size(); }

    void NotifyReplay() override
    {
        if (m_Notifications)
        {
            EditorChangeNotifications::WorldStructureChangedEvent e{};
            e.world = m_World;
            e.kind = EditorChangeNotifications::ChangeKind::UndoRedo;
            m_Notifications->NotifyWorldStructureChanged(e);
        }
    }

  private:
    bool Apply(std::vector<std::uint8_t>& left, std::vector<std::uint8_t>& entered)
    {
        if (!m_World)
            return false;
        TakeSavedReferencesOfWorld(*m_World, left, entered);
        std::vector<ECS::StoredComponent> changed;
        m_World->DeserializeWorld(entered, &changed);
        m_World->ProcessCommands();
        (void)Scene::KeepStoredValues(*m_World, changed);
        (void)Scene::ResolveKeptComponents(*m_World); // a reload since can have brought the field of a kept line
        return true;
    }

    std::string m_Name;
    ECS::World* m_World = nullptr; // not owned
    EditorChangeNotifications* m_Notifications = nullptr; // not owned
    std::vector<std::uint8_t> m_Before;
    std::vector<std::uint8_t> m_After;
};

} // namespace GameEngine::Editor

