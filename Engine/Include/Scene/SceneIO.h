#pragma once

#include "AssetCore/AssetRegistry.h" // AssetReference
#include "AssetCore/GUID.h"
#include "Components/SceneEntityTag.h"
#include "ECS/Entity.h"
#include "Mathematics/WorldPosition.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneEmbedMaterializer.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneValue.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
struct PreservedField;
} // namespace GameEngine::ECS

namespace GameEngine::Scene
{
class ISceneComponentSchema;

struct SceneIOError
{
    std::filesystem::path file;
    int line = 0; // 0 when unknown/not applicable
    std::string message;

    // True when a load that clears the world failed after the clear, because the memory for the objects ended: what the
    // caller had open is gone, and the world is empty. False for a scene that is refused before the clear, and for an
    // additive load.
    bool worldCleared = false;
};

// What WriteSceneFile returns. A set error means the call failed. It converts to true when no error is
// set.
struct SceneIOResult
{
    std::optional<SceneIOError> Error;
    // Each line that the save left out because another component sets its field each frame
    // (Scene/DrivenFields.h), once, entity by entity in the order of the file.
    std::vector<DrivenLineLeftOut> LinesLeftOut;
    // The text of the file, when the call wrote it. Another program can change the file directly after the write.
    std::string WrittenText;

    explicit operator bool() const { return !Error.has_value(); }
};

// Everything one load could not apply. Empty => the scene loaded cleanly.
struct SceneDegradation
{
    // What a save of the scene does with the line of a row.
    enum class SaveEffect : std::uint8_t
    {
        WritesBack,     // writes the text that the load kept
        Removes,        // writes the scene file without the line
        LeavesInItsFile // does not write the file that has the line: the one of a prefab or a subscene
    };

    // What a load-report row records: a line the load could not apply (or one that applied, but that a save loses
    // because of such a line), an override line of a prefab instance whose address names no entity of the
    // prefab, an override line under a child that the same instance removes, the section of a subscene that has no
    // objects or of a prefab instance that has no parts, because its file did not load, or the parent of an object that
    // is switched off, because the subscene or the instance of that parent does not have it.
    enum class SkipKind
    {
        Unapplied,
        OrphanedOverride,
        UnderRemovedEntity,
        LostFile,
        LostParent,
    };

    // One component or field assignment the loader could not apply. The load CONTINUED past it, so the
    // entity exists and everything else about it is live — this records exactly what did not make it in.
    // A scene authored against a newer build than the one opening it (a field or an enumerator that this
    // binary does not know), a field name the component does not have (renamed, removed or misspelled),
    // or a value whose syntax this parser cannot read at all produces one of these per assignment instead
    // of costing the user the whole scene. A component type no module registers is kept, not recorded
    // here. An object whose parent is a part that its prefab does not have goes under the nearest part and
    // is a row with the field "parent". So is an object whose parent is an object that its subscene does not have: it
    // is switched off and keeps the link (Components::SceneLostParent). A fault in the file of a subscene or a prefab
    // is one row for each section that places it: the subscene has no objects, and the instance has its root alone
    // (Components::SceneLostPrefab). Other structural errors in the scene file still fail the load: a dangling entity
    // or resource reference is a claim about the document, not a value a component can decline.
    struct Skip
    {
        std::string entityId;       // instantiated scene entity id (include/prefab prefix applied)
        std::string component;      // authored component name
        std::string field;          // authored property key; empty when the whole component failed
        std::string message;        // the schema's error, or the fix for a field the component does not have
        std::filesystem::path file; // file the line came from (an include, for included entities)
        int line = 0;               // 0 when unknown

        // The authored text was kept in the world's preserved-field side table AT LOAD TIME, so a save
        // re-emits it verbatim rather than writing the default the field fell back to. False means that
        // the world does not have the text. GetSaveEffect says what a save does with the line.
        //
        // A load-time answer, and the override can retire afterwards — see SkipIsOutstanding, which is
        // what any surface reporting on a save's behaviour must ask instead.
        bool preserved = false;

