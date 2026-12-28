#pragma once

// The editor's prefab authoring: Place, Create Prefab and the queries its panels read. A game spawns
// through Scene/PrefabSpawn.h and never calls these.

#include "AssetCore/GUID.h"
#include "Components/HierarchyQueries.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ECS.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class EventSubscription;
}

namespace GameEngine::Components
{
struct Transform;
}

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

/// An entity whose scene identity a prefab command changed, with the scene identity and the instance
/// marker it had before. RestorePrefabIdentities gives them back.
struct PrefabIdentityBefore
{
    ECS::EntityHandle Entity;
    std::optional<Components::SceneEntityTag> Tag;
    std::optional<Components::PrefabInstance> Marker;
};

/// The place of a prefab part: the address that `Entity` has in the instance at `Instance`. It tells the part also
/// after a save gave the instance another scene identity.
struct PrefabPartPlace
{
    ECS::EntityHandle Entity;
    ECS::EntityHandle Instance;
    std::string Address;
};

/// The result of CreatePrefab. `Prefab` is null when nothing was created.
struct CreatedPrefab
{
    GUID Prefab;
    /// The members of the new instance, the root first, parents before children.
    std::vector<PrefabIdentityBefore> Members;
    /// The text of the file that the create replaced. Not set when the path was free.
    std::optional<std::string> ReplacedText;
};

/// What CreatePrefab does with a file that exists at its path.
enum class ExistingPrefabFile
{
    Refuse,
    Replace,
};

/// What UnpackPrefabInstance makes plain: the outer instance only, or every instance inside it too.
enum class PrefabUnpackDepth
{
    Outer,
    Completely,
};

/// The kind of one override of a prefab entity.
enum class PrefabOverrideKind
{
    Field,
    AddedComponent,
    RemovedComponent,
    RemovedChild,
};

/// One override of a prefab entity, as a scene save writes it: a field that differs from the prefab or that the
/// instance holds a record for, a component added or removed, or a child removed.
struct PrefabOverride
{
    PrefabOverrideKind Kind = PrefabOverrideKind::Field;
    /// The component's token in the scene file; empty for a RemovedChild.
    std::string Component;
    /// The field's name in the scene file for a Field; the child's address for a RemovedChild.
    std::string Field;

    bool operator==(const PrefabOverride&) const = default;
};

/// One entity of a placed prefab instance, as DescribePrefabInstance reports it.
struct PrefabInstanceEntity
{
    ECS::EntityHandle Entity;
    /// True for an entity under the instance that is not part of the prefab: a scene save writes it
    /// as an entity of its own.
    bool AddedOnInstance = false;
    /// The overrides of a prefab entity, in component order. The root's placement
    /// (transform, name, sibling order) is no override. Empty for an entity added on the instance.
    std::vector<PrefabOverride> Overrides;

    bool HasOverrides() const { return !Overrides.empty(); }
};

/// A prefab file's text before and after an apply: an apply's undo writes Before, its redo After.
struct PrefabFileEdit
{
    std::filesystem::path File;
    std::string Before;
    std::string After;
};

/// One override of one prefab entity, for ApplyPrefabOverrides, RevertPrefabOverride and the record calls.
struct PrefabOverrideTarget
{
    ECS::EntityHandle Entity;
    PrefabOverride Override;
};

/// The editor's Place: SpawnPrefab after it loads `prefab` and the prefabs its PrefabRef fields name, and keeps
/// them resident while `world` exists, as a scene load does. Each entity gets a new scene identity, so a scene
/// save writes a [prefab] section. Returns the root, or an invalid handle with the cause logged. Main thread only.
ECS::EntityHandle PlacePrefab(ECS::World& world, const GUID& prefab, const Components::Transform& at,
                              ECS::EntityHandle parent);

/// The editor's Create Prefab: writes the subtree under `root` to the .prefab file `prefabFile` and makes it an
/// instance in place; every handle stays valid, and the prefabs its PrefabRef fields name stay resident for `world`.
/// A file that exists is refused, or with Replace takes the new text in one step and keeps its GUID.
/// On failure returns the null GUID, with the cause and the fix in `outError`; the file and the entities are then as
/// before, also when memory runs out or an exception leaves the call. When the system does not give the old file its
/// path back, that file stays beside it, and `outError` names it. Main thread only.
CreatedPrefab CreatePrefab(ECS::World& world, ECS::EntityHandle root, const std::filesystem::path& prefabFile,
                           std::string& outError, ExistingPrefabFile existing = ExistingPrefabFile::Refuse);

