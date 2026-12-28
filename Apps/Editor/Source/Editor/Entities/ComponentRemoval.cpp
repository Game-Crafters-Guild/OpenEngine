#include "Editor/Entities/ComponentRemoval.h"

#include "Components/Rendering/PostProcessVolume.h"
#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Platform/ContextMenu.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "SplineRecipes/SplineGroundAuthority.h"
#include "UI/EditorIcons.h"
#include "UndoRedo/GenericEditUndo.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/SavedReferences.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
void NotifyComponentChanged(EditorChangeNotifications* notifications, ECS::World* world, ECS::EntityHandle entity,
                            ECS::ComponentTypeId typeId)
{
    if (!notifications)
        return;
    notifications->NotifyComponentChanged({world, entity, typeId, EditorChangeNotifications::ChangeKind::Commit});
}

class RemoveComponentCommand final : public IEditorCommand
{
  public:
    RemoveComponentCommand(std::string name,
                           ECS::World* world,
                           EditorChangeNotifications* notifications,
                           ECS::EntityHandle entity,
                           ECS::ComponentTypeId typeId)
        : m_Name(std::move(name)), m_World(world), m_Notifications(notifications), m_Entity(entity),
          m_SnapshotLayout(ECS::CurrentLayoutRevision())
    {
        if (m_World && m_Entity.IsValid() && m_World->IsValid(m_Entity))
        {
            CaptureSnapshot(typeId);
            // Every effect that the registry has belongs to the Volume, so it goes with it.
            if (typeId == ECS::GetComponentTypeId<Components::PostProcessVolume>())
                Rendering::PostProcessEffectRegistry::ForEach([this](const Rendering::PostProcessEffectDescriptor& d)
                                                              { CaptureSnapshot(d.Type); });
        }
    }

    const char* GetName() const override { return m_Name.c_str(); }
    void Do() override { Redo(); }

    // The Volume comes back first, and its effects after it.
    void Undo() override
    {
        if (!m_World || !m_Entity.IsValid() || !m_World->IsValid(m_Entity))
            return;
        ECS::StoredRestoreLog log{.KeepsValuesInScene = true};
        std::vector<ECS::StoredComponent> restored;
        bool hasLines = false;
        for (const ComponentSnapshot& snapshot : m_Snapshots)
        {
            if (!ECS::ApplyStoredComponentBytes(*m_World, m_Entity, snapshot.TypeId, m_SnapshotLayout, snapshot.Bytes,
                                                log))
                continue;
            for (const ECS::PreservedField& line : snapshot.Lines)
                ECS::RestoreKeptLine(*m_World, m_Entity, m_SnapshotLayout, line);
            hasLines |= !snapshot.Lines.empty();
            restored.push_back({m_Entity, snapshot.TypeId, m_SnapshotLayout, snapshot.Bytes});
        }
        if (Scene::KeepStoredValues(*m_World, restored) || hasLines)
            (void)Scene::ResolveKeptComponents(*m_World); // a reload since can have brought the field of a line
        for (const ECS::StoredComponent& component : restored)
            NotifyComponentChanged(m_Notifications, m_World, m_Entity, component.TypeId);
    }

    // The effects go first, because the Volume owns them.
    void Redo() override
    {
        if (!m_World || !m_Entity.IsValid() || !m_World->IsValid(m_Entity))
            return;
        for (auto snapshot = m_Snapshots.rbegin(); snapshot != m_Snapshots.rend(); ++snapshot)
        {
            TakeSavedReferences(*m_World, m_Entity, snapshot->TypeId, snapshot->Bytes, {});
            if (m_World->RemoveComponentByTypeIdImmediate(m_Entity, snapshot->TypeId))
                NotifyComponentChanged(m_Notifications, m_World, m_Entity, snapshot->TypeId);
        }
    }

  private:
    struct ComponentSnapshot
    {
        ECS::ComponentTypeId TypeId{};
        std::vector<uint8_t> Bytes;
        std::vector<ECS::PreservedField> Lines; // the kept scene lines
    };

    // Adds the component `typeId` to m_Snapshots when the entity has it.
    void CaptureSnapshot(ECS::ComponentTypeId typeId)
    {
        ComponentSnapshot snapshot{typeId, {}, ECS::CaptureKeptLines(*m_World, m_Entity, typeId)};
        if (m_World->CaptureComponentBytes(m_Entity, typeId, snapshot.Bytes))
            m_Snapshots.push_back(std::move(snapshot));
    }

    std::string m_Name;
    ECS::World* m_World = nullptr;                                // not owned
    EditorChangeNotifications* m_Notifications = nullptr; // not owned
    ECS::EntityHandle m_Entity{};
    ECS::ComponentLayoutRevision m_SnapshotLayout = 0; // of m_Snapshots
    std::vector<ComponentSnapshot> m_Snapshots; // the removed component, then the ones that go with it
};
} // namespace

void CommitComponentRemoval(ECS::World& world, UndoRedoService* undo, EditorChangeNotifications* notifications,
                            ECS::EntityHandle entity, ECS::ComponentTypeId typeId, const std::string& label)
{
    if (!undo)
    {
        RemoveComponentCommand(label, &world, notifications, entity, typeId).Redo();
        return;
    }
    CommitGenericEdit(world, *undo, label, [&]() {
        undo->Execute(std::make_unique<RemoveComponentCommand>(label, &world, notifications, entity, typeId));
    });
}

void AddComponentRemovalItem(ContextMenuBuilder& builder, const ECS::World& world, ECS::EntityHandle entity,
                             ECS::ComponentTypeId typeId, const std::string& title, uint32_t commandId)
{
    const std::string advice = SplineRecipes::SplineGroundAuthorityController::RemovalAdvice(world, entity, typeId);
    builder.AddItem("Remove " + title + " Component", commandId,
                    advice.empty() ? MenuItemFlag_None : MenuItemFlag_Disabled, 0, EditorIcons::kTrash, "", advice);
}

} // namespace GameEngine::Editor
