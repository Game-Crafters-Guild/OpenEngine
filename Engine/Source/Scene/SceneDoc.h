#pragma once

// The scene file's document model and the steps of the scene loader and saver (SceneIO.cpp) that the
// prefab placement (PrefabPlacement.cpp) and the prefab override writer (PrefabOverrideWriter.cpp)
// share. Private to the scene IO sources.

#include "Components/SceneEntityTag.h"
#include "ECS/Entity.h"
#include "Mathematics/Vector3.h"
#include "Scene/KeptSceneLines.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Types/FlatMap.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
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
class World;
struct PreservedField;
}

namespace GameEngine::Scene
{

class ISceneComponentSchema;

// The characters an entity id never holds: '.' joins ids in a scene identity and in an address, '/' separates an address
// from its component line, and '~' is kept for marks of the file format.
inline constexpr std::string_view kIdSeparators = "./~";

struct SceneDoc
{
    bool isPrefab = false;
    std::string name;
    int version = 0;
    // The simulation_tick header attribute: the world's simulation tick when the scene was saved.
    std::optional<uint64> simulationTick;

    struct PropValue
    {
        std::string value;
        int line = 0;
        // Authored spelling of the property key (keys are lowercased for schema
        // matching); empty means "same as the lowered key". The load report and
        // the unknown-component preservation path echo this back.
        std::string originalKey;
    };

    // Insertion-ordered flat storage of a component's properties. Replaces a nested
    // unordered_map; the parse path only ever appends and the load/save/validate paths
    // only ever range-iterate, so a vector keeps file order deterministic and avoids the
    // per-entity, per-component map allocations.
    // components: [ { "transform", [ {"position", {"(1, 2, 3)", line}}, ... ] }, ... ]
    struct ComponentProps
    {
        std::string name;
        // Authored spelling of the component name (see PropValue::originalKey).
        std::string originalName;
        std::vector<std::pair<std::string, PropValue>> props;
    };
    using ComponentProperties = std::vector<ComponentProps>;

    struct Include
    {
        std::filesystem::path path;
        int line = 0;
    };
    std::vector<Include> includes;
    // Every file that the include expansion merged into this document, at any depth.
    std::vector<std::filesystem::path> includedFiles;

    struct Embed
    {
        std::string id;
        std::string type;
        std::string guid; // optional; absent in files authored before embed identity was persisted
        std::unordered_map<std::string, PropValue> properties;
        int headerLine = 0;
    };
    FastHashMap<std::string, Embed, StringHash, std::equal_to<>> embeds;

    struct Resource
    {
        std::string id;
        std::string path;
        std::string guid; // optional
        int headerLine = 0;
    };
    FastHashMap<std::string, Resource, StringHash, std::equal_to<>> resources;

    // A body line that is not "Component.field = value" ({line, text}): no '=', no dot, or an empty
    // component or field name. The load reports each one.
    using UnreadLines = std::vector<std::pair<int, std::string>>;

    struct Entity
    {
        std::string id;
        std::optional<std::string> parent;
        ComponentProperties components;
        UnreadLines unreadLines;
        int headerLine = 0;
    };
    std::vector<Entity> entities; // in file order

    // One [prefab] section: an instance of the prefab its source names, with its override lines. An
    // override line names an entity of the instance by its address, the local ids from the
    // instance's root down to it joined by '.'; the empty address is the root.
    struct PrefabInstanceSection
    {
        std::string id;
        std::optional<std::string> parent;
        std::string sourceResourceId;

        // "address/Component.field = value": the changed fields of one entity, in file order.
        struct AddressedFields
        {
            std::string address;
            ComponentProperties components;
        };
        std::vector<AddressedFields> changedFields;

        // "+address/Component" and "-address/Component".
        struct AddressedComponent
        {
            std::string address;
            std::string name; // lowercased, for schema lookup
            std::string authoredName;
            int line = 0;
        };
        std::vector<AddressedComponent> addedComponents;
        std::vector<AddressedComponent> removedComponents;

        // "-entity address": the entity at the address and everything under it.
        struct RemovedEntity
        {
            std::string address;
            int line = 0;
        };
        std::vector<RemovedEntity> removedEntities;

        UnreadLines unreadLines;
        int headerLine = 0;
        // Why the prefab, or a prefab in it, did not read. The load of a scene then places the root alone
        // (LostPrefab.h).
        std::optional<SceneIOError> readError;
    };
    std::vector<PrefabInstanceSection> prefabInstances;

