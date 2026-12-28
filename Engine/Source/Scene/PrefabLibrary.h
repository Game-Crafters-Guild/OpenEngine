#pragma once

// The prefab library: one private world that holds a template of every resident prefab, resolved
// once from its file with its nesting and variant chain applied. A placed instance and a spawn are
// batch clones of a template (PrefabLibrary::Clone). The engine owns one (EngineCore,
// beside its AssetManager); a scene load off the main thread or with no engine builds one of its
// own for that load.
//
// Thread rule: written on the main thread only, at scene load, at PrefabRef resolution, at asset
// reload completion and at the first clone after a component layout changed, never inside a job.
// A spawn takes no lock but the one of SplineService, for each entity with a Spline.

#include "AssetCore/GUID.h"
#include "ECS/ClonePlan.h"
#include "ECS/ECS.h"
#include "ECS/Reflection.h"
#include "Events/Event.h"
#include "Scene/SceneIO.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::ECS
{
class EntityRemap;
class World;
struct ComponentLayoutChange;
}

namespace GameEngine::Scene
{

// One prefab resolved into the library world.
struct PrefabTemplate
{
    // A load-report row of the template's build, replayed for every placed instance: its entity
    // id is relative to the instance root, and EntityIndex names the template entity it was
    // recorded on (-1 for none).
    struct Row
    {
        SceneDegradation::Skip Skip;
        std::int32_t EntityIndex = -1;
    };
    // Where an entity is authored: Files[File], at the entity's header line. Ids has the id of each [prefab] section
    // around that file, outermost first, and the entity's id in the file, joined with '.'. An entity that gets another
    // parent has another address and the same Ids.
    struct Origin
    {
        std::uint32_t File = 0;
        int Line = 0;
        std::string Ids;
    };

    // A part that is not under the part that its address names, because a nested prefab lost that part: it is under the
    // part at ParentAddress. HasIdAlone is true when no other part there has the same last id.
    struct DisplacedPart
    {
        std::string Address;
        std::string ParentAddress;
        bool HasIdAlone = true;
    };

    // The value that a component had in a field before a reload took the field away or changed its type or size.
    struct ReplacedField
    {
        std::string Address; // of the entity
        ECS::ComponentTypeId Component = 0;
        std::string Name;
        ECS::FieldTypeId Type{};
        std::vector<std::uint8_t> Bytes;
    };

    std::filesystem::path Path; // absolute, lexically normal
    GUID Source{};              // the prefab asset's GUID; null when no resolver named it
    std::uint64_t Generation = 0;

    // The template's entities in template order (file order), the root first, with the address of
    // each under the root (the root's is empty) and where each is authored.
    std::vector<ECS::EntityHandle> Entities;
    std::vector<std::string> Addresses;
    std::vector<Origin> Origins;
    std::vector<Row> Rows;
    std::vector<DisplacedPart> DisplacedParts; // empty in almost every prefab
    // The newest one for each address, component and name; the next generation takes them over. A restore of values
    // from before the reload (Scene::KeepStoredValues) finds the overrides of an instance with them.
    std::vector<ReplacedField> ReplacedFields;

    // The clone plan of Entities, built when the generation is inserted and again after a component
    // layout changed: every placement and spawn of this generation copies through it (PrefabLibrary::Clone).
    ECS::ClonePlan Plan;
    // The Log names the refused copy of this generation (PrefabLibrary::CanClone). A new plan clears it.
    mutable bool RefusedCopyReported = false;

    // Every file the build read, Path first, then its nested prefabs, variant bases and included files, and then the
    // file of each asset that its lines name and that was not there: a change to any of them rebuilds the template.
    // A later build that fails adds the prefab files that it read or could not read (PrefabLibrary::WaitForFiles).
    std::vector<std::filesystem::path> Files;
    // The asset of each of Files, which a moved file keeps. The library fills it: null for a file that the registry
    // did not have then, and in the library of one scene load.
    std::vector<GUID> FileAssets;

