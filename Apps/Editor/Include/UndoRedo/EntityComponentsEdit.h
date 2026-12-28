#pragma once

#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/ECS.h"
#include "ECS/UnresolvedComponentStore.h"
#include "UndoRedo/Spline/CopiedSpline.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;
class UndoRedoService;

/// Records changed, added, or removed component bytes, the changed points of a spline, and changed lines of the
/// components that the entity only keeps the text of; refused or throwing edits restore the starting components.
/// Settle the previous action before opening an enclosing snapshot or calling this function.
/// Enclosing snapshots remain active during `edit`. For changed components, `notify` runs before publication.
bool CommitEntityComponentsEdit(ECS::World& world, ECS::EntityHandle entity, UndoRedoService* undo,
                                EditorChangeNotifications* notifications, const std::string& label,
                                const std::function<bool()>& edit, const std::function<void()>& notify = {});

/// CommitEntityComponentsEdit that announces a commit of each component in `types`. What the announcement records, such
/// as the override of a prefab instance, joins the step, so an undo of the step takes it back too.
bool CommitAnnouncedComponentsEdit(ECS::World& world, ECS::EntityHandle entity, UndoRedoService* undo,
                                   EditorChangeNotifications* notifications, const std::string& label,
                                   std::span<const ECS::ComponentTypeId> types, const std::function<bool()>& edit);

// The state of one component: its bytes, the scene lines that the world keeps for it, and the points of a spline.
struct ComponentState
{
    std::vector<std::uint8_t> Bytes;
    std::vector<ECS::PreservedField> Lines;
    CopiedSpline Spline{}; // of a SplineComponent; empty in a step that did not change it
};

// Every component an entity carries, with its state, in type id order.
struct EntityComponentBytes
{
    ECS::ComponentLayoutRevision Layout = 0; // of the states below
    std::vector<std::pair<ECS::ComponentTypeId, ComponentState>> Components;
    // The components that the entity only keeps the lines of: no loaded module has them, or their name is not clear.
    std::vector<ECS::PreservedComponent> KeptComponents;
};

/// What a step of the undo history copies from `world`. The construction first gives each new row its place
/// (GivePlacesToNewRows), because an object that a step brings back without one becomes the last row. A step copies an
/// entity or the whole world only from here. UndoStepCopiesTests reads the sources for one that does not.
class StepCapture final
{
public:
    explicit StepCapture(ECS::World& world);

    /// The components that `entity` carries now, which RestoreEntityComponents gives back.
    EntityComponentBytes Entity(ECS::EntityHandle entity) const;
    /// The bytes for a WorldSnapshotCommand.
    std::vector<std::uint8_t> WholeWorld() const;
    /// For a step that copies the components of its own kind of entity.
    const ECS::World& GetWorld() const { return m_World; }

private:
    ECS::World& m_World;
};

// Gives each kept component of `captured` the lines that `entity` has for it now: the Inspector changes them without a
// step of the history. One that the entity does not keep any more stays as it was captured.
void TakeKeptLines(const ECS::World& world, ECS::EntityHandle entity, EntityComponentBytes& captured);

// Gives `entity` the components of `captured` with their values, in the layout each type has now, and
// removes each component that `captured` does not hold. The entity keeps the scene id that it has now. Announces each
// component it wrote as an UndoRedo change. `log` is one object for all the entities of the restore.
void RestoreEntityComponents(ECS::World& world, ECS::EntityHandle entity, const EntityComponentBytes& captured,
                             EditorChangeNotifications* notifications, ECS::StoredRestoreLog& log);

} // namespace GameEngine::Editor
