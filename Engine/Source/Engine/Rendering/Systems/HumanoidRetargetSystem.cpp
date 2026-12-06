#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"

#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/ECSTemplates.h"

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"

#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Animation/Skeleton/SkeletonProfile.h"

#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"

#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/AnimationEventDispatch.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Engine/Rendering/RetargetRenderFeature.h"
#include "Engine/Rendering/RetargetSubmission.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Assets/ModelAssetSettings.h"
#include "Assets/AssetRegistry.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "AssetCore/GUID.h"
#include "Types/PathUtils.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "Types/Types.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstring>
#include <string>

namespace GameEngine { namespace Engine::Renderer {

using namespace GameEngine::Components;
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
};

// Clip changes invalidate SourceSkeletonId. A declared model source must be
// resolved again before sampling or publishing a shared GPU rig table; using
// the target as a temporary source permanently seeds that table with the wrong
// bone layout. Source-less procedural / standalone clips retain their explicit
// in-memory source, or the intentional same-rig target fallback.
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

ResolvedSource ResolveSourceSkeleton(AssetManager* assets, const AnimationClip& clip, FastHashMap<GUID, GUID>& lookups)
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
    // Never wait on a decode worker from the simulation wave; the next update asks again.
    auto asset = assets->GetAssetOrRequestLoad(guid, AssetLoadPriority::High).Instance;
    if (!asset)
        return {0, true};
    const auto* model = dynamic_cast<const ModelAsset*>(asset.get());
    if (!model)
        return {};
    if (!model->IsLoaded())
        return {0, true};
    return {model->GetSkeletonId(), false};
}

// One-shot per-character diagnostic. Set GE_RETARGET_DIAG=1 to emit a single
// Logger::Log::Info per (runtimeId) that traces:
//   - RetargetNode::Build success and chain count,
//   - first-frame outLocal stats (max rotation off-identity, max translation).
// Used to root-cause cases where the eval reports characters=N but the visible
// mesh stays at bind pose. Off by default; cached after first read.
bool IsRetargetDiagEnabled()
{
    static const bool s_Enabled = []() {
        const char* env = std::getenv("GE_RETARGET_DIAG");
        return env && env[0] != '\0' && env[0] != '0';
    }();
    return s_Enabled;
}

// Trivial AnimGraphNode that hands a precomputed AnimationPose to its caller
// without owning its own vectors. Used to feed RetargetNode a source-clip
// sample that the caller owns.
class StoredPoseProvider final : public AAnim::AnimGraphNode
{
public:
    explicit StoredPoseProvider(const AAnim::AnimationPose& pose)
        : m_Pose(pose)
    {}
    void Evaluate(AAnim::EvaluationContext& /*ctx*/, AAnim::AnimationPose& outPose) override
    {
        outPose.CopyFrom(m_Pose);
    }

private:
    const AAnim::AnimationPose& m_Pose;
};

// Convert a PoseSampleWorkspace::TRS array into an AnimationPose. The
// workspace already holds clip-sampled source-skeleton local transforms.
void WorkspaceToAnimationPose(const AAnim::PoseSampleWorkspace& ws,
                              uint32 boneCount,
                              AAnim::AnimationPose& outPose)
{
    outPose.Resize(boneCount);
    if (ws.Pose.size() < boneCount) return;
    for (uint32 i = 0; i < boneCount; ++i)
    {
        const auto& trs = ws.Pose[i];
        outPose.Positions[i] = ::GameEngine::Mathematics::Vector3(trs.t.x, trs.t.y, trs.t.z);
        // glm::quat constructs as (w, x, y, z); GameEngine::Mathematics::Quaternion
        // wraps a glm::quat directly.
        outPose.Rotations[i] = ::GameEngine::Mathematics::Quaternion(trs.r);
        outPose.Scales[i]    = ::GameEngine::Mathematics::Vector3(trs.s.x, trs.s.y, trs.s.z);
    }
}

// Walk the target skeleton's parent table to compose world matrices, then
// emit the compact skin palette via existing BuildPoseToSkinMatrices.
// The retargeted local pose lives in the workspace.Pose array; the helper
// reuses ws's downstream buffers (Local/World/Built/...).
void EmitSkinMatricesFromPose(const AAnim::SkeletonData& skel,
                              const AAnim::AnimationPose& localPose,
                              std::vector<float>& outCompactSkinMatrices,
                              AAnim::PoseSampleWorkspace& ws)
{
    const uint32 boneCount = skel.BoneCount;
    if (boneCount == 0)
    {
        outCompactSkinMatrices.clear();
        return;
    }
    ws.Pose.assign(boneCount, AAnim::PoseSampleWorkspace::TRS{});
    for (uint32 i = 0; i < boneCount && i < localPose.BoneCount; ++i)
    {
        const auto& p = localPose.Positions[i];
        const auto& q = localPose.Rotations[i].GetGLM();
        const auto& s = localPose.Scales[i];
        ws.Pose[i].t = glm::vec3(p.x, p.y, p.z);
        ws.Pose[i].r = q;
        ws.Pose[i].s = glm::vec3(s.x, s.y, s.z);
    }
    // Mark all bones dirty so the world walk recomputes everything.
    ws.ChangedTranslation.assign(boneCount, 1u);
    ws.ChangedRotation.assign(boneCount, 1u);
    ws.ChangedScale.assign(boneCount, 1u);

    AAnim::BuildPoseToSkinMatrices(skel, nullptr, &outCompactSkinMatrices, ws);
}

// True when `rig` is one of the rigs that a drain dropped. The addresses are compared, never read.
bool IsDropped(const std::vector<const AAnim::HumanoidRig*>& dropped, const AAnim::HumanoidRig* rig)
{
    return rig && std::find(dropped.begin(), dropped.end(), rig) != dropped.end();
}

} // namespace

HumanoidRetargetSystem::HumanoidRetargetSystem(RenderServices* renderServices)
    : m_RenderServices(renderServices)
{
    // AssetManager is fetched lazily on first Update so headless test paths
    // that don't initialize EngineCore can still use the TestHooks seam.
}