    // The root has no authored Name: a placed instance names it after the instance id.
    bool RootTakesFallbackName = false;

    // The index of each of Entities that has a Spline: PrefabLibrary::Clone gives its copy a spline of its own.
    std::vector<std::uint32_t> SplineEntities;
};

class PrefabLibrary
{
  public:
    /// A library for one scene load.
    PrefabLibrary();
    /// The engine's library: it resolves prefab GUIDs through `assetManager` and rebuilds a
    /// resident template when a file it was built from changes.
    explicit PrefabLibrary(AssetManager& assetManager);
    ~PrefabLibrary();
    PrefabLibrary(const PrefabLibrary&) = delete;
    PrefabLibrary& operator=(const PrefabLibrary&) = delete;

    /// The world the templates live in. Templates are built in it directly.
    ECS::World& GetWorld() { return *m_World; }
    const ECS::World& GetWorld() const { return *m_World; }

    /// The newest generation of the prefab at `path` (absolute, in any spelling of the file), or null.
    const PrefabTemplate* FindByPath(const std::filesystem::path& path);
    /// The newest generation of the prefab asset `source`, or null when it is not resident.
    const PrefabTemplate* FindByGuid(const GUID& source) const;
    /// The generation of the prefab asset `source` that the instances of `world` show, or null when `world` does not
    /// hold it.
    const PrefabTemplate* FindShown(const ECS::World& world, const GUID& source) const;
    /// FindByGuid for a spawn: null also when only the set-aside holds of a deferred world keep the prefab, because
    /// the scene that runs did not load it.
    const PrefabTemplate* FindForSpawn(const GUID& source) const;

    /// Adds a template built in GetWorld() and plans its clone. A prefab already resident gets a
    /// new generation; the old one stays valid until the next CollectAtFrameBoundary.
    const PrefabTemplate& Insert(PrefabTemplate built);
    /// After a build of the prefab at `path` that failed: a change of one of `files`, which the build read or
    /// could not read, builds the prefab again. Does nothing when the prefab is not resident.
    void WaitForFiles(const std::filesystem::path& path, std::span<const std::filesystem::path> files);

    /// False while the type of a component of `prefab`, a template of this library, is not registered; the Log says so
    /// once for each prefab until it copies again. The first call after a module reload changed a component's layout
    /// plans the templates again.
    bool CanClone(const PrefabTemplate& prefab);
    /// Creates a copy of `prefab` in `world`; the copies are remap.GetTargets(), in template order. The copy of a
    /// Spline has a spline of its own. Returns StalePlan when CanClone is false.
    ECS::CloneResult Clone(const PrefabTemplate& prefab, ECS::World& world, ECS::EntityRemap& remap);

    /// Keeps `prefab` resident while `world` lives and has not been cleared since. The instances
    /// of `world` show `prefab`'s generation until a rebuild gives them a newer one.
    void Hold(ECS::World& world, const PrefabTemplate& prefab);
    /// The newest generation of each prefab that `world` holds, when no earlier call returned it: the caller holds the
    /// prefabs that it names (HoldNamedPrefabs).
    std::vector<const PrefabTemplate*> TakePrefabsToFollow(const ECS::World& world);
    /// A field in `world`, or in a prefab that it holds, names `source`, which cannot be read. The next change of a
    /// prefab or scene file reads it again and holds it for `world`: the error can be in a file that it nests or
    /// includes. Logs `error` when it is not the one that the last try gave.
    void WaitForPrefab(ECS::World& world, const GUID& source, std::string error);

    /// The frame boundary: drops the holds of destroyed or cleared worlds, frees every retired
    /// generation that no world's instances show, and evicts every prefab no world holds. A deferred world that is
    /// cleared keeps its holds set aside.
    void CollectAtFrameBoundary();

