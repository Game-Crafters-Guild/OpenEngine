#pragma once

// Component bytes that outlive their capture (a world snapshot, an undo step) across a hot reload, which re-packs the
// live worlds only. A store keeps CurrentLayoutRevision() beside the bytes and restores with ApplyStoredComponentBytes.
// The scene lines that the world keeps for a component are a part of its state. A store that can bring a removed
// component back takes them with CaptureKeptLines and gives each one back with RestoreKeptLine.

#include "ECS/ECS.h" // EntityHandle

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::ECS
{
class World;
struct ComponentLayoutChange; // ECS/Component/ComponentMigration.h
struct PreservedField;
using ComponentTypeId = std::uint64_t;

/// Counts the layout changes of this process. It has no meaning in another process.
using ComponentLayoutRevision = std::uint64_t;

/// Identifies a layout by its fields and size, also in another process: equal layouts have equal fingerprints.
using ComponentLayoutFingerprint = std::uint64_t;

/// One component in a store of captured bytes.
struct StoredComponent
{
    EntityHandle Entity;
    ComponentTypeId TypeId = 0;
    ComponentLayoutRevision Revision = 0; // at the capture
    std::span<const std::uint8_t> Bytes;  // not owned
};

/// The component types whose lost values one restore has named in the log. A restore uses one object for all its
/// entities, so it writes one warning for each type.
struct StoredRestoreLog
{
    std::vector<ComponentTypeId> NamedTypes;
    /// The caller gives the restored components to Scene::KeepStoredValues, which keeps the values that have no field
    /// to go to and names the ones that it cannot keep: no warning for them here.
    bool KeepsValuesInScene = false;
};

/// The revision that bytes captured now have. Any thread.
ComponentLayoutRevision CurrentLayoutRevision();

/// Points `bytes`, captured at `revision`, at the same values in the layout `typeId` has now, mapped by field name
/// straight from the captured layout. An unchanged type keeps `bytes` and allocates nothing; otherwise `remapped`
/// holds the result. While the module of `typeId` is not loaded, the result has the layout in which the worlds store
/// the type. False, with a warning, when the changed type has no defaults to map into or `bytes` has another size than
/// its layout. Main thread.
/// `live` is the component as the restore finds it, and it gives the value of each field that the stored layout did not
/// have: the field can have got its value since. Without it (empty) the field gets its default.
/// A restore gives its `log`: one warning for each type then names the fields whose value has no field to go to,
/// because the field was removed or changed its type or size. A read that restores nothing gives null.
bool StoredBytesInCurrentLayout(ComponentTypeId typeId, ComponentLayoutRevision revision,
                                std::span<const std::uint8_t>& bytes, std::vector<std::uint8_t>& remapped,
                                StoredRestoreLog* log, std::span<const std::uint8_t> live);

/// The change from the layout that `typeId` had at `revision` to the one it has now, over all reloads between them.
/// Empty when no reload changed the layout since. The views of its old tables stay valid; those of its new fields hold
/// until the next layout change. Main thread.
std::optional<ComponentLayoutChange> LayoutChangeSince(ComponentTypeId typeId, ComponentLayoutRevision revision);

/// The fingerprint of the layout `typeId` has now. Main thread.
ComponentLayoutFingerprint LayoutFingerprint(ComponentTypeId typeId);

/// A layout that a component type has or had in this process.
struct KnownComponentLayout
{
    ComponentLayoutRevision Revision = 0; // one at which the type had it
    std::size_t Size = 0;                 // of the component, in bytes
};

/// The layout `fingerprint` of `typeId`; empty when the type never had it in this process. Main thread.
std::optional<KnownComponentLayout> FindKnownLayout(ComponentTypeId typeId, ComponentLayoutFingerprint fingerprint);

/// World::ApplyComponentBytesImmediate for bytes captured at `revision`, by the restore that `log` belongs to. A field
/// that the stored layout did not have keeps its value. False when nothing was written. Main thread.
bool ApplyStoredComponentBytes(World& world, EntityHandle entity, ComponentTypeId typeId,
                               ComponentLayoutRevision revision, const std::vector<std::uint8_t>& stored,
                               StoredRestoreLog& log);

/// The lines that `world` keeps for the component `typeId` of `entity`, which a removal of the component drops. A line
/// that a write to its field replaced has the mark PreservedField::WasReplaced: an undo of the write can come after the
/// restore. Main thread.
std::vector<PreservedField> CaptureKeptLines(const World& world, EntityHandle entity, ComponentTypeId typeId);

/// Drops each kept line of the component `typeId` of `entity` whose field a write replaced: no later write of the value
/// that the field had at the load brings its text back. An editor step calls it after its writes, and its undo gives the
/// lines back. A line without a byte range (PreservedField::FieldSize) stays, because its schema has the answer. True
/// when a line was dropped. Main thread.
bool EndReplacedLines(World& world, EntityHandle entity, ComponentTypeId typeId);

/// Appends `lines` to `out`.
void WriteKeptLines(std::vector<std::uint8_t>& out, std::span<const PreservedField> lines);
/// Reads the lines of one WriteKeptLines from the front of `bytes` into the empty `lines`; `bytes` then starts behind
/// them. False for damaged bytes.
[[nodiscard]] bool ReadKeptLines(std::span<const std::uint8_t>& bytes, std::vector<PreservedField>& lines);

/// Gives `entity` back `line`, captured at `revision`, in the place of the present line of its field. Call it after the
/// bytes are restored; nothing happens when a living entity does not have the component of the line. A line whose
/// field is gone since, or has another type or size, waits for the field (PreservedField::AwaitsField), and
/// Scene::ResolveKeptComponents applies it once the field is there. A replaced line (WasReplaced) whose field is gone
/// does nothing. Scene::KeepStoredValues does the same for the values in the bytes: call it after the lines. Main
/// thread.
void RestoreKeptLine(World& world, EntityHandle entity, ComponentLayoutRevision revision, PreservedField line);
} // namespace GameEngine::ECS