HumanoidRetargetSystem::~HumanoidRetargetSystem()
{
    m_Watcher.Detach();
}

void HumanoidRetargetSystem::ResetForTest()
{
    m_Characters.clear();
    m_MapCache.clear();
    m_RigCache.clear();
    m_PendingRigReloads.clear();
    m_PendingRigFileReloads.clear();
    m_PendingMapReloads.clear();
    m_RigReloadPending.store(false, std::memory_order_relaxed);
    m_MapReloadPending.store(false, std::memory_order_relaxed);
    m_ProfileReloadPending.store(false, std::memory_order_relaxed);
    m_FirstFrameLogged = false;
}

::GameEngine::Components::HumanoidRetargetLOD
HumanoidRetargetSystem::GetLastLODForRuntime(uint32 runtimeId) const
{
    auto it = m_Characters.find(runtimeId);
    if (it == m_Characters.end())
        return ::GameEngine::Components::HumanoidRetargetLOD::Full;
    return it->second.LastLOD;
}

const AAnim::RetargetMap* HumanoidRetargetSystem::ResolveMap(const ::GameEngine::GUID& mapGuid)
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
    if (!asset) return nullptr;
    auto* map = dynamic_cast<const AAnim::RetargetMap*>(asset.get());
    if (!map) return nullptr;
    m_MapCache.emplace(mapGuid, map);
    return map;
}

const AAnim::HumanoidRig* HumanoidRetargetSystem::ResolveModelRig(const ::GameEngine::GUID& modelGuid)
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

void HumanoidRetargetSystem::DrainHotReloadEvents()
{
    if (!m_RigReloadPending.load(std::memory_order_acquire) &&
        !m_MapReloadPending.load(std::memory_order_acquire) &&
        !m_ProfileReloadPending.load(std::memory_order_acquire))
        return;

    std::vector<::GameEngine::GUID> rigs;
    std::vector<::GameEngine::GUID> rigFiles;
    std::vector<::GameEngine::GUID> maps;
    {
        // The flags clear with the swap: an event queued after the lock sets its flag again for the next drain.
        std::lock_guard<std::mutex> lk(m_PendingReloadMutex);
        rigs.swap(m_PendingRigReloads);
        rigFiles.swap(m_PendingRigFileReloads);
        maps.swap(m_PendingMapReloads);
        m_RigReloadPending.store(false, std::memory_order_release);
        m_MapReloadPending.store(false, std::memory_order_release);
    }

    // Drop cached pointers and force per-character rebuild on the next
    // Update tick. Update runs this drain before its per-character loop, on
    // the same thread, so no entry is read while its pointers change; the
    // event callbacks only queue GUIDs under m_PendingReloadMutex.
    if (m_ProfileReloadPending.exchange(false, std::memory_order_acq_rel))
    {
        // A profile change can change every rig. The characters' rig pointers go with the cache that keeps
        // their rigs alive, and each character rebuilds on its next access.
        m_RigCache.clear();
        for (auto& [_, entry] : m_Characters)
        {
            entry.SourceRig = nullptr;
            entry.TargetRig = nullptr;
            entry.MapDirty = true;
        }
    }

    // A rig event names a published rig that leaves memory, or an edited rig file that a model's key names.
    for (const auto& file : rigFiles)
    {
        rigs.push_back(file);
        RepublishRigsOfEditedRigFile(file, rigs);
    }

    // Only a rig that the cache holds can be in use. The addresses are compared, never read.
    std::vector<const AAnim::HumanoidRig*> dropped;
    for (const auto& g : rigs)
    {
        if (auto it = m_RigCache.find(g); it != m_RigCache.end())
        {
            dropped.push_back(it->second.get());
            m_RigCache.erase(it);
        }
    }
    for (const auto& g : maps) m_MapCache.erase(g);
    if (dropped.empty() && maps.empty())
        return;

    // The events also cover an asset leaving memory (unloaded or destroyed); one that comes back is a new
    // object under the same GUID. Only the characters that use a dropped map or rig re-resolve on the next tick.
    for (auto& [_, entry] : m_Characters)
    {
        const bool mapDropped =
            !entry.MapGUID.IsNull() && std::find(maps.begin(), maps.end(), entry.MapGUID) != maps.end();
        if (mapDropped)
            entry.Map = nullptr;
        if (mapDropped || IsDropped(dropped, entry.SourceRig) || IsDropped(dropped, entry.TargetRig))
        {
            entry.SourceRig = nullptr;
            entry.TargetRig = nullptr;
            entry.MapDirty = true;
        }
    }
}

void HumanoidRetargetSystem::RepublishRigsOfEditedRigFile(const ::GameEngine::GUID& rigFileGuid,
                                                         std::vector<::GameEngine::GUID>& rigs)
{
    if (!m_AssetManager)
        return;
    // Every loaded model whose key names the file, in use by a character or not. The key is in the asset
    // database, so no model file is read and no model is loaded.
    auto& registry = m_AssetManager->GetRegistry();
    FastHashSet<::GameEngine::GUID> republished;
    for (const auto& modelGuid : registry.GetAssetsByType(AssetType::Model))
    {
        if (!m_AssetManager->IsAssetLoaded(modelGuid))
            continue;
        auto model = std::dynamic_pointer_cast<ModelAsset>(m_AssetManager->GetAsset(modelGuid));
        if (!model || ModelAssetSettings::Load(registry, model->GetPath()).EditedHumanoidRig != rigFileGuid)
            continue;
        model->PublishHumanoidRig(*m_AssetManager);
        republished.insert(modelGuid);
        rigs.push_back(ModelAsset::DeriveHumanoidRigGuid(modelGuid));
    }
    // The cache keys a rig by the GUID that a map names, also one from before a rename.
    for (const auto& [_, entry] : m_Characters)
    {
        if (!entry.Map)
            continue;
        for (const auto& reference : {entry.Map->SourceModelRef(), entry.Map->TargetModelRef()})
            if (republished.contains(registry.ResolveGuid(reference)))
                rigs.push_back(ModelAsset::DeriveHumanoidRigGuid(reference));
    }
}

