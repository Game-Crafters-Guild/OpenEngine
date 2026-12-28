#pragma once

#include "EditorChangeNotifications.h"
#include "UndoRedo/History/HistorySnapshotTarget.h"
#include "UndoRedo/History/HistoryWorldRef.h"

#include "ECS/Entity.h"

#include <string>
#include <vector>

namespace GameEngine::Editor
{
/// One component on a fixed set of entities, on the main thread. A copy is the state of a snapshot
/// target: it keeps the world by its id and handle epoch, so a step never writes into a replaced world.
/// A restore checks every destination before it writes any bytes.
class HistoryComponentTargets
{
public:
    using Snapshot = HistorySnapshotTarget::Snapshot;

    HistoryComponentTargets(ECS::World* world, std::vector<ECS::EntityHandle> entities, ECS::ComponentTypeId typeId,
                            EditorChangeNotifications* notifications);

    static std::string Describe(const HistoryComponentTargets& targets, const Snapshot& before, const Snapshot& after);
    /// "Sun: Position": the entity's name, or the first name and how many more, and the changed fields.
    static std::string Title(const HistoryComponentTargets& targets, const Snapshot& before, const Snapshot& after);
    static bool IsValid(const HistoryComponentTargets& targets);
    static bool Capture(const HistoryComponentTargets& targets, Snapshot& output);
    static bool Restore(const HistoryComponentTargets& targets, const Snapshot& input);
    static bool Equal(const HistoryComponentTargets& targets, const Snapshot& before, const Snapshot& after);
    /// Takes the references that a save wrote since the step (TakeSavedReferences).
    static void Refresh(const HistoryComponentTargets& targets, Snapshot& left, Snapshot& entered);
    /// Drops the kept scene lines whose fields the edit replaced (ECS::EndReplacedLines).
    static bool Settle(const HistoryComponentTargets& targets);
    static void Notify(const HistoryComponentTargets& targets, EditChangeKind kind);

private:
    HistoryWorldRef m_World;
    std::vector<ECS::EntityHandle> m_Entities;
    ECS::ComponentTypeId m_TypeId{};
    EditorChangeNotifications* m_Notifications = nullptr;
};

namespace MultiEntityUndo
{
/// Snapshot target covering the same component on several entities, so one interactive edit over a
/// multi-entity selection undoes as one step. Wire format: uint32 entity count, uint64 component layout
/// revision of the capture, then per entity uint32 byte count followed by that entity's component bytes. When an entity
/// has a kept line of a field of the component, the lines of each entity follow (ECS::WriteKeptLines).
HistorySnapshotTarget MakeComponentSnapshotTarget(ECS::World* world, std::vector<ECS::EntityHandle> entities,
                                                  ECS::ComponentTypeId typeId,
                                                  EditorChangeNotifications* notifications);
} // namespace MultiEntityUndo
} // namespace GameEngine::Editor