        // The entity the row describes, so SkipIsOutstanding can ask the live world about it without
        // resolving `entityId` back through the scene tags; the instance root for an OrphanedOverride or an
        // UnderRemovedEntity row, the subscene or the instance root for a LostFile row. Null when the row describes no
        // entity.
        ECS::EntityHandle entityHandle{};

        // The registered type of `component` on a field row, so SkipIsOutstanding can ask whether the
        // entity still carries it. 0 on a row that names no field, no registered component, or a component
        // that the load did not add.
        ECS::ComponentTypeId componentType = 0;

        SkipKind kind = SkipKind::Unapplied;
        // The address under the instance root that an OrphanedOverride or an UnderRemovedEntity row names
        // (entity ids joined by '.'); else empty.
        std::string address;

        // The line is in the file of a subscene, which a save of the scene does not write.
        bool isInSubscene = false;

        SaveEffect GetSaveEffect() const;
    };

    std::vector<Skip> skips;

    bool IsDegraded() const { return !skips.empty(); }

    std::size_t CountOf(SaveEffect effect) const;

    // The rows that a save of the scene loses. A scene without one saves without loss.
    //
    // On the outstanding view (see SkipIsOutstanding), this is what a save drops now: a row whose
    // entity or component is gone does not count.
    std::size_t DroppedCount() const { return CountOf(SaveEffect::Removes); }

    // One sentence that says what a save of the scene does with the rows, with the number of each kind. Empty without rows.
    std::string DescribeSave() const;
};

// Whether this skip still describes text a save has to answer for, asked of the live world on each
// call. A never-preserved row stands while its entity (and, on a field row, its component) is alive,
// or until a save when it names no entity. A preserved row stands while the world holds its override.
// An UnderRemovedEntity row never stands: the instance removes the child, and a save drops the line. A LostFile
// row stands while the world holds the subscene or the root of the instance, and a LostParent row while a save writes
// the parent of the file.
bool SkipIsOutstanding(const ECS::World& world, const SceneDegradation::Skip& skip);

// What to tell a person about `field` when it is a kept link: the id of an object that was not there at the load, in the
// scene, in a subscene or in an instance whose prefab did not load. Says why the link is empty, what the next save does
// and the fix. Empty for each other kept line.
std::string DescribeKeptLink(const ECS::World& world, const ECS::PreservedField& field);

// Whether a write has changed the field of `line`, a kept line of `entity` with a value that the load could not read. A
// save then writes the value and not the text. Not for a line that waits for its field.
bool IsKeptValueReplaced(const ECS::World& world, ECS::EntityHandle entity, const ECS::PreservedField& line);

// What to tell a person about an `entity` that is switched off, because the object of a subscene, or the part of a
// prefab instance, that is its parent in the scene file was not there at the load: the parent that a save keeps, and
// what to do. Empty for each other entity, also for one that a person or the game took since then.
std::string DescribeLostParent(const ECS::World& world, ECS::EntityHandle entity);

// What to tell a person about an `entity` that is the root of an instance whose prefab did not load
// (Components::SceneLostPrefab): what a save does, what to do, and the cause. Empty for each other entity.
std::string DescribeLostPrefab(const ECS::World& world, ECS::EntityHandle entity);

// The name under which ECS::UnresolvedComponentStore keeps the lines of the section of such a root. It is no component.
inline constexpr std::string_view kLostPrefabLines = "[prefab]";

// How many of a census's skips are still outstanding against `world`, all or those of one `effect`. See
// SkipIsOutstanding.
std::size_t OutstandingSkipCount(const ECS::World& world, const SceneDegradation& census,
                                 std::optional<SceneDegradation::SaveEffect> effect = {});

// Applies `lines`, the name and the value of fields as a file has them, to the component `component` of `entity` as a
// load of the open scene does: an entity id names the object that has it in the next save, and a link whose id names no
// object keeps its text for a save. False, with the reason, when the component does not take a line; `outUnknownFields`
// gets the names that it has no field for. Main thread.
bool ApplySceneLines(ECS::World& world, ECS::EntityHandle entity, const ISceneComponentSchema& schema,
                     std::string_view component, std::span<const std::pair<std::string, std::string>> lines,
                     std::vector<std::string>& outUnknownFields, std::string& outError);

// Optional editor snapshot stored under [hierarchy_ui] in .scene files (foldout expansion + selection by SceneEntityTag).
struct SceneHierarchyUi
{
    std::vector<std::string> expandedSceneEntityTags;
    std::vector<std::string> selectionSceneEntityTagsOrdered;
};

// Editor scene-view camera pose persisted under [editor_camera] in .scene files. The position is written
// as pos_x, pos_y and pos_z, each the shortest decimal that reads back to the same double.
struct SceneEditorCamera
{
    Mathematics::WorldPosition Position;
    float YawDeg = 0.0f;
    float PitchDeg = 0.0f;
    float Distance = 0.0f;
    bool Is2D = false;
};

// The phase split of one read and its instantiate, in milliseconds. ReadSceneDocument fills the read's
// phases, InstantiateSceneDocument ClearMs and InstantiateMs, ReadSceneInto all of them. A phase that did
// not run (an early failure, or Clear when ClearWorldFirst is false) stays 0.
struct SceneReadTimings
{
    double ReadMs = 0.0;
    double ParseMs = 0.0;     // tokenise + include expansion
    double ValidateMs = 0.0;
    double SourcesMs = 0.0;   // read, parse and validate each prefab and subscene source
    double ClearMs = 0.0;     // BeforeClear and World::Clear, only when ClearWorldFirst
    double InstantiateMs = 0.0; // the prefab builds and the entity count before the clear, and the placement
};

// How ReadSceneDocument finds files. The document keeps a copy: InstantiateSceneDocument resolves asset
// references through the same resolver, so the resolver must outlive the document's instantiate.
struct SceneReadOptions
{
    // Optional resolver for GUID/path/asset-root integration.
    // If null, SceneIO falls back to best-effort lexical GUID derivation and extension-based typing, and with no
    // AssetRootOverride it looks for a prefab beside the scene file. A game loads its saves through SceneLoader.
    // Its source roots (GetSourceRoots) bound where an [include] may lead; with no resolver, every include is followed.
    ISceneAssetResolver* AssetResolver = nullptr;