    /// Rebuilds, as a new generation, every resident template built from a file `changed` names, or
    /// built while that file was missing, and gives the instances of every world that holds it the
    /// new generation.
    void RebuildChanged(std::span<const GUID> changed);
    /// RebuildChanged for the absolute paths `files`.
    void RebuildFiles(std::span<const std::filesystem::path> files);
    /// Gives the newest generation of each prefab the paths that its files have now. A rebuild does it first. Another
    /// use of PrefabTemplate::Files calls it, because the file watcher can report a renamed folder without its files.
    void FollowMovedFiles();
    /// The end of a module load or reload: rebuilds, as a new generation, every resident template whose files have a
    /// value that the template lacks, and gives the instances of every world that holds it the new generation. Such a
    /// template
    /// - keeps a component of a type that is registered now (a module loaded after the build),
    /// - keeps a line of a field that its component has now (a reload added the field), or
    /// - has a component with a field that came back, or that has another type or size, since the last call: the
    ///   layout migration gave this field its default.
    /// Returns the worlds whose instances changed. The caller fires InstancesChanged for them, after it applied the
    /// other data that waited for the module.
    [[nodiscard]] std::vector<ECS::World*> RebuildTemplatesAfterReload();

    /// Before the worlds migrate: keeps the values that each resident prefab has in the fields `leaving` of `change`
    /// (PrefabTemplate::ReplacedFields).
    void KeepReplacedFields(const ECS::ComponentLayoutChange& change, std::span<const ECS::FieldInfo* const> leaving);

    /// While `deferred` is true, a rebuild does not change the instances of `world`, also after a
    /// World::Clear. Setting it back to false gives them the newest generation of every prefab the world
    /// holds. The caller has brought back the entities of the call with true by then, so the world holds again
    /// what it held before a World::Clear in between.
    void SetPropagationDeferred(ECS::World& world, bool deferred);

    /// Fires on the main thread before a rebuild writes into the instances of a world. The rebuild can then find that no
    /// instance changes.
    Event<ECS::World&> InstancesChanging;

    /// Fires on the main thread after a rebuild changed an instance of a world: a field written, or an
    /// entity added or removed. A rebuild that changes no instance fires nothing.
    Event<ECS::World&> InstancesChanged;

    /// Logs, once per GUID, that a spawn named the prefab `source` while it is not resident, with
    /// the fix. Any thread.
    void ReportNotResident(const GUID& source) const;

    /// The number of worlds that hold the prefab at `path`.
    std::uint32_t GetReferenceCount(const std::filesystem::path& path);
    std::size_t GetResidentCount() const { return m_RecordByPath.size(); }
    std::size_t GetRetiredCount() const;

  private:
    struct Record
    {
        std::unique_ptr<PrefabTemplate> Current;
        std::vector<std::unique_ptr<PrefabTemplate>> Retired;
        std::uint32_t References = 0;         // worlds that hold it
        std::uint32_t SetAsideReferences = 0; // deferred worlds that held it before their clear

        bool IsHeld() const { return References > 0 || SetAsideReferences > 0; }
    };
    // A prefab a world holds, with the generation the world's instances show. The hold counts in the record, which
    // lives as long as one does.
    struct HeldPrefab
    {
        Record* Prefab = nullptr;
        const PrefabTemplate* Shown = nullptr;
        // The generation whose names the world holds too.
        std::optional<std::uint64_t> FollowedGeneration;
    };
    // Named by a field, and could not be read.
    struct AwaitedPrefab
    {
        GUID Source;
        std::string Error;
    };
    struct WorldHolds
    {
        ECS::World* World = nullptr; // alive while FindLiveEntityHandleEpoch of its id gives Epoch
        std::uint64_t Epoch = 0;
        std::vector<HeldPrefab> Prefabs;
        std::vector<AwaitedPrefab> Awaited;
    };
    struct DeferredWorld
    {
        std::uint64_t Epoch = 0; // the world's run of entity handles when the deferral began
        WorldHolds SetAside;     // the holds of that run, after the world was cleared
    };
    // A field that a component type has, or had until a reload took it away.
    struct KnownField
    {
        std::string Name;
        std::uint32_t Size = 0;
        ECS::FieldTypeId Type{};
        bool IsGone = false;
    };