/// The editor's Unpack: makes the instance at `root` plain entities with the values it shows. The root keeps
/// its identity, every member gets a new one; an instance inside stays one unless `depth` is Completely.
/// Returns the changed entities with what they had, parents first; empty with `outError` when refused.
std::vector<PrefabIdentityBefore> UnpackPrefabInstance(ECS::World& world, ECS::EntityHandle root,
                                                       PrefabUnpackDepth depth, std::string& outError);

/// Gives `copies`, which still have the scene identities of their originals, identities of their own. They hold each
/// copied root with everything below it, a parent before its children. An instance of a prefab in a copy stays one, with
/// its overrides and a new identity, and a subscene stays one, so a save writes one more line that names its file. Any
/// other copy has none until a save gives it one, and a copy of an object without an identity, such as one that a game
/// spawned, stays as it is. A step of CopyEntitySubtrees. Main thread only.
void GiveCopySceneIdentities(ECS::World& world, std::span<const ECS::EntityHandle> copies);

/// The places of the prefab parts in `entities` and of the parts under them. Take them before a step moves or deletes
/// the entities, for the undo of the step. Main thread only.
std::vector<PrefabPartPlace> CapturePartPlaces(ECS::World& world, std::span<const ECS::EntityHandle> entities);

/// Gives each entity of `places` that is no part of its instance now the scene identity of its place, made from the one
/// that the instance has. Call it when an undo has put the entities back there: a save gives a part that is away an
/// identity of the scene's own, and it can give the instance a new one. Main thread only.
void RestorePartPlaces(ECS::World& world, std::span<const PrefabPartPlace> places);

/// Loads the prefab of each instance among the parts of `places` that is no part any more, and keeps it loaded for
/// `world`. For a move: a file change reaches only the instances of the prefabs that the world holds. Main thread only.
void HoldPrefabsOf(ECS::World& world, std::span<const PrefabPartPlace> places);

/// Gives each entity of `before` that is alive the scene identity and the instance marker it had: the
/// undo of CreatePrefab and UnpackPrefabInstance. Main thread only.
void RestorePrefabIdentities(ECS::World& world, std::span<const PrefabIdentityBefore> before);

/// Rebuilds, as a new generation, every resident template built from the file of `prefab`, after a
/// write the file watcher has not reported yet, and gives the instances of every world that holds it the
/// new generation. A template that does not build is logged and keeps its previous generation. Main
/// thread only.
void RebuildPrefab(const GUID& prefab);

/// The start of Play: loads the prefabs that the PrefabRef fields in `world` name, and at every depth the ones that
/// these name, and keeps them loaded as a scene load does. So a game spawns also a prefab whose field was set, pasted
/// or duplicated after the scene was opened. A prefab that cannot be read is logged. Main thread only.
void LoadNamedPrefabs(ECS::World& world);

/// While `deferred` is true, a prefab file change does not change the instances in `world`, also after
/// `world` is cleared. Setting it back to false gives them every change made in the meantime. The editor
/// defers its scene during Play and restores it before it sets this back, also when the game loaded another scene. The
/// prefabs that the scene holds stay in memory for this. Main thread only.
void SetPrefabPropagationDeferred(ECS::World& world, bool deferred);

/// Calls `onChanging` on the main thread before a prefab file change writes into the instances in a world. The call stops when
/// the returned subscription is destroyed.
[[nodiscard]] EventSubscription SubscribePrefabInstancesChanging(std::function<void(ECS::World&)> onChanging);

/// Calls `onChanged` on the main thread after a prefab file change changed the instances in a world:
/// their fields, components or entities. The call stops when the returned subscription is destroyed.
[[nodiscard]] EventSubscription SubscribePrefabInstancesChanged(std::function<void(ECS::World&)> onChanged);

/// Gives the prefab entity `entity` the prefab's value for `prefabOverride`: the field's value (the prefab's whole
/// form when it holds the field in another form, ISceneComponentSchema::GetFormFields), the component removed when
/// the instance added it, or the component with the prefab's values when the instance removed it. No reverted field
/// keeps a record; the revert appends to `outForgottenRecords` each record of another field of the whole form that it
/// drops, so that an undo can give it back. False, with the cause in `outError`, when the prefab does not have the target.
/// Main thread only.
bool RevertPrefabOverride(ECS::World& world, ECS::EntityHandle entity, const PrefabOverride& prefabOverride,
                          std::vector<PrefabOverrideTarget>& outForgottenRecords, std::string& outError);