    // Optional override for the project's asset root. If empty and AssetResolver is provided,
    // SceneIO uses AssetResolver->GetAssetRoot(). If both are empty, SceneIO falls back to paths
    // relative to the scene file's directory.
    std::filesystem::path AssetRootOverride;

    // The project directory. A file the loader names in an error message is spelled relative to it
    // ("Assets/props/crate.prefab"), the way the user finds it; empty, or a file outside it, the
    // message spells the path absolute. An [include] error names such a file relative to its asset source root, else
    // by its file name.
    std::filesystem::path ProjectRoot;

    // The scene that the file is a copy of, when it is one, such as the autosave backup of a scene
    // (SceneWriteOptions::backupOf). The path of an [include] in the file is then relative to that scene.
    std::filesystem::path CopyOf;
};

// How InstantiateSceneDocument puts a document into a world.
struct SceneInstantiateOptions
{
    // True: clear the world, then place the scene in it. A scene with more entities than a world holds is refused
    // before the clear. False: keep the world's entities; the scene's entity ids get a unique "import_N." prefix so
    // they cannot collide with them. The scene's roots stand behind the roots of the world, and a root of the world
    // that has no place in the Hierarchy gets one.
    bool ClearWorldFirst = true;

    // Runs directly before the clear, while the world holds the outgoing scene: the caller releases here what
    // belongs to that scene. It does not run for a refused scene, or when ClearWorldFirst is false.
    std::function<void()> BeforeClear;

    // Optional embed executor/materializer. If provided, embed references (#id where id is from [embed])
    // can be materialized into real loadable assets (e.g., embedded materials).
    ISceneEmbedMaterializer* EmbedMaterializer = nullptr;
};

struct KeptSceneLines;

struct SceneWriteOptions
{
    // If true, an entity without a SceneEntityTag, or with one that another entity has, gets a new id in the file. The
    // world gets the ids of the file too, except from a save with writeSimulationTick or backupOf. After one of
    // those, the next save of the world gives each entity the same id again.
    bool ensureSceneEntityTags = true;