    void AssertWritable() const;
    // Follows the moved files first when the registry has the file of another prefab at `path`.
    Record* FindRecord(const std::filesystem::path& path);
    Record* FindRecord(const GUID& source) const;
    // True when the registry leads `name` to a file, and it is not the file of `own`.
    bool IsOfAnotherFile(const GUID& name, const GUID& own) const;
    // The prefab of the registered `asset`, also when it was loaded before the file got this GUID from its new path.
    Record* FindRecordOfAsset(const GUID& asset) const;
    // Makes `record` known by the path of `prefab`, its newest generation, and by each GUID of its asset. After a move
    // the registry keeps the GUID from before it, and a scene that is loaded then has the GUID of the new path.
    void NameRecord(Record& record, const PrefabTemplate& prefab);
    // Plans `prefab` when its plan is stale. While the module of one of its components is not loaded, no field table
    // names that component's entity fields, so the template keeps its stale plan.
    void PlanTemplate(PrefabTemplate& prefab);
    // Plans each generation of each prefab whose plan is stale.
    void PlanStaleTemplates();
    // Takes the fields of each component type of `prefab` that m_KnownFields does not have.
    void RememberFields(const PrefabTemplate& prefab);
    // Updates m_KnownFields. Returns the types with a field that a layout migration gave its default although a prefab
    // file can have its value.
    FlatSet<ECS::ComponentTypeId> TakeTypesWithResetFields();
    // The GUID that the registry has for `file`, or null.
    GUID AssetAt(const std::filesystem::path& file) const;
    void RebuildKeys(std::span<const std::string> changedFiles);
    // Reads each prefab that a world waits for again, and holds the ones that it can read.
    void HoldAwaitedPrefabs();
    // The holds of `world`, without those from before its last clear.
    WorldHolds& HoldsOf(ECS::World& world);
    // The worlds that hold or await a prefab, without the destroyed and the cleared ones.
    std::vector<ECS::World*> CollectHoldingWorlds() const;
    // Builds each of `stale` again from its files and gives the worlds that hold it the new generation. Returns the
    // worlds whose instances changed, for InstancesChanged.
    std::vector<ECS::World*> RebuildTemplates(std::span<const PrefabTemplate* const> stale);
    // Gives the instances of the world `worldId` the newest generation of every prefab `holds` names.
    // Returns true when an instance changed. Does nothing when that world is destroyed or cleared.
    bool PropagateToHolder(std::uint64_t worldId, WorldHolds& holds);
    // For a world that is destroyed or cleared: releases `holds`, or sets them aside when a deferred world had them at
    // the start of its deferral.
    void DropHolds(std::uint64_t worldId, WorldHolds& holds);
    void ReleaseHolds(WorldHolds& holds);
    // Gives `holds` each hold of `setAside` that it does not have.
    void TakeBack(WorldHolds& holds, WorldHolds& setAside);
    void ReleaseSetAside(WorldHolds& setAside);
    void DestroyTemplate(const PrefabTemplate& prefab);

    std::unique_ptr<ECS::World> m_World;
    std::vector<std::unique_ptr<Record>> m_Records; // each stays at its place in memory: holds point to it
    FastHashMap<std::string, Record*> m_RecordByPath; // by the registry key of Path
    FastHashMap<GUID, Record*> m_RecordBySource;
    FastHashMap<std::uint64_t, WorldHolds> m_HoldsByWorld;
    FastHashMap<std::uint64_t, DeferredWorld> m_DeferredWorlds; // by world id; kept until the world is destroyed
    // By component type of a template, in the engine's library: every field that the type had since its first template.
    FastHashMap<ECS::ComponentTypeId, std::vector<KnownField>> m_KnownFields;

    AssetManager* m_AssetManager = nullptr; // set for the engine's library
    EventSubscription m_FilesChanged;

    mutable std::mutex m_NotResidentMutex;
    mutable FastHashSet<GUID> m_ReportedNotResident;
};

} // namespace GameEngine::Scene
