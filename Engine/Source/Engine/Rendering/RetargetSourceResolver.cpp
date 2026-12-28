#include "Engine/Rendering/RetargetSourceResolver.h"

#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Assets/ModelAssetSettings.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/RetargetBindings.h"
#include "HumanoidRetargetDetail.h"
#include "Logger/Logger.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <iterator>
#include <string>
#include <utility>

namespace GameEngine::Engine::Renderer
{

namespace AAnim = ::GameEngine::Animation;

namespace
{

// A source model still loading resolves on a later update; one that is absent,
// is not a model, or imported without a skeleton never will. The caller reports
// only the second case, so a permanently frozen character says why.
struct ResolvedSource
{
    uint32 SkeletonId = 0;
    bool Pending = false;
    GUID Model;
    // The clip names a file of the project that cannot load or is not a model, and the warning of that file is given.
    bool FileReported = false;
};

// Says once per file that the animation model `record` of `clip` cannot give a source skeleton, and why. The key
// leaves `reported` when the file loads again, so a file that fails again after an edit warns again.
void ReportUnusableModelFile(AssetManager& assets, const AnimationClip& clip, const GUID& record, const char* why,
                             FastHashSet<GUID>& reported)
{
    if (!reported.insert(record).second)
        return;
    String reason;
    if (!why && !assets.IsLoadSuppressed(record, &reason))
        reason = "it is not in this build";
    const AssetReference& named = clip.GetSourceModel();
    const std::string file = !clip.NamesSourceModel() ? PathToUtf8(clip.GetPath())
                             : named.path.empty()     ? record.ToString()
                                                      : named.path;
    Logger::Log::Warning("[HumanoidRetargetSystem] the animation model '{}' that clip '{}' names cannot give a source "
                         "skeleton: {}. Its clips hold the last pose on a character with a retarget map, as for a "
                         "model that does not exist",
                         file, PathToUtf8(clip.GetPath()), why ? why : reason.c_str());
}

// The model of a clip that names it by a path alone or by a GUID this build does not know. The first lookup of a clip
// with a GUID is kept in `lookups`, found or not, so a later frame does no path or disk work for that clip.
GUID LookUpClipModel(AssetManager& assets, const AnimationClip& clip, FastHashMap<GUID, GUID>& lookups)
{
    const GUID clipGuid = clip.GetGUID();
    if (!clipGuid.IsNull())
        if (const auto known = lookups.find(clipGuid); known != lookups.end())
            return known->second;
    // A lookup through the resolver's const queries: the unknown-file mode has no effect.
    const Scene::AssetManagerSceneResolver lookup(assets, assets.GetAssetRoot(),
                                                  Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    const GUID model = ResolveClipSourceModel(lookup, clip).guid;
    if (!clipGuid.IsNull())
        lookups.emplace(clipGuid, model);
    return model;
}

// A clip names its animation model, or is in a model file. Any other clip plays on the source the character holds.
bool NamesModel(const AnimationClip& clip)
{
    return clip.NamesSourceModel() ||
           GetAssetTypeFromExtension(PathToNativeUtf8(clip.GetPath().OnDisk().extension())) == AssetType::Model;
}

ResolvedSource ResolveSourceSkeleton(AssetManager* assets, const AnimationClip& clip, FastHashMap<GUID, GUID>& lookups,
                                     FastHashSet<GUID>& reportedFiles)
{
    if (!assets)
        return {};
    // The frame path reads the GUID that the clip holds. Only a clip that names its model by a path alone, or by a
    // GUID this build does not know, is looked up by path.
    const AssetRegistry& registry = assets->GetRegistry();
    GUID guid = registry.ResolveGuid(clip.GetSourceModel().guid);
    if (guid.IsNull() || !registry.HasAssetMetadata(guid))
        guid = LookUpClipModel(*assets, clip, lookups);
    if (guid.IsNull())
        return {};
    // Never wait on a decode worker from the simulation wave; the next update asks again. A load that failed is not
    // one that still runs: the clip then has no model, as when its model does not exist.
    const AssetRequestResult request = assets->GetAssetOrRequestLoad(guid, AssetLoadPriority::High);
    if (request.State == AssetRequestState::CannotLoad)
    {
        ReportUnusableModelFile(*assets, clip, registry.ResolveRecordGuid(guid), nullptr, reportedFiles);
        return {0, false, {}, true};
    }
    const auto* model = dynamic_cast<const ModelAsset*>(request.Instance.get());
    if (request.Instance && !model)
    {
        ReportUnusableModelFile(*assets, clip, registry.ResolveRecordGuid(guid), "the file is not a model",
                                reportedFiles);
        return {0, false, {}, true};
    }
    // A model that loads or is resident: a later failure of its file is reported again.
    if (!reportedFiles.empty())
        reportedFiles.erase(registry.ResolveRecordGuid(guid));
    if (!model)
        return {0, true, guid};
    if (!model->IsLoaded())
        return {0, true, guid};
    return {model->GetSkeletonId(), false, guid};
}

} // namespace

RetargetSourceResolver::~RetargetSourceResolver()
{
    m_Watcher.Detach();
}

void RetargetSourceResolver::AttachAssetEvents(AssetManager& assets)
{
    m_AssetManager = &assets;
    m_Watcher.Attach(assets.GetEventDispatcher());
    m_Watcher.OnRigReloaded([this](const ::GameEngine::GUID& g) { QueueRigFileReload(g); });
    // A model keeps its rig: a model reload or unload changes the rig under the model's derived rig GUID.
    m_ModelWatcher = ::GameEngine::AssetReloadInvalidator(
        assets.GetEventDispatcher(), ::GameEngine::AssetType::Model,
        [this](const ::GameEngine::GUID& g) { QueueRigReload(ModelAsset::DeriveHumanoidRigGuid(g)); });
    // A model that appears or changes, or a clip that changes, can change a clip's model lookup; a map file that
    // appears or changes can change a pair's map. These events come on the watcher thread, so the handlers only
    // set the flag.
    constexpr ::GameEngine::AssetType lookupTypes[] = {::GameEngine::AssetType::Model,
                                                       ::GameEngine::AssetType::Animation};
    for (size_t n = 0; n < m_ClipModelLookupWatchers.size(); ++n)
        m_ClipModelLookupWatchers[n] = ::GameEngine::AssetReloadInvalidator(
            assets.GetEventDispatcher(), lookupTypes[n],
            [this](const ::GameEngine::GUID&) { m_ClipModelLookupsDirty.store(true, std::memory_order_release); },
            ::GameEngine::AssetReloadInvalidator::EventSet::ContentEvents);
    m_Watcher.OnMapReloaded([this](const ::GameEngine::GUID& g) {
        std::lock_guard<std::mutex> lk(m_PendingReloadMutex);
        m_PendingMapReloads.push_back(g);
        m_MapReloadPending.store(true, std::memory_order_release);
    });
    m_Watcher.OnProfileReloaded([this](const ::GameEngine::GUID&) {
        // Profile reload invalidates all rigs that referenced it; the
        // drain clears m_RigCache wholesale on this flag.
        m_ProfileReloadPending.store(true, std::memory_order_release);
    });
}

void RetargetSourceResolver::BeginUpdate()
{
    if (!m_AssetManager)
        return;
    m_PairMaps->ForgetChangedFiles(*m_AssetManager);
    const uint64 sourceVersion = m_AssetManager->GetSourceSetVersion();
    if (m_ClipModelLookupsDirty.exchange(false, std::memory_order_acq_rel) ||
        m_ClipModelLookupsSourceVersion != sourceVersion)
    {
        m_ClipModelLookups.clear();
        m_PairMaps->Clear();
        m_ClipModelLookupsSourceVersion = sourceVersion;
    }
}

void RetargetSourceResolver::EndUpdate()
{
    // Keep clip ownership within one update so replacement of a ClipStore slot cannot alias a cached identity.
    m_FrameSources.clear();
}

std::shared_ptr<const AAnim::RetargetMap> RetargetSourceResolver::ResolveMap(const ::GameEngine::GUID& mapGuid)
{
    if (mapGuid.IsNull()) return nullptr;
    if (auto it = m_MapCache.find(mapGuid); it != m_MapCache.end())
        return it->second;

    if (!m_AssetManager) return nullptr;
    auto asset = m_AssetManager->GetAsset(mapGuid);
    if (!asset)
    {
        // Async-load issue (Phase 6 doesn't block waiting for IO). The
        // entity will retry on the next tick once the asset arrives in
        // the registry. Asset reload events drop the cache entry too so
        // a re-resolve picks up the fresh pointer.
        m_AssetManager->LoadAsset(mapGuid, ::GameEngine::AssetLoadResultCallback{});
        asset = m_AssetManager->GetAsset(mapGuid);
    }
    auto map = std::dynamic_pointer_cast<const AAnim::RetargetMap>(asset);
    if (!map) return nullptr;
    m_MapCache.emplace(mapGuid, map);
    return map;
}

const AAnim::HumanoidRig* RetargetSourceResolver::ResolveModelRig(const ::GameEngine::GUID& modelGuid)
{
    if (modelGuid.IsNull()) return nullptr;
    const ::GameEngine::GUID rigGuid = ModelAsset::DeriveHumanoidRigGuid(modelGuid);
    if (auto it = m_RigCache.find(rigGuid); it != m_RigCache.end())
        return it->second.get();

    if (!m_AssetManager) return nullptr;
    auto rig = ModelAsset::FindPublishedHumanoidRig(*m_AssetManager, modelGuid);
    if (!rig)
    {
        // The model publishes its rig when it loads.
        if (!m_AssetManager->GetAsset(modelGuid))
            m_AssetManager->LoadAsset(modelGuid, ::GameEngine::AssetLoadResultCallback{});
        rig = ModelAsset::FindPublishedHumanoidRig(*m_AssetManager, modelGuid);
    }
    if (!rig)
    {
        if (IsRetargetDiagEnabled())
        {
            static thread_local FastHashSet<::GameEngine::GUID> s_Logged;
            if (s_Logged.insert(rigGuid).second)
                Logger::Log::Warning("[RetargetDiag] ResolveRig: no humanoid rig for guid={}", rigGuid.ToString());
        }
        return nullptr;
    }
    return m_RigCache.emplace(rigGuid, std::move(rig)).first->second.get();
}

uint32 RetargetSourceResolver::TargetHipsBone(const ::GameEngine::GUID& mapGuid, uint32 skeletonId,
                                              const AAnim::SkeletonData& skeleton)
{
    const uint64 stamp = SkeletonStore::Instance().GetSkeletonWriteStamp(skeletonId);
    if (auto it = m_HipsBones.find(mapGuid);
        it != m_HipsBones.end() && it->second.SkeletonId == skeletonId && it->second.SkeletonStamp == stamp)
        return it->second.Bone;

    const auto map = ResolveMap(mapGuid);
    const AAnim::HumanoidRig* rig = map ? ResolveModelRig(map->TargetModelRef()) : nullptr;
    if (!rig)
        return UINT32_MAX;
    const HipsBone hips{skeletonId, stamp, rig->HipsBone(skeleton)};
    m_HipsBones.insert_or_assign(mapGuid, hips);
    return hips.Bone;
}

void RetargetSourceResolver::QueueRigReload(const ::GameEngine::GUID& rigGuid)
{
    std::lock_guard<std::mutex> lk(m_PendingReloadMutex);
    m_PendingRigReloads.push_back(rigGuid);
    m_RigReloadPending.store(true, std::memory_order_release);
}

void RetargetSourceResolver::QueueRigFileReload(const ::GameEngine::GUID& rigFileGuid)
{
    std::lock_guard<std::mutex> lk(m_PendingReloadMutex);
    m_PendingRigFileReloads.push_back(rigFileGuid);
    m_RigReloadPending.store(true, std::memory_order_release);
}

bool RetargetSourceResolver::TakeReloads(Reloads& reloads)
{
    if (!m_RigReloadPending.load(std::memory_order_acquire) &&
        !m_MapReloadPending.load(std::memory_order_acquire) &&
        !m_ProfileReloadPending.load(std::memory_order_acquire))
        return false;

    {
        // The flags clear with the swap: an event queued after the lock sets its flag again for the next drain.
        std::lock_guard<std::mutex> lk(m_PendingReloadMutex);
        reloads.Rigs.swap(m_PendingRigReloads);
        reloads.RigFiles.swap(m_PendingRigFileReloads);
        reloads.Maps.swap(m_PendingMapReloads);
        m_RigReloadPending.store(false, std::memory_order_release);
        m_MapReloadPending.store(false, std::memory_order_release);
    }
    // A profile change can change every rig. The characters' rig pointers go with the cache that keeps
    // their rigs alive, and each character rebuilds on its next access.
    reloads.ProfileReloaded = m_ProfileReloadPending.exchange(false, std::memory_order_acq_rel);
    if (reloads.ProfileReloaded)
        m_RigCache.clear();
    m_HipsBones.clear();
    return true;
}

void RetargetSourceResolver::ApplyReloads(Reloads& reloads, std::span<const AAnim::RetargetMap* const> mapsInUse,
                                          std::vector<const AAnim::HumanoidRig*>& dropped)
{
    // A rig event names a published rig that leaves memory, or an edited rig file that a model's key names.
    for (const auto& file : reloads.RigFiles)
    {
        reloads.Rigs.push_back(file);
        RepublishRigsOfEditedRigFile(file, mapsInUse, reloads.Rigs, reloads.Maps);
    }

    // Only a rig that the cache holds can be in use. The addresses are compared, never read.
    for (const auto& g : reloads.Rigs)
    {
        if (auto it = m_RigCache.find(g); it != m_RigCache.end())
        {
            dropped.push_back(it->second.get());
            m_RigCache.erase(it);
        }
    }
    for (const auto& g : reloads.Maps) m_MapCache.erase(g);
    if (!reloads.Maps.empty())
    {
        // A pair's map that left memory is built or read again at the next choice.
        m_PairMaps->Clear();
    }
}

void RetargetSourceResolver::RepublishRigsOfEditedRigFile(const ::GameEngine::GUID& rigFileGuid,
                                                          std::span<const AAnim::RetargetMap* const> mapsInUse,
                                                          std::vector<::GameEngine::GUID>& rigs,
                                                          std::vector<::GameEngine::GUID>& maps)
{
    if (!m_AssetManager)
        return;
    // Every loaded model whose key names the file, in use by a character or not. The key is in the asset
    // database, so no model file is read and no model is loaded.
    auto& registry = m_AssetManager->GetRegistry();
    const Vector<::GameEngine::GUID> models = registry.GetAssetsByType(AssetType::Model);
    FastHashSet<::GameEngine::GUID> republished;
    for (const auto& modelGuid : models)
    {
        if (!m_AssetManager->IsAssetLoaded(modelGuid))
            continue;
        auto model = std::dynamic_pointer_cast<ModelAsset>(m_AssetManager->GetAsset(modelGuid));
        if (!model || ModelAssetSettings::Load(registry, model->GetPath()).EditedHumanoidRig != rigFileGuid)
            continue;
        model->PublishHumanoidRig(*m_AssetManager);
        republished.insert(modelGuid);
        const ::GameEngine::GUID rigGuid = ModelAsset::DeriveHumanoidRigGuid(modelGuid);
        rigs.push_back(rigGuid);
        // A holder of answers made from the old rig, such as the animation system, drops them on this event.
        m_AssetManager->GetEventDispatcher().DispatchEvent(
            AssetEvents::AssetReloaded(rigGuid, AssetType::HumanoidRig, model->GetPath()));
    }
    // The cache keys a rig by the GUID that a map names, also one from before a rename.
    for (const AAnim::RetargetMap* map : mapsInUse)
        for (const auto& reference : {map->SourceModelRef(), map->TargetModelRef()})
            if (republished.contains(registry.ResolveGuid(reference)))
                rigs.push_back(ModelAsset::DeriveHumanoidRigGuid(reference));
    for (const auto& modelGuid : republished)
        RebuildMapsOfModel(modelGuid, models, maps);
}

void RetargetSourceResolver::RebuildMapsOfModel(const ::GameEngine::GUID& model,
                                                std::span<const ::GameEngine::GUID> models,
                                                std::vector<::GameEngine::GUID>& maps)
{
    for (const auto& other : models)
        for (const auto& [source, target] : {std::pair{model, other}, std::pair{other, model}})
        {
            const ::GameEngine::GUID built = PairRetargetMaps::BuiltMapGuid(source, target);
            const auto existing = std::dynamic_pointer_cast<AAnim::RetargetMap>(m_AssetManager->GetAsset(built));
            if (!existing)
                continue;
            // A pair with a rig gone keeps its map: its characters hold their pose until the rig is back.
            const auto sourceRig = ModelAsset::FindPublishedHumanoidRig(*m_AssetManager, source);
            const auto targetRig = ModelAsset::FindPublishedHumanoidRig(*m_AssetManager, target);
            if (!sourceRig || !targetRig)
                continue;
            // A map never changes. A new map goes under the same GUID; the holders of the old map keep it alive.
            auto rebuilt = AAnim::RetargetMap::BuildDefault(built, *sourceRig, source, *targetRig, target);
            if (!rebuilt->SameContent(*existing))
                m_AssetManager->RegisterLoadedAsset(built, std::move(rebuilt));
            // This resolver's characters can hold a map that another resolver replaced.
            maps.push_back(built);
        }
}

// A clip of a declared model resolves its source again after a clip change, before it samples or uploads a shared GPU
// rig table: the target as a stand-in source puts the wrong bone layout in that table. A clip that names no model keeps
// its in-memory source, or plays on the target's own skeleton.
RetargetSourceResolver::ClipSource RetargetSourceResolver::ResolveClipSource(
    const std::shared_ptr<AAnim::AnimationClip>& clip, const ClipSource& fallback, RetargetBindings& bindings,
    uint32 runtimeId)
{
    if (!NamesModel(*clip))
        return fallback;
    auto found = std::find_if(m_FrameSources.begin(), m_FrameSources.end(),
                              [&](const SourceResolution& source) { return source.Clip.get() == clip.get(); });
    if (found == m_FrameSources.end())
    {
        const auto resolved = ResolveSourceSkeleton(m_AssetManager, *clip, m_ClipModelLookups, m_ReportedModelFiles);
        m_FrameSources.push_back({clip, resolved.SkeletonId, resolved.Model, resolved.Pending, resolved.FileReported});
        found = std::prev(m_FrameSources.end());
    }
    if (found->SkeletonId != 0)
        bindings.m_SourceUnusableLogged = false;
    else if (!found->Pending && !found->FileReported && !bindings.m_SourceUnusableLogged)
    {
        bindings.m_SourceUnusableLogged = true;
        // A clip that names its model by GUID alone is named by the GUID's text.
        const AssetReference& named = clip->GetSourceModel();
        const std::string sourceName = !clip->NamesSourceModel() ? PathToUtf8(clip->GetPath())
                                       : named.path.empty()      ? named.guid.ToString()
                                                                 : named.path;
        Logger::Log::Warning("[HumanoidRetargetSystem] rt={} cannot read a source skeleton from animation "
                             "model '{}' (missing, or imported without a skeleton); a clip "
                             "holds the last pose until that model resolves, except a clip that fits the "
                             "character's bones when the model has no skeleton",
                             runtimeId, sourceName);
    }
    return {found->SkeletonId, found->Model};
}

RetargetSourceResolver::ClipModelState
RetargetSourceResolver::GetClipModelState(const AAnim::AnimationClip& clip) const
{
    if (!NamesModel(clip))
        return ClipModelState::NoModel;
    const auto found = std::find_if(m_FrameSources.begin(), m_FrameSources.end(),
                                    [&](const SourceResolution& source) { return source.Clip.get() == &clip; });
    if (found == m_FrameSources.end() || (found->SkeletonId == 0 && found->Pending))
        return ClipModelState::Loading;
    // Only a model that loaded gives its GUID with a zero skeleton.
    if (found->SkeletonId != 0)
        return ClipModelState::Ready;
    return found->Model.IsNull() ? ClipModelState::Missing : ClipModelState::NoSkeleton;
}

::GameEngine::GUID RetargetSourceResolver::ChooseMap(const ::GameEngine::GUID& componentMap,
                                                     const ::GameEngine::GUID& sourceModel,
                                                     const AAnim::SkeletonData& sourceSkeleton,
                                                     const AAnim::SkeletonData& targetSkeleton,
                                                     RetargetBindings& bindings, uint32 runtimeId)
{
    if (sourceModel.IsNull() || !m_AssetManager)
        return componentMap;
    const auto map = ResolveMap(componentMap);
    if (!map)
        return {};
    const AssetRegistry& registry = m_AssetManager->GetRegistry();
    if (registry.ResolveGuid(map->SourceModelRef()) == sourceModel)
        return componentMap;

    const ::GameEngine::GUID targetModel = registry.ResolveGuid(map->TargetModelRef());
    // A frame that waits on the map files does no other work.
    if (m_PairMaps->IsLoading())
        return {};
    const AAnim::HumanoidRig* sourceRig = ResolveModelRig(sourceModel);
    const AAnim::HumanoidRig* targetRig = ResolveModelRig(targetModel);
    if (!sourceRig || !targetRig)
    {
        if (bindings.m_NoRigModel != sourceModel)
        {
            bindings.m_NoRigModel = sourceModel;
            Logger::Log::Warning("[HumanoidRetargetSystem] rt={} plays a clip of '{}', which has no humanoid rig, so "
                                 "the clip cannot be retargeted onto '{}' and the character holds its last pose: "
                                 "give that model a humanoid rig in its import settings",
                                 runtimeId, PathToUtf8(sourceSkeleton.SourceModelPath),
                                 PathToUtf8(targetSkeleton.SourceModelPath));
        }
        return {};
    }
    return m_PairMaps
        ->FindOrBuild(*m_AssetManager,
                     {sourceModel, sourceSkeleton.SourceModelPath, targetModel, targetSkeleton.SourceModelPath},
                     *sourceRig, *targetRig)
        .Map;
}

} // namespace GameEngine::Engine::Renderer
