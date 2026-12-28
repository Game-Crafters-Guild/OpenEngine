#pragma once

#include "Animation/RetargetAssetWatcher.h"
#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "Engine/Rendering/PairRetargetMaps.h"
#include "Types/Types.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine
{
class AssetManager;

namespace Animation
{
class AnimationClip;
class HumanoidRig;
class RetargetMap;
struct SkeletonData;
} // namespace Animation

namespace Engine::Renderer
{
class RetargetBindings;
struct HumanoidRetargetSystemTestAccess;

/// The asset side of the retarget of every character of one HumanoidRetargetSystem: the source of each clip, the map of
/// each pair of models, and the maps and rigs in memory. It hears the asset events of rigs, maps, profiles, models and
/// clips. The event callbacks only queue and set flags; every other call runs on the system's update thread.
class RetargetSourceResolver
{
public:
    /// The source of a clip that a character samples: the skeleton, and the animation model when the clip names one.
    struct ClipSource
    {
        uint32 SkeletonId = 0;
        ::GameEngine::GUID Model;
    };

    /// The asset events that the callbacks queued since the last drain.
    struct Reloads
    {
        std::vector<::GameEngine::GUID> Rigs;
        std::vector<::GameEngine::GUID> RigFiles;
        std::vector<::GameEngine::GUID> Maps;
        bool ProfileReloaded = false;
    };

    /// `pairMaps` is the table that the animation system of the same world uses. Never null.
    explicit RetargetSourceResolver(std::shared_ptr<PairRetargetMaps> pairMaps) : m_PairMaps(std::move(pairMaps)) {}
    ~RetargetSourceResolver();
    RetargetSourceResolver(const RetargetSourceResolver&) = delete;
    RetargetSourceResolver& operator=(const RetargetSourceResolver&) = delete;

    bool IsAttached() const { return m_Watcher.IsAttached(); }
    /// Reads assets from `assets` and subscribes to its asset events. Call it once `assets` is live.
    void AttachAssetEvents(AssetManager& assets);

    /// Forgets the model lookups and the pair maps when the mounts or a model, clip or map changed. Call it before the
    /// first character of an update; EndUpdate releases what the update resolved.
    void BeginUpdate();
    void EndUpdate();

    /// The source of `clip`: the skeleton of the animation model it names, or of the model file it is in, else
    /// `fallback`. A zero skeleton id means that the source is not ready yet or never will be; the second case is
    /// reported once per character through `bindings`.
    ClipSource ResolveClipSource(const std::shared_ptr<Animation::AnimationClip>& clip, const ClipSource& fallback,
                                 RetargetBindings& bindings, uint32 runtimeId);
    /// The animation model of a clip, as the last ResolveClipSource of this update found it.
    enum class ClipModelState : uint8
    {
        NoModel,  // the clip names no model: it plays on the source the character holds
        Ready,    // the model's skeleton is the clip's source
        Loading,    // the model still loads
        NoSkeleton, // the model loaded and has no skeleton
        Missing,    // the model is missing or is not a model
    };
    /// The state of the model of `clip`. Call it after ResolveClipSource for `clip` in the same update.
    ClipModelState GetClipModelState(const Animation::AnimationClip& clip) const;
    /// The map for clips of `sourceModel` on a character whose component names `componentMap`: that map when the clip
    /// names no model or names the map's source model, else the map of the pair (PairRetargetMaps::FindOrBuild) of the
    /// clip's model and the component map's target model. Null while the map cannot be chosen.
    ::GameEngine::GUID ChooseMap(const ::GameEngine::GUID& componentMap, const ::GameEngine::GUID& sourceModel,
                                 const Animation::SkeletonData& sourceSkeleton,
                                 const Animation::SkeletonData& targetSkeleton, RetargetBindings& bindings,
                                 uint32 runtimeId);
    /// The RetargetMap of `mapGuid`, kept until an event drops it. Null while it is not loaded. A holder of the
    /// handle keeps the map alive after the asset manager replaces it.
    std::shared_ptr<const Animation::RetargetMap> ResolveMap(const ::GameEngine::GUID& mapGuid);
    /// The rig that a model publishes under its derived GUID. On a miss it asks for the model's load.
    const Animation::HumanoidRig* ResolveModelRig(const ::GameEngine::GUID& modelGuid);
    /// The bone of `skeleton` (the store's `skeletonId`) that the rig of the target model of `mapGuid` names as the
    /// hips. UINT32_MAX while the map or the rig loads, or when the rig names no hips. Kept until the skeleton is
    /// written or an event drops maps or rigs, so a warm frame asks no rig.
    uint32 TargetHipsBone(const ::GameEngine::GUID& mapGuid, uint32 skeletonId,
                          const Animation::SkeletonData& skeleton);

    /// Moves the queued events into `reloads`. A profile event also empties the rig cache. False when no event waits.
    bool TakeReloads(Reloads& reloads);
    /// Drops the maps and rigs that `reloads` names from the caches, and adds the dropped rigs to `dropped`. A rig file
    /// event first publishes again the rig of each loaded model that names the file; `mapsInUse` are the maps that
    /// the characters hold, so their rigs are dropped too.
    void ApplyReloads(Reloads& reloads, std::span<const Animation::RetargetMap* const> mapsInUse,
                      std::vector<const Animation::HumanoidRig*>& dropped);

private:
    // The tests seed the caches and queue events through HumanoidRetargetSystemTestAccess.
    friend struct HumanoidRetargetSystemTestAccess;

    // Retained capacity only: references are released at EndUpdate.
    // Shared clips resolve their model once per update, including pending misses.
    struct SourceResolution
    {
        std::shared_ptr<Animation::AnimationClip> Clip;
        uint32 SkeletonId = 0;
        ::GameEngine::GUID Model;
        // A source model whose load is still in flight, as opposed to one that
        // can never resolve: only the second is worth a diagnostic.
        bool Pending = false;
        // The model's file cannot load or is not a model, and its warning names it once per file.
        bool FileReported = false;
    };

    // Queues a rig GUID for the next drain. The asset event callbacks call it on any thread.
    void QueueRigReload(const ::GameEngine::GUID& rigGuid);
    // Queues the GUID of a rig file for the next drain. The asset event callbacks call it on any thread.
    void QueueRigFileReload(const ::GameEngine::GUID& rigFileGuid);
    // Each loaded model whose settings name the edited rig file `rigFileGuid` publishes its rig again, in use by
    // a character or not, and sends the rig event of its published rig. Adds the rig GUIDs of such a model that
    // `mapsInUse` name to `rigs`, and the GUIDs of the maps built from its old rig to `maps`.
    void RepublishRigsOfEditedRigFile(const ::GameEngine::GUID& rigFileGuid,
                                      std::span<const Animation::RetargetMap* const> mapsInUse,
                                      std::vector<::GameEngine::GUID>& rigs, std::vector<::GameEngine::GUID>& maps);
    // Builds again, from the rigs published now, each map that the engine built for a pair of `model` and a model
    // of the database, and registers it when its content changed. A pair with no rig now keeps its map. Adds the
    // GUID of each map of a pair with both rigs to `maps`.
    void RebuildMapsOfModel(const ::GameEngine::GUID& model, std::span<const ::GameEngine::GUID> models,
                            std::vector<::GameEngine::GUID>& maps);

    AssetManager* m_AssetManager = nullptr;

    std::vector<SourceResolution> m_FrameSources;

    // The model that a lookup by path found for a clip, keyed by the clip's GUID; a null value means none was found.
    // Only clips that name their model by a path alone or by an unknown GUID enter it, so a warm frame does no path
    // work. It is cleared when the mounts change and on a model or clip content event.
    FastHashMap<::GameEngine::GUID, ::GameEngine::GUID> m_ClipModelLookups;
    uint64 m_ClipModelLookupsSourceVersion = 0;
    // The record GUIDs of the model files that cannot load or are not models and were reported. A key leaves when
    // its file loads again, so a file that fails again after an edit is reported again.
    FastHashSet<::GameEngine::GUID> m_ReportedModelFiles;
    std::atomic<bool> m_ClipModelLookupsDirty{false};
    // Model and clip content events.
    std::array<::GameEngine::AssetReloadInvalidator, 2> m_ClipModelLookupWatchers;

    // The map of each (animation model, target model) pair, shared with the animation system. It is cleared with
    // m_ClipModelLookups, when a map leaves memory and when the map files change.
    std::shared_ptr<PairRetargetMaps> m_PairMaps;

    Animation::RetargetAssetWatcher m_Watcher;
    std::atomic<bool> m_RigReloadPending{false};
    std::atomic<bool> m_MapReloadPending{false};
    std::atomic<bool> m_ProfileReloadPending{false};
    std::vector<::GameEngine::GUID> m_PendingRigReloads;
    std::vector<::GameEngine::GUID> m_PendingRigFileReloads;
    std::vector<::GameEngine::GUID> m_PendingMapReloads;
    std::mutex m_PendingReloadMutex;
    // Hears the model events: a model reload replaces the model's rig under the same derived GUID and sends
    // no rig event. Declared after the pending queues, so it stops before they go.
    ::GameEngine::AssetReloadInvalidator m_ModelWatcher;

    // Holds each map it hands out: a rebuilt map replaces the map in the registry under the same GUID.
    FastHashMap<::GameEngine::GUID, std::shared_ptr<const Animation::RetargetMap>> m_MapCache;
    // Holds each rig it hands out: a model load that replaces a rig in the registry sends no event.
    FastHashMap<::GameEngine::GUID, std::shared_ptr<const Animation::HumanoidRig>> m_RigCache;

    struct HipsBone
    {
        uint32 SkeletonId = 0;
        uint64 SkeletonStamp = 0;
        uint32 Bone = UINT32_MAX;
    };
    // The last answer of TargetHipsBone for each map.
    FastHashMap<::GameEngine::GUID, HipsBone> m_HipsBones;
};

} // namespace Engine::Renderer
} // namespace GameEngine