void HumanoidRetargetSystem::Update(ECS::World& world, float32 deltaTime)
{
    // Resolve AssetManager + GPU store lazily on the first tick. The lookup
    // is cheap on subsequent frames (single load).
    if (!m_AssetManager)
    {
        if (auto& core = ::GameEngine::EngineCore::GetInstance(); core.IsInitialized())
            m_AssetManager = &core.GetAssetManager();
    }

    // Phase 11: subscribe the RetargetAssetWatcher to the AssetManager's
    // event dispatcher on the first tick where AssetManager is live. Without
    // this, hand-edits to *.humanoidrig.json / *.retargetmap.json /
    // *.profile.json never invalidate the per-character cache and the
    // running editor keeps using stale bake state. The Attach is idempotent;
    // calling twice (e.g. after AssetManager refresh) just re-installs the
    // invalidator triplet.
    if (m_AssetManager && !m_Watcher.IsAttached())
    {
        m_Watcher.Attach(m_AssetManager->GetEventDispatcher());
        m_Watcher.OnRigReloaded([this](const ::GameEngine::GUID& g) { QueueRigFileReload(g); });
        // A model keeps its rig: a model reload or unload changes the rig under the model's derived rig GUID.
        m_ModelWatcher = ::GameEngine::AssetReloadInvalidator(
            m_AssetManager->GetEventDispatcher(), ::GameEngine::AssetType::Model,
            [this](const ::GameEngine::GUID& g) { QueueRigReload(ModelAsset::DeriveHumanoidRigGuid(g)); });
        // A model that appears or changes, or a clip that changes, can change a clip's model lookup. These events
        // come on the watcher thread, so the handlers only set the flag.
        constexpr ::GameEngine::AssetType lookupTypes[] = {::GameEngine::AssetType::Model,
                                                           ::GameEngine::AssetType::Animation};
        for (size_t n = 0; n < m_ClipModelLookupWatchers.size(); ++n)
            m_ClipModelLookupWatchers[n] = ::GameEngine::AssetReloadInvalidator(
                m_AssetManager->GetEventDispatcher(), lookupTypes[n],
                [this](const ::GameEngine::GUID&) { m_ClipModelLookupsDirty.store(true, std::memory_order_release); },
                ::GameEngine::AssetReloadInvalidator::EventSet::ContentEvents);
        m_Watcher.OnMapReloaded([this](const ::GameEngine::GUID& g) {
            std::lock_guard<std::mutex> lk(m_PendingReloadMutex);
            m_PendingMapReloads.push_back(g);
            m_MapReloadPending.store(true, std::memory_order_release);
        });
        m_Watcher.OnProfileReloaded([this](const ::GameEngine::GUID&) {
            // Profile reload invalidates all rigs that referenced it; the
            // drain code clears m_RigCache wholesale on this flag.
            m_ProfileReloadPending.store(true, std::memory_order_release);
        });
    }

    // Phase 14 — connect to RetargetRenderFeature's data store. The feature
    // is constructed on first request (lazy init creates the SSBOs + loads
    // SPIR-V); m_GPUStore stays nullptr in headless test paths where
    // RenderServices is null. Otherwise it points at a live store every frame.
    RetargetRenderFeature* retargetFeat = nullptr;
    if (m_RenderServices)
    {
        retargetFeat = &m_RenderServices->GetRetargetRenderFeature();
        m_GPUStore = retargetFeat->IsInitialized() ? &retargetFeat->GetDataStore() : nullptr;
        // BeginFrame is called once per frame from RenderingLoop, before any
        // system runs. Don't call it here: re-entry would end this frame's
        // handled runtimes mid-frame and cause SkinningUploadSystem to
        // double-write atlas slots.
    }
    else
    {
        m_GPUStore = nullptr;
    }

    // Attach the GPU store's asset-unload watchers once both the AssetManager
    // and the store are alive. Without this the store's GUID -> headerIdx
    // tables accumulate dead entries every time a clip / retargetmap unloads
    // (scene switch, asset eviction). The store's ReleaseClip / ReleaseRigPair
    // are the targets; the AssetReloadInvalidator inside it owns RAII detach
    // on shutdown so we don't leak a callback when the store dies.
    if (m_GPUStore && m_AssetManager && !m_GPUStoreAssetEventsAttached)
    {
        m_GPUStore->AttachAssetEvents(m_AssetManager->GetEventDispatcher());
        m_GPUStoreAssetEventsAttached = true;
    }

    DrainHotReloadEvents();

    // Prune CharacterEntry rows whose target runtime no longer exists.
    // Without this the m_Characters map grows unbounded across entity destroy
    // / spawn cycles. The runtime itself is freed by the SkeletonRef removal
    // hook the rendering registrar installs (RenderWorldHooks.cpp), so
    // detecting orphaned entries here just means asking SkeletonStore whether
    // the runtime still exists.
    //
    // No GPU-side release is needed at this site:
    //   * SkinPaletteAtlas slots are per-frame transient (PerFrameWritePool
    //     resets every frame), not persistent — there's nothing to free.
    //   * RetargetGPUDataStore clip / rigPair entries are keyed by ASSET GUID,
    //     not by character. A clip used by two characters has a single header;
    //     freeing it on entity destroy would break the other character.
    //     Asset-scoped release is wired separately via AttachAssetEvents +
    //     ReleaseClip / ReleaseRigPair on AssetUnloaded events.
    {
        auto& skStore = SkeletonStore::Instance();
        for (auto it = m_Characters.begin(); it != m_Characters.end();)
        {
            const uint32 runtimeId = it->first;
            if (skStore.GetRuntime(runtimeId) == nullptr)
                it = m_Characters.erase(it);
            else
                ++it;
        }
    }

    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();

    const bool cpuOnly = IsRetargetCPUOnly();

    RetargetFrameStats stats{};
    const auto frameStart = std::chrono::steady_clock::now();

    // One source lookup per distinct explicit clip, not per actor. Keep clip
    // ownership within this update so replacement of a ClipStore slot cannot
    // alias a cached identity: the guard releases every reference on both the
    // normal and the exception path, so the vector is empty on entry.
    struct ClearFrameSources
    {
        std::vector<SourceResolution>& Entries;
        ~ClearFrameSources() { Entries.clear(); }
    } clearFrameSources{m_FrameSources};
    if (m_AssetManager)
    {
        const uint64 sourceVersion = m_AssetManager->GetSourceSetVersion();
        if (m_ClipModelLookupsDirty.exchange(false, std::memory_order_acq_rel) ||
            m_ClipModelLookupsSourceVersion != sourceVersion)
        {
            m_ClipModelLookups.clear();
            m_ClipModelLookupsSourceVersion = sourceVersion;
        }
    }
    m_FramePaletteInputs.clear();

    // Per-frame collector for GPU character params, reused across updates.
    // Populated inside the q.Each lambda for every GPU-handled character and
    // flushed to the data store once after the loop.
    m_GpuCharParams.clear();

    auto q = world.Query<ECS::Write<HumanoidRetargeterComponent>, ECS::Read<SkeletonRef>>();
    q.Each([&](ECS::EntityHandle entity, HumanoidRetargeterComponent& rc, const SkeletonRef& sref) {
        // Sync clip selection from AnimatorRef. AnimationSystem skips entities
        // that already have HumanoidRetargeterComponent (~line 263), so clip
        // changes go through here. AnimatorRef is the source of truth: copy
        // ClipIndex and Time, and drop SourceSkeletonId so the source rig
        // re-resolves when the clip changes.
        bool tickedFromAnimatorRef = false;
        if (auto* anim = world.GetComponentForWrite<::GameEngine::Components::AnimatorRef>(entity))
        {
            if (anim->ClipIndex == 0)
            {
                rc.SourceClipIndex = 0;
                rc.ClipTimeSeconds = 0.0f;
                TickAnimatorRef(*anim, clipStore, deltaTime, nullptr);
                return;
            }
            if (anim->ClipIndex != rc.SourceClipIndex)
            {
                rc.SourceClipIndex   = anim->ClipIndex;
                rc.ClipTimeSeconds   = anim->Time;
                rc.SourceSkeletonId  = 0; // re-resolved below from clip's source model
            }
            // Mirror the playback knobs so the editor's Animator inspector
            // (Speed, Loop, Paused) drives retarget playback the same way it
            // drives the non-retarget AnimationSystem path.
            rc.Speed  = anim->Speed;
            rc.Loop   = anim->IsLooping();
            rc.Paused = anim->IsPaused();
            TickAnimatorRef(*anim, clipStore, deltaTime, ClaimClipPlaybackEvents(world, entity));
            rc.ClipTimeSeconds = anim->Time;
            tickedFromAnimatorRef = true;
        }

        if (rc.SourceClipIndex == 0 || sref.skeletonId == 0 || sref.runtimeId == 0) return;
        if (rc.Map.IsNull()) return;

        // Phase 8 LOD selection. Defaults to Full unless the component
        // overrides; a distance/on-screen signal could plug in here from the
        // GPU visibility pipeline if retarget cost ever warrants it.
        ::GameEngine::Components::HumanoidRetargetLOD lod =
            ::GameEngine::Components::HumanoidRetargetLOD::Full;
        if (rc.LODOverrideEnabled)
            lod = rc.LODOverride;
        else if (!rc.IKEnabled)
            lod = ::GameEngine::Components::HumanoidRetargetLOD::FKOnly;

        auto clip = clipStore.Get(rc.SourceClipIndex);
        if (!clip) return;

        auto* tgtSkel = skStore.Get(sref.skeletonId);
        if (!tgtSkel || tgtSkel->BoneCount == 0) return;

        // Time advance. AnimatorRef already ran TickAnimatorRef above.
        if (!tickedFromAnimatorRef && !rc.Paused)
        {
            const float frameSeconds = std::isfinite(deltaTime) ? std::max(0.0f, deltaTime) : 0.0f;
            const float speed = std::isfinite(rc.Speed) ? std::max(0.0f, rc.Speed) : 0.0f;
            const float time = std::isfinite(rc.ClipTimeSeconds) ? rc.ClipTimeSeconds : 0.0f;
            double advancedTime = static_cast<double>(time) + static_cast<double>(frameSeconds) * speed;
            const float duration = clip->GetDuration();
            if (std::isfinite(duration) && duration > 0.0f)
            {
                advancedTime = rc.Loop ? WrapClipTime(advancedTime, 0.0f, duration)
                                       : std::min(advancedTime, static_cast<double>(duration));
            }
            rc.ClipTimeSeconds = static_cast<float>(std::min(advancedTime,
                static_cast<double>(std::numeric_limits<float>::max())));
        }

        // Mirror the advanced time back to AnimatorRef so the timeline UI,
        // scripting layer, and any non-retarget observer sees playback
        // progress. AnimationSystem skips this entity (HasComponent guard),
        // so without this AnimatorRef.Time would stay frozen at bootstrap.
        if (auto* anim = world.GetComponentForWrite<::GameEngine::Components::AnimatorRef>(entity))
            anim->Time = rc.ClipTimeSeconds;

        auto& entry = m_Characters[sref.runtimeId];
        const bool mapChanged = (entry.MapGUID != rc.Map.ToGuid());
        if (mapChanged)
        {
            entry.MapGUID = rc.Map.ToGuid();
            entry.Map = nullptr;
            entry.SourceRig = nullptr;
            entry.TargetRig = nullptr;
            entry.MapDirty = true;
            entry.CpuNode.reset();
            entry.CpuNodeBuilt = false;
        }
        entry.TargetRuntimeId = sref.runtimeId;
        entry.TargetSkeletonId = sref.skeletonId;

        // PoseHold short-circuit. The cached SkeletonRuntimeState already
        // holds last frame's CompactSkinMatrices; the rasterizer reads the
        // existing palette for free. Only count the character in the LOD
        // distribution and bail. The transition-back case (PoseHold -> any
        // active level) is handled below by clearing LastLOD so the next
        // frame falls through to a full evaluate even if the level changed.
        ++stats.TotalCharacters;
        if (lod == ::GameEngine::Components::HumanoidRetargetLOD::PoseHold)
        {
            ++stats.LODPoseHoldCount;
            entry.LastLOD = lod;
            m_FramePaletteInputs.push_back(entry.EvaluatedInputs);
            return;
        }

        if (!entry.Map)
        {
            entry.Map = ResolveMap(rc.Map.ToGuid());
            if (!entry.Map) return;
        }
        // Retry rig resolution every frame while either side is null.
        // Pre-fix this only ran once inside the `if (!entry.Map)` block, so
        // a transient AssetManager miss on the very first frame after
        // bootstrap left both rig pointers null permanently — silently
        // freezing the entity at bind pose. Now we retry every frame; once
        // the bootstrap registers the rigs (see AnimationSystem auto-
        // bootstrap fixes), the lookup eventually succeeds and the system
        // self-heals without needing a re-bootstrap.
        if (!entry.SourceRig)
            entry.SourceRig = ResolveModelRig(entry.Map->SourceModelRef());
        if (!entry.TargetRig)
            entry.TargetRig = ResolveModelRig(entry.Map->TargetModelRef());
        if (!entry.SourceRig || !entry.TargetRig)
        {
            // Rig load is async-friendly — return and retry next frame. The
            // RetargetDiag-gated warning surfaces persistent failures (a
            // model with no humanoid rig, or one not loaded yet).
            if (IsRetargetDiagEnabled())
            {
                static thread_local FastHashSet<uint32> s_LoggedRigFail;
                if (s_LoggedRigFail.insert(sref.runtimeId).second)
                {
                    Logger::Log::Warning(
                        "[RetargetDiag] rt={} rig resolve failed src={} tgt={} mapValid={}",
                        sref.runtimeId,
                        entry.SourceRig ? "OK" : "NULL",
                        entry.TargetRig ? "OK" : "NULL",
                        entry.Map ? "OK" : "NULL");
                }
            }
            return;
        }

        uint32 desiredSrcId = 0;
        const bool modelSource = clip->NamesSourceModel() ||
                                 GetAssetTypeFromExtension(clip->GetPath().extension().string()) == AssetType::Model;
        if (modelSource)
        {
            auto found = std::find_if(m_FrameSources.begin(), m_FrameSources.end(),
                                      [&](const SourceResolution& source)
                                      { return source.Clip.get() == clip.get(); });
            if (found == m_FrameSources.end())
            {
                const auto resolved = ResolveSourceSkeleton(m_AssetManager, *clip, m_ClipModelLookups);
                m_FrameSources.push_back({clip, resolved.SkeletonId, resolved.Pending});
                found = std::prev(m_FrameSources.end());
            }
            desiredSrcId = found->SkeletonId;
            if (desiredSrcId != 0)
                entry.SourceUnusableLogged = false;
            else if (!found->Pending && !entry.SourceUnusableLogged)
            {
                entry.SourceUnusableLogged = true;
                // A clip that names its model by GUID alone is named by the GUID's text.
                const AssetReference& named = clip->GetSourceModel();
                const std::string sourceName = !clip->NamesSourceModel() ? PathToUtf8(clip->GetPath())
                                               : named.path.empty()      ? named.guid.ToString()
                                                                         : named.path;
                Logger::Log::Warning(
                    "[HumanoidRetargetSystem] rt={} cannot read a source skeleton from animation "
                    "model '{}' (missing, not a model, or imported without a skeleton); the "
                    "character holds its last pose until that model resolves",
                    sref.runtimeId, sourceName);
            }
        }
        else
            desiredSrcId = rc.SourceSkeletonId ? rc.SourceSkeletonId : sref.skeletonId;
        auto* srcSkel = skStore.Get(desiredSrcId);
        rc.SourceSkeletonId = srcSkel ? desiredSrcId : 0;
        if (!srcSkel)
            return;
        if (entry.SourceSkeletonId != desiredSrcId)
        {
            entry.SourceSkeletonId = desiredSrcId;
            entry.CpuNodeBuilt = false; // force rebuild against new source
        }

        // Capture live crossfade inputs for both the GPU params and the CPU
        // fallback path; the outgoing clip reference stays alive through the
        // character's iteration.
        std::shared_ptr<Animation::AnimationClip> blendPrevClipRef;
        const Animation::AnimationClip* blendPrevClip = nullptr;
        uint32 blendPrevClipIndex = 0;
        float32 blendPrevTime = 0.0f;
        float32 blendAlpha = 0.0f;
        if (auto* anim = world.GetComponent<::GameEngine::Components::AnimatorRef>(entity))
        {
            if (anim->IsBlending())
            {
                if (auto prev = clipStore.Get(anim->PrevClipIndex))
                {
                    blendPrevClipRef = std::move(prev);
                    blendPrevClip = blendPrevClipRef.get();
                    blendPrevClipIndex = anim->PrevClipIndex;
                    blendPrevTime = anim->PrevTime;
                    blendAlpha = anim->BlendAlpha();
                }
            }
        }

        (void)retargetFeat;

        // CPU evaluation through RetargetNode.
        if (!entry.CpuNode)
            entry.CpuNode = std::make_unique<AAnim::RetargetNode>();

        auto* tgtSkelMut = skStore.Get(sref.skeletonId);
        if (!tgtSkelMut) return;

        if (!entry.CpuNodeBuilt || entry.MapDirty)
        {
            // Configure: source provider is bound per-frame before Evaluate;
            // rigs + map come from cached pointers. Build sets up bake-rewrite
            // and chain dispatch tables.
            entry.CpuNode->Configure(/*source=*/nullptr,
                                     entry.SourceRig, entry.TargetRig, entry.Map);
            entry.CpuNodeBuilt = entry.CpuNode->Build(*srcSkel, *tgtSkelMut);
            ++entry.BuildGeneration;
            entry.MapDirty = false;
            entry.DiagBuildLogged = false;
        }
        if (!entry.CpuNodeBuilt)
        {
            if (IsRetargetDiagEnabled() && !entry.DiagBuildLogged)
            {
                entry.DiagBuildLogged = true;
                Logger::Log::Warning(
                    "[RetargetDiag] rt={} BUILD FAILED: srcSkelId={} (bones={}) tgtSkelId={} (bones={})",
                    sref.runtimeId, entry.SourceSkeletonId, srcSkel->BoneCount,
                    sref.skeletonId, tgtSkelMut->BoneCount);
            }
            return;
        }
        if (IsRetargetDiagEnabled() && !entry.DiagBuildLogged)
        {
            entry.DiagBuildLogged = true;
            const auto* node = entry.CpuNode.get();
            const size_t chainCount = node ? node->ChainCount() : 0;
            std::string chainSummary;
            for (size_t c = 0; c < chainCount && c < 8; ++c)
            {
                if (!chainSummary.empty()) chainSummary += ", ";
                chainSummary += "src=";
                chainSummary += std::to_string(node->ChainSourceBoneCount(c));
                chainSummary += "/tgt=";
                chainSummary += std::to_string(node->ChainTargetBoneCount(c));
            }
            Logger::Log::Info(
                "[RetargetDiag] rt={} BUILT: srcSkelId={} (bones={}) tgtSkelId={} (bones={}) chains={} [{}]",
                sref.runtimeId, entry.SourceSkeletonId, srcSkel->BoneCount,
                sref.skeletonId, tgtSkelMut->BoneCount,
                chainCount, chainSummary);
        }

        // Phase 2c+3a: GPU asset-load uploads (idempotent; per-asset GUID
        // cache returns immediately on hit) + atlas reservation + offset
        // publishing. Reserves a SkinPaletteAtlas slot here BEFORE
        // RenderExtractionSystem builds the GPUInstance data (which reads
        // runtime->AtlasPaletteOffsetBones). Marks the runtime as GPU-handled
        // so SkinningUploadSystem skips its CPU upload of the same slot.
        // GPU upload + atlas reservation. Reserve is sequential — the
        // SkinPaletteAtlas allocator is non-atomic and the q.Each iteration
        // is single-threaded; switching to Parallel would corrupt offsets.
        // With the CPU path forced, no dispatch writes a reserved slot, so the
        // character reserves none and SkinningUploadSystem uploads its palette.
        if (m_GPUStore && m_RenderServices && !cpuOnly)
        {
            auto* runtime = skStore.GetRuntime(sref.runtimeId);
            if (runtime)
            {
                // FBX-imported skeletons sometimes carry SkinJointCount=0 and
                // an empty JointNodes — treat that as "joint == bone" identity
                // mapping with BoneCount palette entries (matches the CPU
                // BuildPoseToSkinMatrices fallback). Upload + Reserve must
                // both use this corrected count or the GPU writes 0 joints
                // into a slot reserved for BoneCount, leaving the mesh at
                // bind pose.
                const uint32_t skinJointCount = (tgtSkelMut->SkinJointCount > 0)
                    ? tgtSkelMut->SkinJointCount : tgtSkelMut->BoneCount;

                const uint32_t rigPairIdx = m_GPUStore->EnsureRigPairUploaded(
                    rc.Map.ToGuid(), *entry.CpuNode, *srcSkel, *tgtSkelMut, skinJointCount);
                const uint32_t clipIdx = rigPairIdx != kRetargetInvalidIndex
                    ? m_GPUStore->EnsureClipUploaded(clip->GetGUID(), *clip)
                    : kRetargetInvalidIndex;
                // A crossfade's outgoing clip, blended on the GPU as the CPU
                // path blends it above. An upload failure drops the blend, not
                // the character.
                const uint32_t prevClipIdx = (clipIdx != kRetargetInvalidIndex && blendPrevClip)
                    ? m_GPUStore->EnsureClipUploaded(blendPrevClip->GetGUID(), *blendPrevClip)
                    : kRetargetInvalidIndex;

                // Only call atlas.Reserve once both uploads succeeded — a
                // failed upload (asset error) doesn't burn an atlas slot
                // every frame.
                if (rigPairIdx != kRetargetInvalidIndex && clipIdx != kRetargetInvalidIndex)
                {
                    auto& atlas = m_RenderServices->GetSkinPaletteAtlas();
                    const uint32_t paletteOffset = atlas.Reserve(skinJointCount);

                    if (paletteOffset != UINT32_MAX)
                    {
                        runtime->SetAtlasPaletteOffset(paletteOffset);
                        m_GPUStore->RegisterHandledRuntime(sref.runtimeId);

                        GPURetargetCharacterParams cp{};
                        cp.rigPairHeaderIdx = rigPairIdx;
                        cp.clipHeaderIdx    = clipIdx;
                        cp.clipTime         = rc.ClipTimeSeconds;
                        cp.paletteOffset    = paletteOffset;
                        if (prevClipIdx != kRetargetInvalidIndex)
                        {
                            cp.prevClipHeaderIdx = prevClipIdx;
                            cp.prevClipTime      = blendPrevTime;
                            cp.blendAlpha        = blendAlpha;
                        }
                        m_GpuCharParams.push_back(cp);
                    }
                    else
                    {
                        // Refused: retire the offset to the identity block so
                        // this frame renders bind pose. Keeping the previous
                        // value would skin the entity with whichever runtime
                        // now owns that slot.
                        runtime->SetAtlasPaletteOffset(
                            SkinPaletteAtlas::kIdentityPaletteOffsetBones);
                    }
                }
            }
        }

        // Skip CPU sampling, retarget evaluation and palette emit when the GPU writes this character's palette.
        // Build above still runs: EnsureRigPairUploaded reads its state.
        const bool gpuOwnsAtlas = m_GPUStore && !cpuOnly &&
                                   m_GPUStore->IsRetargetGPUHandled(sref.runtimeId);
        if (!gpuOwnsAtlas)
        {
            const auto sampleStart = std::chrono::steady_clock::now();
            SampleAnimationPose(*srcSkel, clip.get(),
                                m_ChannelBones.GetOrBind(desiredSrcId, rc.SourceClipIndex, *srcSkel, *clip).Bones,
                                rc.ClipTimeSeconds, nullptr, nullptr, m_SourceSampleWorkspace);
            if (blendPrevClip)
            {
                SampleAnimationPose(*srcSkel, blendPrevClip,
                                    m_ChannelBones.GetOrBind(desiredSrcId, blendPrevClipIndex, *srcSkel, *blendPrevClip).Bones,
                                    blendPrevTime, nullptr, nullptr, m_BlendFromWorkspace);
                BlendLocalPoses(m_SourceSampleWorkspace, m_BlendFromWorkspace, blendAlpha);
            }
            stats.CpuSampleNanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - sampleStart).count());

            // Reuse m_SourcePose across characters and frames so the CPU path
            // asks for no heap memory once warmed up.
            WorkspaceToAnimationPose(m_SourceSampleWorkspace, srcSkel->BoneCount, m_SourcePose);
            StoredPoseProvider provider(m_SourcePose);

            // Reuse the per-CharacterEntry PoseStack + OutLocalPose across frames.
            AAnim::PoseStack& scratch = entry.ScratchStack;
            scratch.Reserve(std::max(srcSkel->BoneCount, tgtSkelMut->BoneCount));

            AAnim::EvaluationContext ctx;
            ctx.SourceSkeleton = srcSkel;
            ctx.TargetSkeleton = tgtSkelMut;
            ctx.ScratchStack   = &scratch;
            ctx.DeltaTime      = deltaTime;

            AAnim::AnimationPose& outLocal = entry.OutLocalPose;
            outLocal.Resize(tgtSkelMut->BoneCount);

            // Bind the live source provider without clobbering the cached Build
            // state (Configure resets m_Built=false; SetSourceProvider rebinds
            // only the pointer).
            entry.CpuNode->SetSourceProvider(&provider);

            const auto evalStart = std::chrono::steady_clock::now();
            entry.CpuNode->Evaluate(ctx, outLocal);
            entry.CpuNode->SetSourceProvider(nullptr);
            stats.CpuEvaluateNanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - evalStart).count());

            auto* runtime = skStore.GetRuntime(sref.runtimeId);
            if (!runtime)
            {
                if (IsRetargetDiagEnabled() && !entry.DiagEvalLogged)
                {
                    entry.DiagEvalLogged = true;
                    Logger::Log::Warning(
                        "[RetargetDiag] rt={} EVAL: skStore.GetRuntime returned null — palette write skipped",
                        sref.runtimeId);
                }
                return;
            }

            if (IsRetargetDiagEnabled() && !entry.DiagEvalLogged)
            {
                entry.DiagEvalLogged = true;
                float maxRotDelta = 0.0f;
                float maxTransMag = 0.0f;
                uint32_t firstNonIdentBone = UINT32_MAX;
                for (uint32 b = 0; b < outLocal.BoneCount; ++b)
                {
                    const auto& q = outLocal.Rotations[b].GetGLM();
                    const float r = std::max({std::fabs(q.x), std::fabs(q.y), std::fabs(q.z)});
                    const auto& p = outLocal.Positions[b];
                    const float t = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
                    if (r > maxRotDelta) maxRotDelta = r;
                    if (t > maxTransMag) maxTransMag = t;
                    if (firstNonIdentBone == UINT32_MAX && (r > 1e-4f || t > 1e-4f))
                        firstNonIdentBone = b;
                }
                Logger::Log::Info(
                    "[RetargetDiag] rt={} EVAL: outLocal bones={} maxRotDelta={:.4f} maxTransMag={:.4f} firstNonIdentBone={}",
                    sref.runtimeId, outLocal.BoneCount, maxRotDelta, maxTransMag,
                    firstNonIdentBone == UINT32_MAX ? -1 : static_cast<int>(firstNonIdentBone));
            }

            const auto paletteStart = std::chrono::steady_clock::now();
            EmitSkinMatricesFromPose(*tgtSkelMut, outLocal,
                                      runtime->CompactSkinMatrices, m_TargetPoseWorkspace);
            stats.CpuPaletteEmitNanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - paletteStart).count());
        }

        switch (lod)
        {
        case ::GameEngine::Components::HumanoidRetargetLOD::Full:
            ++stats.LODFullCount;
            break;
        case ::GameEngine::Components::HumanoidRetargetLOD::NoOps:
            ++stats.LODNoOpsCount;
            break;
        case ::GameEngine::Components::HumanoidRetargetLOD::FKOnly:
            ++stats.LODFKOnlyCount;
            break;
        case ::GameEngine::Components::HumanoidRetargetLOD::PoseHold:
            // Already handled above.
            break;
        }
        entry.LastLOD = lod;
        entry.EvaluatedInputs = PaletteInputs{
            sref.runtimeId,
            sref.skeletonId,
            entry.SourceSkeletonId,
            entry.BuildGeneration,
            entry.MapGUID,
            clip.get(),
            rc.SourceClipIndex,
            std::bit_cast<uint32>(rc.ClipTimeSeconds),
            blendPrevClip,
            blendPrevClipIndex,
            std::bit_cast<uint32>(blendPrevTime),
            std::bit_cast<uint32>(blendAlpha),
            lod};
        m_FramePaletteInputs.push_back(entry.EvaluatedInputs);
    });

    (void)frameStart;
    WriteFrameStats(stats);

    // Idle-recompute-elision: report palette content only when this update's
    // input records differ from the last update's (m_LastPaletteInputs
    // contract in the header). The retarget evaluation reads no IK targets or
    // other transforms, so a paused character compares equal and the
    // depth-derived passes settle.
    if (m_FramePaletteInputs != m_LastPaletteInputs)
    {
        m_LastPaletteInputs.swap(m_FramePaletteInputs);
        if (m_RenderServices)
            m_RenderServices->NotifySkinPaletteContentChanged(world.GetWorldId());
    }

    // Append this system instance's per-frame character params to the GPU
    // data store. Multiple HumanoidRetargetSystem instances (main scene
    // wave + each thumbnail world's TickThumbnailSystems) contribute
    // additively into a single shared dispatch. RetargetGPUDataStore
    // clears the list at BeginFrame, then each instance appends; replacing
    // would race (last-writer wins, others get bind pose -> staggering).
    if (m_GPUStore)
        m_GPUStore->AppendCharacterParams(m_GpuCharParams);

    if (!m_FirstFrameLogged && !m_Characters.empty())
    {
        Logger::Log::Info("[HumanoidRetargetSystem] First retargeted frame: characters={} cpuOnly={}",
                          static_cast<unsigned>(m_Characters.size()), cpuOnly ? 1 : 0);
        m_FirstFrameLogged = true;
    }
}

