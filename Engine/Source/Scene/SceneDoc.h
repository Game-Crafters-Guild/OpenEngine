#pragma once

// The scene file's document model and the steps of the scene loader and saver (SceneIO.cpp) that the
// prefab placement (PrefabPlacement.cpp) and the prefab override writer (PrefabOverrideWriter.cpp)
// share. Private to the scene IO sources.

#include "Components/SceneEntityTag.h"
#include "ECS/Entity.h"
#include "Mathematics/Vector3.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Types/FlatMap.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <cstddef>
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

// The characters an entity id never holds: '.' joins ids in a scene identity and in an address,
// '/' separates an address from its component line, and '~' separates the hash from the local id
// in a long scene identity.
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
    };
    std::vector<PrefabInstanceSection> prefabInstances;

    struct Subscene
    {
        std::string id;
        std::string sourceResourceId;
        Mathematics::Vector3 offset;
        bool hasOffset = false;
        bool enabled = true;
        int headerLine = 0;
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
// Merges into `doc` the [resource] and [embed] sections of the files that `file` includes, at any depth, each
// file once. False, with the error, its file and its line, when an include fails or names a file outside the
// asset source roots of the resolver of `options` (ISceneAssetResolver::GetSourceRoots).
bool ExpandDocumentIncludes(const std::filesystem::path& file, const SceneReadOptions& options, SceneDoc& doc,
                            std::string* outError, std::filesystem::path* outErrorFile, int* outErrorLine);
// Refuses a whole component block of a file from its lines alone, before a load changes a world. False fails the
// read: `*outError` states the fix, `*outFailedIndex` (when non-null) gets the index of the refused line.
using SceneBlockCheck = bool (*)(std::span<const std::pair<std::string_view, std::string_view>> properties,
                                 std::string* outError, std::size_t* outFailedIndex);
// The block check of a built-in component, or null. A plain function: safe on a job worker, with no lock.
SceneBlockCheck FindBuiltInBlockCheck(std::string_view componentName);
bool ReadTextFile(const std::filesystem::path& p, std::string& out);
// Writes `text` to a temporary file beside `p`, then puts it in place of `p`.
bool WriteTextFileAtomic(const std::filesystem::path& p, const std::string& text);

// Scene identities and addresses.
// The id of a prefab file's root, the entity an instance's root is.
inline constexpr std::string_view kPrefabRootId = "root";

// The longest scene identity a SceneEntityTag holds.
inline constexpr std::size_t kMaxSceneTagLength = sizeof(Components::SceneEntityTag::value) - 1;

// A long scene identity is 16 hex digits of its path's hash and '~' before the local id.
inline constexpr std::size_t kHashedSceneTagHeadLength = 17;

// The longest id in a prefab file: a hashed scene identity keeps it whole.
inline constexpr std::size_t kMaxPrefabIdLength = kMaxSceneTagLength - kHashedSceneTagHeadLength;

Components::SceneEntityTag MakeTag(const std::string& s);
std::string SlugifyDisplayNameForSceneEntityId(std::string_view raw);
std::string AllocateUniqueSceneEntityId(const std::string& preferred,
                                        FastHashSet<std::string, StringHash, std::equal_to<>>& used);
// The scene id of an entity that has no tag: "e_" and the decimal index of `entity`, for example e_5123. The index
// is unique among the live entities of one save.
std::string SceneEntityFallbackId(ECS::EntityHandle entity);
std::string JoinPath(std::string_view head, std::string_view id);
std::string_view LastIdOf(std::string_view pathOrTag);
std::string SceneTagForPath(std::string_view path);
bool IsMemberTag(std::string_view tag);
std::string Addressed(std::string_view address, std::string_view text);
// The label of `entity` in a message: its Name, else "entity" and its text index:version.
std::string DescribeEntity(const ECS::World& world, ECS::EntityHandle entity);

// Loading a document's entities.
SceneReadContext MakeDocumentLoadContext(ECS::World& world, const std::filesystem::path& file, const SceneDoc& doc,
                                         const SceneLoadOptions& options);
std::filesystem::path ResolveResourcePath(const SceneReadContext& ctx, const std::filesystem::path& ownerFile,
                                          const SceneDoc::Resource& r);
void ReportUnreadableResource(std::string_view kind, const SceneDoc::Resource& r,
                              const std::filesystem::path& resolvedPath, const std::filesystem::path& projectRoot,
                              const std::filesystem::path& ownerFile, int instanceLine, std::string* outError,
                              std::filesystem::path* outErrorFile, int* outErrorLine);
// The refusal of a [prefab] section whose source is a scene file.
std::string NotAPrefabMessage(const SceneDoc::PrefabInstanceSection& section);
// The refusal of a [prefab] section that places `closing`, a file on `chain` (the prefab files being
// placed, outermost first).
std::string PrefabCycleMessage(const std::vector<std::filesystem::path>& chain, const std::filesystem::path& closing,
                               const SceneDoc::PrefabInstanceSection& section);
void RecordUnreadLines(const SceneDoc::UnreadLines& unreadLines, const std::string& entityId,
                       const std::filesystem::path& ownerFile, ECS::EntityHandle h, std::size_t firstRow,
                       SceneDegradation* degradation);
void PreserveOrDropUnhandledComponent(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle h,
                                      const SceneDoc::ComponentProps& comp, const std::string& entityId,
                                      const std::filesystem::path& ownerFile);
void ApplyComponentBlock(ECS::World& world, const SceneReadContext& ctx, const ISceneComponentSchema& schema,
                         ECS::EntityHandle h, const SceneDoc::ComponentProps& authored, const std::string& entityId,
                         const std::filesystem::path& ownerFile, int headerLine, SceneDegradation* degradation);
// Keeps `line` on `entity` as a preserved field of its field, which the component has now: a save
// writes the line back until a write to the field. For an awaited line that the arrived field did not take.
void KeepUnappliedLine(ECS::World& world, ECS::EntityHandle entity, ECS::PreservedField line);
void ApplyFallbackName(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle h,
                       std::string_view fallbackName, const std::string& entityId);
void ApplyEntityComponents(ECS::World& world, const SceneReadContext& ctx, const std::filesystem::path& ownerFile,
                           ECS::EntityHandle h, const SceneDoc::Entity& e, const std::string& entityId,
                           std::string_view fallbackName, SceneDegradation* degradation);

// Saving: the authored text of fields the load could not read, and a prefab instance's source path.
void ApplyPreservedFieldOverrides(ECS::World& world, ECS::EntityHandle entity, std::vector<std::string>& lines);
bool ResolvePrefabSourceForSave(const SceneWriteContext& ctx, const GUID& source, std::string& outPath);

// Removes each line of `entity` that the driven field list of `context` names, when `world` is the world of that list,
// and appends it to context.LinesLeftOut when that is set. Keys compare without case; a key that the component's
// schema does not write is an error in the log, once in a process. Defined in DrivenFields.cpp.
void RemoveDrivenLines(const SceneWriteContext& context, const ECS::World& world, ECS::EntityHandle entity,
                       std::vector<std::string>& lines);

} // namespace GameEngine::Scene