    // If true, the file is a prefab file: it starts with the [prefab version=1] header. The world
    // must hold one root entity, with the id "root", and every other id must be a valid prefab id.
    bool writePrefabHeader = false;

    // If true, the [scene] header holds the world's simulation tick (simulation_tick=N), and a load
    // that clears the world restores it. A game save sets it, so the systems that count simulation
    // ticks continue after a load. An authored scene leaves it false. A prefab file ignores it.
    bool writeSimulationTick = false;

    // When not empty, the [scene] header holds backup_of="<value>": the file name of the scene that this
    // file is the autosave backup of. ReadSceneBackupOf reads it. A load ignores it. A prefab file ignores it.
    // The file keeps the [include] lines of the scene: read it with SceneReadOptions::CopyOf.
    std::string backupOf;

    // The comments, includes, resources, embeds and sections of an unknown type that the save writes again
    // (ReadKeptSceneLines). Null: those of the file at the target path. Without backupOf, an [include] line names the
    // same file from the folder of the target.
    const KeptSceneLines* keptLines = nullptr;

    // If true, each prefab instance is saved as a [prefab] section (with its [resource] line) that holds
    // what the instance changes in its prefab, rather than flattened into [entity] blocks. The save
    // reads each prefab's path from the asset database (assetResolver) and refuses an instance it cannot name. False
    // refuses an instance whose prefab did not load, because it has no parts to write.
    bool preservePrefabInstances = true;

    // If true, entities that were loaded from [subscene] sections and tagged in-world will be re-saved
    // back to [subscene] sections (with [resource] lines), rather than being flattened into [entity] blocks.
    bool preserveSubscenes = true;

    // Names the assets that the file refers to: their GUIDs, and their paths in the asset root. Null takes the asset
    // database of the engine, so the save of a game leaves it out. In a program with no engine, null keeps each
    // reference as it is and refuses a prefab instance.
    ISceneAssetResolver* assetResolver = nullptr;

    // Optional asset root override (used when resolving relative resource paths).
    std::filesystem::path assetRootOverride;

    // When non-null, appended as a trailing [hierarchy_ui] section (editor foldout/selection by SceneEntityTag).
    const SceneHierarchyUi* hierarchyUi = nullptr;

    // When non-null, appended as a trailing [editor_camera] section with the scene-view camera pose.
    const SceneEditorCamera* editorCamera = nullptr;
};

// The parsed files of one scene read. Private to the scene IO sources.
struct SceneDocumentFiles;

// One .scene file read with no world: the file with its includes expanded, and each distinct prefab and
// subscene source that it names (and that those sources name), each read, parsed and validated once, by
// the path that the read resolved. Copies share the files.
struct SceneDocument
{
    std::filesystem::path Path;
    std::shared_ptr<const SceneDocumentFiles> Files; // null when the read failed
    std::optional<SceneHierarchyUi> HierarchyUi;     // the [hierarchy_ui] section, when the file has one
    std::optional<SceneEditorCamera> EditorCamera;   // the [editor_camera] section, when the file has one
};

// What ReadSceneDocument returns. A set error means the read failed, and the document holds no files.
// It converts to true when no error is set.
struct SceneReadResult
{
    SceneDocument Document;
    std::optional<SceneIOError> Error;
    SceneReadTimings Timings; // ReadMs, ParseMs, ValidateMs and SourcesMs

    explicit operator bool() const { return !Error.has_value(); }
};

// What InstantiateSceneDocument and ReadSceneInto return. A set error means the call failed; its
// worldCleared says whether the world was cleared first. The degradation holds every line that did not
// apply. It converts to true when no error is set.
struct SceneInstantiateResult
{
    std::optional<SceneIOError> Error;
    SceneDegradation Degradation;
    SceneReadTimings Timings; // ClearMs and InstantiateMs; every phase from ReadSceneInto