// ===== Test Hooks Implementations =====
namespace TestHooks
{

namespace
{

// The evaluation of both hooks, with the source clip's channel bones bound by the caller.
bool EvaluateBoundForTest(const AAnim::RetargetMap& map,
                          const AAnim::HumanoidRig& sourceRig,
                          const AAnim::HumanoidRig& targetRig,
                          uint32 sourceClipIndex,
                          uint32 sourceSkeletonId,
                          uint32 targetSkeletonId,
                          uint32 targetRuntimeId,
                          float32 clipTime,
                          std::span<const uint32> sourceChannelBones)
{
    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();

    auto clip = clipStore.Get(sourceClipIndex);
    auto* srcSkel = skStore.Get(sourceSkeletonId);
    auto* tgtSkel = skStore.Get(targetSkeletonId);
    auto* runtime = skStore.GetRuntime(targetRuntimeId);
    if (!clip || !srcSkel || !tgtSkel || !runtime) return false;

    static AAnim::PoseSampleWorkspace s_SrcWs;
    static AAnim::PoseSampleWorkspace s_TgtWs;

    SampleAnimationPose(*srcSkel, clip.get(), sourceChannelBones, clipTime, nullptr, nullptr, s_SrcWs);

    AAnim::AnimationPose sourcePose;
    WorkspaceToAnimationPose(s_SrcWs, srcSkel->BoneCount, sourcePose);
    StoredPoseProvider provider(sourcePose);

    AAnim::RetargetNode node;
    node.Configure(&provider, &sourceRig, &targetRig, &map);
    if (!node.Build(*srcSkel, *tgtSkel)) return false;

    AAnim::PoseStack scratch;
    scratch.Reserve(std::max(srcSkel->BoneCount, tgtSkel->BoneCount));

    AAnim::EvaluationContext ctx;
    ctx.SourceSkeleton = srcSkel;
    ctx.TargetSkeleton = tgtSkel;
    ctx.ScratchStack   = &scratch;
    ctx.DeltaTime      = 0.0f;

    AAnim::AnimationPose outLocal;
    outLocal.Resize(tgtSkel->BoneCount);
    node.Evaluate(ctx, outLocal);

    EmitSkinMatricesFromPose(*tgtSkel, outLocal, runtime->CompactSkinMatrices, s_TgtWs);
    return true;
}

} // namespace

bool RunCPUEvaluateForTest(const AAnim::RetargetMap& map,
                           const AAnim::HumanoidRig& sourceRig,
                           const AAnim::HumanoidRig& targetRig,
                           uint32 sourceClipIndex,
                           uint32 sourceSkeletonId,
                           uint32 targetSkeletonId,
                           uint32 targetRuntimeId,
                           float32 clipTime)
{
    auto clip = ClipStore::Instance().Get(sourceClipIndex);
    auto* srcSkel = SkeletonStore::Instance().Get(sourceSkeletonId);
    if (!clip || !srcSkel) return false;
    return EvaluateBoundForTest(map, sourceRig, targetRig, sourceClipIndex, sourceSkeletonId, targetSkeletonId,
                                targetRuntimeId, clipTime, AAnim::BindClipChannels(*srcSkel, *clip).Bones);
}

bool RunCPUEvaluateAtLODForTest(const AAnim::RetargetMap& map,
                                const AAnim::HumanoidRig& sourceRig,
                                const AAnim::HumanoidRig& targetRig,
                                uint32 sourceClipIndex,
                                uint32 sourceSkeletonId,
                                uint32 targetSkeletonId,
                                uint32 targetRuntimeId,
                                float32 clipTime,
                                ::GameEngine::Components::HumanoidRetargetLOD lodLevel,
                                std::span<const uint32> sourceChannelBones)
{
    using LOD = ::GameEngine::Components::HumanoidRetargetLOD;
    if (lodLevel == LOD::PoseHold)
    {
        // Honor the contract: caller wants PoseHold; do no work and report
        // success. Existing CompactSkinMatrices stay resident.
        auto* runtime = SkeletonStore::Instance().GetRuntime(targetRuntimeId);
        return runtime != nullptr;
    }
    return EvaluateBoundForTest(map, sourceRig, targetRig, sourceClipIndex, sourceSkeletonId, targetSkeletonId,
                                targetRuntimeId, clipTime, sourceChannelBones);
}

} // namespace TestHooks

} } // namespace GameEngine::Engine::Renderer