    struct Subscene
    {
        std::string id;
        std::string sourceResourceId;
        std::optional<std::string> parent; // another subscene of the file, or a subscene in one
        Mathematics::Vector3 offset;
        bool hasOffset = false;
        bool enabled = true;
        std::optional<std::int32_t> place; // among its siblings; none puts it behind them
        int headerLine = 0;
        // Why the file of the subscene did not read. The load then places the subscene without objects.
        std::optional<SceneIOError> readError;
    };
    std::vector<Subscene> subscenes;

    bool hasHierarchyUi = false;
    SceneHierarchyUi hierarchyUi;

    bool hasEditorCamera = false;
    SceneEditorCamera editorCamera;

    // Each resource's absolute path by resource id, resolved once when ReadSceneDocument read this file.
    // Empty outside a document: a placement then resolves each path itself.
    FlatMap<std::string, std::filesystem::path> resolvedResourcePaths;
};

// The files of one scene read: the scene with its includes expanded, and each prefab and subscene
// source by absolute, normal path. The instantiate finds each source by that path, and resolves asset
// references with ReadOptions.
struct SceneDocumentFiles
{
    SceneReadOptions ReadOptions;
    SceneDoc Scene;
    FlatMap<std::string, std::shared_ptr<const SceneDoc>> Sources;
};

// What a placement resolves with: the read's resolver and roots, and the embed materializer.
struct SceneLoadOptions
{
    SceneReadOptions Read;
    ISceneEmbedMaterializer* EmbedMaterializer = nullptr;
};

struct Instantiated
{
    std::vector<ECS::EntityHandle> created;
    std::size_t partsBegin = 0; // `created` from here to partsEnd: the parts of the prefab instances of the file itself
    std::size_t partsEnd = 0;
    std::unordered_map<std::string, ECS::EntityHandle> idToEntity;
};

// Where a load or a template placement that stops records why: the message, the file and the line.
struct LoadFailure
{
    std::string* message = nullptr;
    std::filesystem::path* file = nullptr;
    int* line = nullptr;