    explicit operator bool() const { return !Error.has_value(); }
};

// Read a .scene file and each prefab and subscene source that it names, with no world. It can run on a worker thread
// when options.AssetResolver can. A prefab or a subscene with a fault, or one that places itself, does not stop the
// read: the instantiate reports it, and the scene has the root alone in its place.
SceneReadResult ReadSceneDocument(const std::filesystem::path& sceneFilePath, const SceneReadOptions& options = {});

// The fault of a prefab or a subscene that `document` names, itself or through another file. The scene loads without what
// that file has. Null when the read took each file.
const SceneIOError* FindLostFile(const SceneDocument& document);

// Put a document's entities into the world, on the main thread. It reads no file and resolves no source
// path again. A scene that does not fit leaves the world as it was. An object under one that is switched off has its
// DisabledInHierarchy when the call returns. When options.ClearWorldFirst is false, the scene's entity ids get a unique
// "import_N." prefix. A failed call leaves none of the scene's entities in the world.
SceneInstantiateResult InstantiateSceneDocument(ECS::World& world,
                                                const SceneDocument& document,
                                                const SceneInstantiateOptions& options = {});

// ReadSceneDocument and InstantiateSceneDocument in one call on the main thread, for tools and tests. A game loads a
// level or a save through SceneLoader, which finds the prefabs of the project. The error is in the result, not
// the log: the caller owns the outcome and logs it once, at the level the outcome deserves. The loader logs only Debug
// detail.
SceneInstantiateResult ReadSceneInto(ECS::World& world,
                                     const std::filesystem::path& sceneFilePath,
                                     const SceneReadOptions& readOptions = {},
                                     const SceneInstantiateOptions& instantiateOptions = {});

// Why a save that gets no memory writes no file, and the fix.
inline constexpr std::string_view kNoMemoryToSave =
    "there is not enough memory to save the file. Close other programs, then save again";

// Serialize the world to a human-readable .scene file (INI-like schema format). The error is in the
// result. A file whose ids or parents a load would refuse is not written: the error names the object and
// what to do, and the old file stays. Two moves are lost in a file that opens: a part that left its
// subscene, and a subscene under an object that is not a subscene without an offset. The save refuses them, but one
// with backupOf or writeSimulationTick writes the file without the move and logs a warning. The scene can have objects
// of its own under the objects of a subscene. One directly under a subscene with an offset stops each save. A save that
// gets no memory writes no file and says so in the error.
SceneIOResult WriteSceneFile(ECS::World& world,
                             const std::filesystem::path& sceneFilePath,
                             const SceneWriteOptions& options = {});

// True when a game saved the .scene file (SceneWriteOptions::writeSimulationTick): its [scene] header has a
// simulation_tick. False when the file cannot be read. Reads only up to the header.
bool IsSavedGame(const std::filesystem::path& sceneFilePath);

// The lines that the component schemas write for `entity` in a save of `world`: the hand-written schemas, then the
// reflection schema of each other component. The lines of the fields that another component drives
// (Scene/DrivenFields.h) are left out. Main thread.
std::vector<std::string> SerializeEntityLines(ECS::World& world, ECS::EntityHandle entity);

// The backup_of value of a .scene file's [scene] header (SceneWriteOptions::backupOf). Empty text when no file is
// there, or when the file does not start with a [scene] header or has no backup_of. nullopt when a file is there, or the
// system cannot tell, and it does not open or read now, for example while another program holds it. Reads only up to
// the header.
std::optional<std::string> ReadSceneBackupOf(const std::filesystem::path& sceneFilePath);

// The name in the [scene] header of a .scene file. A save writes the file name without its extension there. Empty when
// the file cannot be read, does not start with a [scene] header, or has no name. Reads only up to the header.
std::string ReadSceneHeaderName(const std::filesystem::path& sceneFilePath);

// The root of the subscene that `entity` came with, the innermost one of nested subscenes: the SceneEntityTag of
// `entity` starts with the tag of the root and a dot. A save writes the subscene as one [subscene] section, so a change
// of `entity` is not in the saved scene. None for an object of the scene's own.
ECS::EntityHandle FindSubsceneOf(ECS::World& world, ECS::EntityHandle entity);

// True when a save writes no component of `entity`: it came with a subscene (FindSubsceneOf), or it is the root of one,
// of which a [subscene] section holds only the file, the place, the parent and the switch. Ask for the object that
// changes and not for its parent: an object of the scene's own can be under an object of a subscene.
bool IsEntityOfSubscene(ECS::World& world, ECS::EntityHandle entity);

// Helpers for AssetReference encoding in .scene files.
// The path is optional and non-authoritative (debugging only).
struct SceneAssetRef
{
    AssetReference ref{};
    std::string debugPath;
};

// Resolve a resource id (from a `#id` reference) to an AssetReference during scene load.
// Returns false if the load context has no scene file bound.
bool TryResolveResourceIdToAssetReference(const SceneReadContext& ctx,
                                          std::string_view resourceId,
                                          AssetReference& outRef,
                                          std::string* outError = nullptr);

// Fetch an embed definition (type + properties) during scene load.
// Properties are returned as raw key/value strings (no further parsing).
bool TryGetEmbedDefinition(const SceneReadContext& ctx,
                           std::string_view embedId,
                           std::string& outType,
                           std::unordered_map<std::string, std::string>& outProperties,
                           std::string* outError = nullptr);

// Format an asset reference for save. Uses ctx.Resolver to heal stale data:
//   - guid present, resolver knows it: emit canonical project-relative path + guid
//   - path present only: look up guid via resolver and emit both
//   - both present, agree: emit as-is (relativized to assetRoot)
//   - both present, guid resolves to a different path: trust guid, emit canonical path
//   - guid only, unknown to the resolver: emit the path the load recorded for it in
//     ctx.Unresolved (see TryResolveAssetReference), so the reference keeps its authored path
//     until the asset returns
//   - guid of an [embed] section that the saved file holds or includes (ctx.EmbedIdByGuid): emit `#id`
//
// If ctx has no resolver, falls back to emitting [path="..." guid="..."]
// with the inputs as-given (path is NOT relativized in that case).
//
// Returns the formatted SceneValue string (e.g. `[path="Models/X.fbx" guid="<g>"]`).
// The caller embeds this verbatim in the line they push into outLines.
std::string FormatAssetReferenceForSave(const SceneWriteContext& ctx,
                                        const GUID& guid,
                                        std::string_view authoredPath);

// Resolve an SceneValue to an AssetReference during scene load. Handles both:
//   - SceneValueKind::String: legacy bare GUID — `"<guid>"`
//   - SceneValueKind::AssetRef: new path+guid form — `[path="..." guid="..."]`
//   - SceneValueKind::ResourceRef: forwards to TryResolveResourceIdToAssetReference
//
// Cross-project recovery: when the registry does not know the GUID and the asset at the
// path is there (the registry lists it, or the game's content or the disk has the file),
// the reference takes the GUID of that path (GetOrCreateAssetGuid). A path-only AssetRef
// always asks for the GUID of its path.
//
// A GUID that binds to neither a record nor a file loads as a degraded reference; it is recorded
// with its authored path on ctx.TargetWorld's UnresolvedComponentStore so a save writes it back.
//
// Returns false on parse error or when no fields can be resolved.
bool TryResolveAssetReference(const SceneReadContext& ctx,
                              const SceneValue& value,
                              AssetType expectedType,
                              AssetReference& outRef,
                              std::string* outError = nullptr);

// Format an EntityHandle field for save: the referenced entity's stable scene-id
// string (quoted), resolved via ctx.EntityTagById. Returns "" for an invalid handle
// or one whose target is not part of this save (the caller then omits the line).
std::string FormatEntityReferenceForSave(const SceneWriteContext& ctx, ECS::EntityHandle handle);

// The value of a field that holds one entity: FormatEntityReferenceForSave, and an empty link in quotes for an unset
// or dead one when ctx.WriteEveryField is set. The caller omits the line of an empty return.
std::string FormatEntityFieldForSave(const SceneWriteContext& ctx, ECS::EntityHandle handle);

// Resolve an EntityHandle field on load: parse the quoted scene-id string and look
// it up (prefixed by ctx.EntityIdPrefix) in ctx.EntityIdMap. Sets out to the live
// handle, or an invalid handle when the reference is empty/unknown (a dangling link
// never fails the load; an unknown id goes to ctx.UnknownEntityIds when it is set).
// Returns false only on malformed text.
bool TryResolveEntityReference(const SceneReadContext& ctx, std::string_view value, ECS::EntityHandle& out);

} // namespace GameEngine::Scene