/// The entity of the prefab template that the prefab entity `entity` instantiates, in the prefab library's world:
/// it holds the prefab's values. A null world when `entity` is in no resident prefab instance. Main thread only.
struct PrefabTemplateEntity
{
    const ECS::World* World = nullptr;
    ECS::EntityHandle Entity;
};
PrefabTemplateEntity FindPrefabTemplateEntity(ECS::World& world, ECS::EntityHandle entity);

/// The entity of the prefab template at `address` (entity ids joined by '.', the root's is empty), in the prefab of
/// the outermost instance that holds `entity`. A null world when the prefab is not resident or has no entity at
/// `address`. Main thread only.
PrefabTemplateEntity FindPrefabTemplateEntityAt(ECS::World& world, ECS::EntityHandle entity, std::string_view address);

/// Writes each of `targets` into the innermost prefab file that authors its entity, one write per file (the entity's
/// whole form when that file holds the field in another form, ISceneComponentSchema::GetFormFields), then rebuilds
/// the written files once and updates the instances in every open world as WritePrefabFileTexts does. `outEdits` holds
/// each written file's text before and after. False, with the cause in `outError`, when the prefab does not have a
/// target or an entity holds a component whose native module is not loaded (then no file is written), when a write
/// fails, or when memory fails before the instances show the change (then `outEdits` still undoes it). No applied field
/// keeps a record; the apply appends to `outForgottenRecords` each record of a field of a whole form that it drops
/// beyond `targets`, so that an undo can give it back. Main thread only.
bool ApplyPrefabOverrides(ECS::World& world, std::span<const PrefabOverrideTarget> targets,
                          std::vector<PrefabFileEdit>& outEdits, std::vector<PrefabOverrideTarget>& outForgottenRecords,
                          std::string& outError);

/// Gives each Field target of `targets` a record: the field stays an override of its entity when its value equals
/// the prefab's, and a prefab change does not move it. Other kinds have no record. Returns the targets that had no
/// record before. Any thread.
std::vector<PrefabOverrideTarget> RecordPrefabOverrides(const ECS::World& world,
                                                        std::span<const PrefabOverrideTarget> targets);

/// Drops the record of each Field target of `targets`: the field is an override again only while its value
/// differs from the prefab's. Returns the targets that had a record. Any thread.
std::vector<PrefabOverrideTarget> ForgetPrefabOverrides(const ECS::World& world,
                                                        std::span<const PrefabOverrideTarget> targets);

/// Gives `to`, a copy of the entity `from`, the override records of `from`. Any thread.
void CopyPrefabOverrideRecords(const ECS::World& world, ECS::EntityHandle from, ECS::EntityHandle to);

/// The text that WritePrefabFileTexts gives a prefab file.
struct PrefabFileText
{
    std::filesystem::path File;
    std::string Text;
};

/// Gives each prefab file of `files` its text, rebuilds every resident prefab that reads one of them, and gives each
/// instance of those prefabs in every open world the new prefab values of every field, component and entity
/// it does not override. All files or none: false, with the cause in `outError`, when a file cannot be written, or when
/// memory fails before each instance shows it. Each file is then as before, except where the system does not put an old
/// one back: it stays beside the new one, and `outError` names it. Main thread only.
bool WritePrefabFileTexts(std::span<const PrefabFileText> files, std::string& outError);

/// An entity field under a prefab's root that names an entity outside the prefab.
struct OutgoingReference
{
    /// The entity that holds the field.
    ECS::EntityHandle Entity;
    /// The component of `Entity` that holds the field.
    ECS::ComponentTypeId Component = 0;
    /// The reflected name of the field in `Component`.
    std::string Field;
    /// The entity outside the prefab that the field names.
    ECS::EntityHandle Target;
};

/// The entity fields under `root` that name an entity outside the subtree, in component order. CreatePrefab
/// writes each as empty in the file and keeps it as an override on the new instance. Empty when `root` is
/// not alive.
std::vector<OutgoingReference> CollectOutgoingReferences(ECS::World& world, ECS::EntityHandle root);

/// The number of entities CreatePrefab writes for `root`: the root and every entity under it,
/// RuntimeOnlyEntity branches left out. Zero when `root` is not alive.
std::size_t CountPrefabEntities(ECS::World& world, ECS::EntityHandle root);

/// Describes the instance at `root` (root first, skipping children of added entities) using `parentIndex` to
/// walk only its subtree; returns false with `out` empty if `root` is no instance root or its prefab is not
/// resident. Main thread only. Keep one `parentIndex` across calls: it rebuilds only when `Parent` rows change.
bool DescribePrefabInstance(ECS::World& world, ECS::EntityHandle root, Components::ParentRelationIndex& parentIndex,
                            std::vector<PrefabInstanceEntity>& out);

} // namespace GameEngine::Scene