    bool Fail(const std::filesystem::path& inFile, int atLine, std::string text) const
    {
        if (message)
            *message = std::move(text);
        if (file)
            *file = inFile;
        if (line)
            *line = atLine;
        return false;
    }
};

// The document: parsing and checking a scene or prefab file's text.
bool ParseDocument(const std::filesystem::path& filePath, const std::string& text, SceneDoc& out,
                   std::string* outError, int* outErrorLine = nullptr);
bool ValidateDocument(const SceneDoc& doc, std::string* outError, int* outErrorLine = nullptr);
// Whether `resourceId` is of a [resource] or an [embed] of `doc`, which `#id` names.
bool HasResourceOrEmbedId(const SceneDoc& doc, std::string_view resourceId);
using InstanceIdSet = FastHashSet<std::string_view, StringHash, std::equal_to<>>;
// True when `parent` names an entity of one of the file's prefab instances or subscenes, whose ids are `instanceIds`:
// the id (its root), or the id, '.', and the address or the path of the entity in it ("crate2.lid"). The load resolves
// it once that one is placed.
bool NamesInstanceMember(const InstanceIdSet& instanceIds, std::string_view parent);
// Merges into `doc` the [resource] and [embed] sections of the files that `file` includes, at any depth, each
// file once. A merged embed has the identity that its own file gives it. False, with the error, its file and its line,
// when an include fails or names a file outside the asset source roots of the resolver of `options`
// (ISceneAssetResolver::GetSourceRoots).
bool ExpandDocumentIncludes(const std::filesystem::path& file, const SceneReadOptions& options, SceneDoc& doc,
                            std::string* outError, std::filesystem::path* outErrorFile, int* outErrorLine);
// Refuses a whole component block of a file from its lines alone, before a load changes a world. False fails the
// read: `*outError` states the fix, `*outFailedIndex` (when non-null) gets the index of the refused line.
using SceneBlockCheck = bool (*)(std::span<const std::pair<std::string_view, std::string_view>> properties,
                                 std::string* outError, std::size_t* outFailedIndex);
// The block check of a built-in component, or null. A plain function: safe on a job worker, with no lock.
SceneBlockCheck FindBuiltInBlockCheck(std::string_view componentName);
bool ReadTextFile(const std::filesystem::path& p, std::string& out);
// Writes `text` to a temporary file beside `p`, then puts it in place of `p`. On a failure, `reason` (when not null)
// gets the cause. An exception leaves the function only while `p` has its old text.
bool WriteTextFileAtomic(const std::filesystem::path& p, const std::string& text, std::string* reason = nullptr);
// What the text of MakeSceneFileText is for. A world keeps the ids that a File gives its entities, and not those of a
// Comparison.
enum class SceneTextUse : uint8
{
    File,
    Comparison
};
// The text that WriteSceneFile writes to `sceneFilePath`, with the lines of `kept`. `options.keptLines` is not read. On
// an error `outText` is not complete. An allocation that fails is an error with kNoMemoryToSave and not a
// std::bad_alloc.
SceneIOResult MakeSceneFileText(ECS::World& world, const std::filesystem::path& sceneFilePath,
                                const KeptSceneLines& kept, const SceneWriteOptions& options, SceneTextUse use,
                                std::string& outText);
// The path that the file `to` writes for the [include] line `line` of the file `from`: it is relative to the file that
// holds the line, so another folder has another path to the same file. Null where the line stays as it is, and for
// another line.
std::optional<std::string> MovedIncludePath(const std::filesystem::path& to, std::string_view line,
                                            const std::filesystem::path& from);
// True when an include walk takes both paths for one file, also in another letter case or through a link.
bool IsSameIncludeFile(const std::filesystem::path& first, const std::filesystem::path& second);
// The identity of an [embed] section without a `guid` attribute: derived from the GUID of the file that holds the
// section, so a rename of the file changes it. A load and the save that writes the attribute must get the same value.
GUID DeriveEmbedGuid(ISceneAssetResolver* resolver, const std::filesystem::path& sceneFile, std::string_view embedId);

// Scene identities and addresses.
// The id of a prefab file's root, the entity an instance's root is.
inline constexpr std::string_view kPrefabRootId = "root";

std::string SlugifyDisplayNameForSceneEntityId(std::string_view raw);
// A new id, added to `used`: `preferred` ("entity" when it is empty), with "_2", "_3" and so on at its end when it is
// taken.
std::string AllocateUniqueSceneEntityId(std::string_view preferred,
                                        FastHashSet<std::string, StringHash, std::equal_to<>>& used);
// The scene id of an entity that has no tag: "e_" and the decimal index of `entity`, for example e_5123. The index
// is unique among the live entities of one save.
std::string SceneEntityFallbackId(ECS::EntityHandle entity);
std::string JoinPath(std::string_view head, std::string_view id);
std::string_view LastIdOf(std::string_view pathOrTag);
bool IsAtOrUnder(std::string_view memberAddress, std::string_view address);
bool IsMemberTag(std::string_view tag);
std::string Addressed(std::string_view address, std::string_view text);
// The label of `entity` in a message: its Name, else "entity" and its text index:version.
std::string DescribeEntity(const ECS::World& world, ECS::EntityHandle entity);
// Why no file can hold `entity`, or nullopt: it has a component whose type went with a refused load of its native
// module, so no writer knows the fields. The text has no end: the caller adds what the user does after the repair.
std::optional<std::string> DescribeComponentOfRefusedModule(const ECS::World& world, ECS::EntityHandle entity);

// Whether a scene read adds the components marked "// @ge-editor-only" (ECS::ComponentFieldRegistry::
// IsComponentEditorOnly). True by default. Application::Initialize sets it from ApplicationConfig::EnableEditor,
// and Application::Shutdown sets it back to true.
void SetReadsEditorOnlyComponents(bool reads);
// True when scene reads keep editor-only components (SetReadsEditorOnlyComponents).
bool ReadsEditorOnlyComponents();
// True when this read skips the lines of `typeId`: a game read and an editor-only type. ApplyComponentBlock and the
// component removals of a prefab instance skip such a line and record nothing.
bool GameReadSkipsComponent(ECS::ComponentTypeId typeId);

// Loading a document's entities.
SceneReadContext MakeDocumentLoadContext(ECS::World& world, const std::filesystem::path& file, const SceneDoc& doc,
                                         const SceneLoadOptions& options);
std::filesystem::path ResolveResourcePath(const SceneReadContext& ctx, const std::filesystem::path& ownerFile,
                                          const SceneDoc::Resource& r);
void ReportUnreadableResource(std::string_view kind, const SceneDoc::Resource& r,
                              const std::filesystem::path& resolvedPath, const std::filesystem::path& projectRoot,
                              const std::filesystem::path& ownerFile, int instanceLine, std::string* outError,
                              std::filesystem::path* outErrorFile, int* outErrorLine);
// The text of `fault` with its place: the file, relative to `projectRoot` when it is inside, and the line.
std::string FaultText(const SceneIOError& fault, const std::filesystem::path& projectRoot);
// Records the row of a section whose file did not load: a subscene without objects, or an instance without parts.
// `effect` is what the scene has in its place, up to the cause. A save writes the section, at line `line` of
// `ownerFile`, from the entity `root` with the id `id`.
void ReportLostFile(std::string_view effect, const SceneIOError& fault, const std::string& id, ECS::EntityHandle root,
                    const std::filesystem::path& ownerFile, int line, const std::filesystem::path& projectRoot,
                    SceneDegradation* degradation);
// The refusal of a [prefab] section whose source is a scene file.
std::string NotAPrefabMessage(const SceneDoc::PrefabInstanceSection& section);
// The refusal of a [prefab] section that places `closing`, a file on `chain` (the prefab files being
// placed, outermost first).
std::string PrefabCycleMessage(const std::vector<std::filesystem::path>& chain, const std::filesystem::path& closing,
                               const SceneDoc::PrefabInstanceSection& section);
void RecordUnreadLines(const SceneDoc::UnreadLines& unreadLines, const std::string& entityId,
                       const std::filesystem::path& ownerFile, ECS::EntityHandle h, std::size_t firstRow,
                       SceneDegradation* degradation);
// Logs that the short name `name` of a kept component names none of the components that have it. `reason` is
// SceneSchemaRegistry::DescribeUnclearName, and `entityLabel` the first entity with such a block.
void ReportUnclearComponentName(std::string_view name, std::string_view reason, std::string_view entityLabel);
// True when the last ReportUnclearComponentName of `name` gave the same reason: an undo asks for the kept components
// again and again.
bool IsUnclearNameReported(std::string_view name, std::string_view reason);
void PreserveOrDropUnhandledComponent(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle h,
                                      const SceneDoc::ComponentProps& comp, const std::string& entityId,
                                      const std::filesystem::path& ownerFile);
// Whether `name` is the full name of a component in a file: "Combat::Health", or "::Health" in no namespace.
inline bool IsFullComponentName(std::string_view name)
{
    return name.find("::") != std::string_view::npos;
}
// Whether `block` is older than another block of its entity in `blocks`, for the component of `schema`, which its name
// means: a file has a full name only since the short one means two components. The older block must not apply.
bool IsOlderBlock(std::span<const SceneDoc::ComponentProps> blocks, const SceneDoc::ComponentProps& block,
                  const ISceneComponentSchema& schema);
// Adds a row to `degradation`, which can be null, for `block`, whose lines a load does not read (IsOlderBlock).
void RecordOlderBlock(SceneDegradation* degradation, const std::string& entityId, const SceneDoc::ComponentProps& block,
                      const ISceneComponentSchema& schema, const std::filesystem::path& ownerFile, int line,
                      ECS::EntityHandle entity);

// What the lines that an entity keeps under a name do for one of its components. A load, a reload, an Apply and a
// changed prefab all ask this, so that they agree.
enum class KeptLinesUse : std::uint8_t
{
    None,     // it keeps no lines under the name, or the name cannot mean the component (SceneSchemaRegistry::CanMean)
    Values,   // it does not have the component: the lines are its values as soon as something names it
    OutOfDate // it has the component: the live values stay, and the lines never change it
};
// The next five are defined in KeptComponentResolver.cpp.
KeptLinesUse UseOfKeptLines(const ECS::World& world, ECS::EntityHandle entity, std::string_view name,
                            ECS::ComponentTypeId typeId);
// Whether `entity` keeps lines that can be the values of the component `typeId` (KeptLinesUse::Values).
bool KeepsValuesOf(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId);
// Gives `to` the component of `schema` with the values that `from` keeps for it (KeptLinesUse::Values). Both are
// entities of `world`, and `from` keeps its lines. True when `to` has the component then.
bool ReadKeptComponentsAs(ECS::World& world, ECS::EntityHandle from, ECS::EntityHandle to,
                          const ISceneComponentSchema& schema, const SceneReadContext& loadContext);
// Turns the values that `entity` keeps for the component of `schema` (KeptLinesUse::Values) into that component, and
// logs each line that does not apply. False when `entity` has none, or cannot hold the component: the lines then stay
// kept.
bool TakeKeptComponentsAs(ECS::World& world, ECS::EntityHandle entity, const ISceneComponentSchema& schema,
                          const SceneReadContext& loadContext);
// Drops each kept component of `entity` whose name can mean the component `typeId`. False when there is none.
bool DiscardKeptComponentsOf(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId);
void ApplyComponentBlock(ECS::World& world, const SceneReadContext& ctx, const ISceneComponentSchema& schema,
                         ECS::EntityHandle h, const SceneDoc::ComponentProps& authored, const std::string& entityId,
                         const std::filesystem::path& ownerFile, int headerLine, SceneDegradation* degradation);
// Whether `field` is a kept link whose id named no object, neither in the scene nor in a subscene. The id has a meaning
// in the file that it came from alone.
[[nodiscard]] bool NamesNoObject(const ECS::PreservedField& field);
// Adds to `used` the id that each quoted text in a kept line of `world` starts with, so that no new object gets it: a
// link in the line would name that object at the next load.
void ReserveKeptIds(const ECS::World& world, FastHashSet<std::string, StringHash, std::equal_to<>>& used);
// Keeps `line` on `entity` as a preserved field of its field, which the component has now: a save
// writes the line back until a write to the field. For an awaited line that the arrived field did not take.
void KeepUnappliedLine(ECS::World& world, ECS::EntityHandle entity, ECS::PreservedField line);
// Keeps `field`, a line that awaits its field, in the world's preserved fields, in the place of a kept line of the same
// field.
void KeepAwaitedField(ECS::World& world, ECS::EntityHandle h, ECS::PreservedField field);
// Records in `namedEntities` the entity that the quoted `value`, or each item of a list, names in the load's scope
// (`ctx`), so that an apply after the load resolves the value as this load would. For an id of a subscene that has no
// such object it records the subscene, by the id of the subscene.
void RecordNamedEntity(const SceneReadContext& ctx, std::string_view value,
                       std::vector<std::pair<std::string, ECS::EntityHandle>>& namedEntities);
void ApplyFallbackName(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle h,
                       std::string_view fallbackName, const std::string& entityId);
void ApplyEntityComponents(ECS::World& world, const SceneReadContext& ctx, const std::filesystem::path& ownerFile,
                           ECS::EntityHandle h, const SceneDoc::Entity& e, const std::string& entityId,
                           std::string_view fallbackName, SceneDegradation* degradation);

// The text of the kept line `field` for the save of `context`. A link into a subscene follows the id that the save gives
// the subscene; nothing when the save writes no such subscene.
std::optional<std::string> KeptTextForSave(const ECS::World& world, const SceneWriteContext& context,
                                           const ECS::PreservedField& field);

// Saving: the authored text of fields the load could not read, and a prefab instance's source path. `context` says
// which ids the save gives, for a kept link into a subscene.
void ApplyPreservedFieldOverrides(const ECS::World& world, const SceneWriteContext& context, ECS::EntityHandle entity,
                                  std::vector<std::string>& lines);
// The id that the next document save of `world` writes for each of its entities. Changes nothing in the world.
FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> IdsOfNextSave(ECS::World& world);
bool ResolvePrefabSourceForSave(const SceneWriteContext& ctx, const GUID& source, std::string& outPath);

// Removes each line of `entity` that the driven field list of `context` names, when `world` is the world of that list,
// and appends it to context.LinesLeftOut when that is set. Keys compare without case; a key that the component's
// schema does not write is an error in the log, once in a process. Defined in DrivenFields.cpp.
void RemoveDrivenLines(const SceneWriteContext& context, const ECS::World& world, ECS::EntityHandle entity,
                       std::vector<std::string>& lines);

// True when the driven field list of `context` is for `world` and names a field of `entity`: RemoveDrivenLines can then
// change the lines of `entity`. Defined in DrivenFields.cpp.
bool HasDrivenLines(const SceneWriteContext& context, const ECS::World& world, ECS::EntityHandle entity);

} // namespace GameEngine::Scene
