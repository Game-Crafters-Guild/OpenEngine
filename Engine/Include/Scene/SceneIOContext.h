#pragma once

#include "AssetCore/AssetRegistry.h" // AssetReference
#include "AssetCore/GUID.h"
#include "ECS/Entity.h" // ECS::EntityHandle, ECS::EntityHandleHash
#include "Scene/DrivenFields.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneEmbedMaterializer.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace GameEngine::Scene
{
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
    // entities and the members of its placed prefab instances, a prefab file's own ids, or the ids a
    // kept component's load resolved. EntityIdPrefix namespaces the ids of subscenes and additive loads.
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

    // Maps a live entity handle -> its saved entity-id string (tag or "e_<index>"), so an
    // EntityHandle field serializes a stable reference instead of a runtime id.
    const FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>* EntityTagById = nullptr;

    // The saved world's unresolved scene data, if it has any: FormatAssetReferenceForSave reads the
    // authored path of a reference whose GUID still names no asset from it.
    const ECS::UnresolvedComponentStore* Unresolved = nullptr; // not owned

    // Write a line for every field a schema can write, a field at its empty state included: a null
    // asset reference as its clear form `0`, an unset entity reference as `""`, an empty string as
    // `""`, every struct-array element. A plain save leaves those lines out, because a load starts
    // from the same state; the prefab override writer sets it for the two texts it compares, so a
    // field an instance clears differs from the prefab's line and is saved.
    bool WriteEveryField = false;

    // True for a game save (SceneWriteOptions::writeSimulationTick on a scene file): a schema writes the run state that
    // only a game save keeps. False for an authored scene, a prefab and every other save.
    bool IsGameSave = false;

    // The driven fields of the world the context was made for (ForWorld); empty for WithoutWorld. A copy of the
    // context that collects the lines of another world removes nothing there: the list holds its world's id.
    DrivenFieldList DrivenFields;

    // Where the scene writer puts each driven line that it leaves out. A save points it at the list of its result;
    // null elsewhere. mutable as SceneReadContext::UnknownFields is.
    mutable std::vector<DrivenLineLeftOut>* LinesLeftOut = nullptr;

  private:
    SceneWriteContext() = default;
};

} // namespace GameEngine::Scene
