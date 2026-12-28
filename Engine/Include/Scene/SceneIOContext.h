#pragma once

#include "AssetCore/AssetRegistry.h" // AssetReference
#include "AssetCore/GUID.h"
#include "ECS/Entity.h" // ECS::EntityHandle, ECS::EntityHandleHash
#include "Scene/DrivenFields.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneEmbedMaterializer.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace GameEngine::Scene
{
class SavedAssetPathTexts;
struct ChildInFile;
struct ComponentBlockToRepeat;

// Per-scene-load state threaded through schema dispatch (ApplyProperty) and the
// SceneIO load helpers. Replaces the previous thread-local active-context
// pattern: schemas now receive ctx by const reference, so the helpers they
// call (TryResolveResourceIdToAssetReference, TryGetEmbedDefinition,
// TryResolveAssetReference) have no hidden TLS coupling.
struct SceneReadContext
{
    const std::filesystem::path* SceneFile = nullptr;
    std::filesystem::path AssetRoot;
    ISceneAssetResolver* Resolver = nullptr;             // not owned
    ISceneEmbedMaterializer* EmbedMaterializer = nullptr; // not owned

    // Per-load tables — populated at load start, consumed by ResolveResourceId helper.
    std::unordered_map<std::string, std::filesystem::path> ResourceAbsPathById;
    std::unordered_map<std::string, std::string> ResourceGuidById;

    struct EmbedDef
    {
        std::string Type;
        // Persisted embed identity (`guid=` on the [embed] header). Empty for files
        // authored before the attribute existed; those fall back to deriving the
        // identity from the containing scene's GUID.
        std::string Guid;
        std::unordered_map<std::string, std::string> Properties;
    };
    std::unordered_map<std::string, EmbedDef> EmbedsById;

    // Per-load embed cache (embedGuid -> resolved AssetReference). mutable so
    // const helpers can update the cache while keeping ctx const-by-ref.
    mutable std::unordered_map<GUID, AssetReference> EmbedCache;
    // The embeds whose materialization runs now. An id that names one of them is refused, so an embed
    // that reaches itself through its own lines cannot recurse. mutable as EmbedCache is.
    mutable FlatSet<GUID> EmbedsInMaterialization;

    // EntityIdMap maps an entity id to its entity in the scope of the lines that apply: a scene's
    // entities, the members of its placed prefab instances and the objects of its subscenes, a prefab
    // file's own ids, or the ids a kept component's load resolved. EntityIdPrefix namespaces the ids of
    // subscenes and additive loads.
    const std::unordered_map<std::string, ECS::EntityHandle>* EntityIdMap = nullptr;
    std::string EntityIdPrefix;

    // The world being loaded into, where TryResolveAssetReference records a reference whose GUID
    // names no asset, with its authored path (UnresolvedComponentStore), so a save writes the path
    // back. Null for an apply that writes no scene text: such a reference keeps its GUID alone.
    ECS::World* TargetWorld = nullptr; // not owned

    // Where a schema puts an authored property name that its component has no field for
    // (ReportUnknownField). The scene loader points it at a list for one component block, then records
    // each name in the load report with its file and line; the editor's version-control revert points
    // it at a list and logs each name. Null elsewhere, and the schema refuses the name. mutable so the
    // caller can point it while schemas receive ctx by const reference.
    mutable std::vector<std::string>* UnknownFields = nullptr;

    // Where TryResolveEntityReference puts an entity id that EntityIdMap does not hold. The scene loader
    // points it at a list for one component block and records each id in the load report. Null
    // elsewhere, and such an id reads back as an invalid handle. mutable as UnknownFields is.
    mutable std::vector<std::string>* UnknownEntityIds = nullptr;

    // Where the scene loader puts each component block that names an unknown entity, while the subscenes of the scene
    // are not placed yet: it applies the block again when they are. Null elsewhere.
    std::vector<ComponentBlockToRepeat>* BlocksToRepeat = nullptr; // not owned

    // Where the scene loader puts each entity and each prefab instance whose parent is an object of a subscene, for the
    // same reason. Null elsewhere.
    std::vector<ChildInFile>* ChildrenToLink = nullptr; // not owned

    // Where an asset reference puts the path that it names when no asset is there. The build of a prefab points it at
    // its log, so the prefab is built again when the file arrives. Null elsewhere.
    std::vector<std::filesystem::path>* MissingAssetFiles = nullptr; // not owned

    // True while a scene's own lines apply for the first time: each reference that is found by its path is one place
    // of ReferenceFoundByPath::Places.
    bool CountsPlaces = false;

    // True for the lines of a copy of a scene (SceneReadOptions::CopyOf), such as its autosave backup. A reference of
    // them that is found by its path counts for the open scene: no save writes the copy.
    bool IsCopyOfScene = false;
};

// Per-scene-save state threaded through schema dispatch (Serialize) and
// FormatAssetReferenceForSave. Mirrors SceneReadContext on the save side.
struct SceneWriteContext
{
    /// A context for a save or a line collection of `world`. It holds the driven fields of `world`
    /// (Scene/DrivenFields.h), so the scene writer leaves their lines out. Main thread.
    static SceneWriteContext ForWorld(ECS::World& world);
    /// A context for a read of lines that is not a save, for example a presence probe: it holds no driven field.
    static SceneWriteContext WithoutWorld();

    const std::filesystem::path* SceneFile = nullptr;
    std::filesystem::path AssetRoot;
    ISceneAssetResolver* Resolver = nullptr; // not owned
    // The asset path texts of the save that this context belongs to, made for AssetRoot: the save resolves each
    // different asset path on disk once. Null for a context of no save, which resolves a path at each use.
    SavedAssetPathTexts* AssetPathTexts = nullptr; // not owned

    // The id of each [embed] section that the saved file holds or includes, by the identity of its asset.
    // FormatAssetReferenceForSave writes a reference to one as `#id`: a load builds the asset for that form alone. Null
    // outside a save of a scene or prefab file.
    const FlatMap<GUID, std::string>* EmbedIdByGuid = nullptr; // not owned

    // Maps a live entity handle -> its saved entity-id string (tag or "e_<index>"), so an
    // EntityHandle field serializes a stable reference instead of a runtime id.
    const FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>* EntityTagById = nullptr;

    // The place in the file of each entity that gets a place line, also of one that has no HierarchyOrder. The order of
    // the sections tells the place of every other one. Null writes the place that the world holds: for lines that are
    // compared and go to no file.
    const FastHashMap<ECS::EntityHandle, std::int32_t, ECS::EntityHandleHash>* PlacesToWrite = nullptr; // not owned

    // The saved world's unresolved scene data, if it has any: FormatAssetReferenceForSave reads the
    // authored path of a reference whose GUID still names no asset from it.
    const ECS::UnresolvedComponentStore* Unresolved = nullptr; // not owned

    // Write a line for every field a schema can write, a field at its empty state included: a null
    // asset reference as its clear form `0`, an unset or dead entity reference as `""`, an empty string as
    // `""`, every struct-array element, the switch of a component that is on. A plain save leaves those
    // lines out, because a load starts from the same state; the prefab override writer sets it for the
    // two texts it compares, so a field an instance clears differs from the prefab's line and is saved.
    bool WriteEveryField = false;

    // True for a comparison of two generations of a prefab: a missing asset is written with the identity that the component
    // holds, also when a file is at its path now. A save gives it the identity of that file, so the two would look equal.
    bool KeepMissingIdentity = false;

    // True for a game save (SceneWriteOptions::writeSimulationTick on a scene file): a schema writes the run state that
    // only a game save keeps. False for an authored scene, a prefab and every other save.
    bool IsGameSave = false;

    // Write an entity reference as the handle itself, not as the id of a save. For a text that is compared with
    // another text of the same world and goes to no file.
    bool WriteReferencesAsHandles = false;

    // True in a save: EntityTagById has each entity that the file gets, so a link to any other entity is dead.
    bool HasTagOfEachEntity = false;

    // The driven fields of the world the context was made for (ForWorld); empty for WithoutWorld. A copy of the
    // context that collects the lines of another world removes nothing there: the list holds its world's id.
    DrivenFieldList DrivenFields;

    // Where the scene writer puts each driven line that it leaves out. A save points it at the list of its result;
    // null elsewhere. mutable as SceneReadContext::UnknownFields is.
    mutable std::vector<DrivenLineLeftOut>* LinesLeftOut = nullptr;

    // In a debug build, the token of the component whose template lines a prefab save stores for all instances; empty
    // elsewhere. FormatEntityReferenceForSave asserts while it is set, because stored lines must name no entity.
    std::string_view StoredTemplateLinesOf;

  private:
    SceneWriteContext() = default;
};

} // namespace GameEngine::Scene
