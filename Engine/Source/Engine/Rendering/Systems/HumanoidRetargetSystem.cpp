#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"

#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/ECSTemplates.h"

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"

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
#include "Engine/Rendering/ClipMorphWeights.h"
#include "Engine/Rendering/HumanoidRetargetDetail.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Engine/Rendering/RetargetRenderFeature.h"
#include "Engine/Rendering/RetargetSubmission.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/Playback/WorldPlayback.h"

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "AssetCore/GUID.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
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

HumanoidRetargetSystem::HumanoidRetargetSystem(RenderServices* renderServices,
                                               std::shared_ptr<PairRetargetMaps> pairMaps)
    : m_RenderServices(renderServices), m_Resolver(std::move(pairMaps))
{
    // AssetManager is fetched lazily on first Update so headless test paths
    // that don't initialize EngineCore can still use the TestHooks seam.
}

HumanoidRetargetSystem::~HumanoidRetargetSystem() = default;

::GameEngine::Components::HumanoidRetargetLOD
HumanoidRetargetSystem::GetLastLODForRuntime(uint32 runtimeId) const
{
    auto it = m_Characters.find(runtimeId);
    if (it == m_Characters.end())
        return ::GameEngine::Components::HumanoidRetargetLOD::Full;
    return it->second.LastLOD;
}

void HumanoidRetargetSystem::DrainHotReloadEvents()
{
    RetargetSourceResolver::Reloads reloads;
    if (!m_Resolver.TakeReloads(reloads))
        return;

    // Drop cached pointers and force per-character rebuild on the next
    // Update tick. Update runs this drain before its per-character loop, on
    // the same thread, so no entry is read while its pointers change; the
    // event callbacks only queue GUIDs under the resolver's lock.
    if (reloads.ProfileReloaded)
    {
        // The resolver emptied its rig cache, which keeps the characters' rigs alive.
        for (auto& [_, entry] : m_Characters)
            entry.Bindings.InvalidateAll();
    }

    // An edited rig file drops the rigs that the characters' maps name.
    std::vector<const AAnim::RetargetMap*> mapsInUse;
    if (!reloads.RigFiles.empty())
        for (const auto& [_, entry] : m_Characters)
            for (const RetargetBindings::Binding& binding : entry.Bindings.Entries())
                if (binding.Map)
                    mapsInUse.push_back(binding.Map.get());
    std::vector<const AAnim::HumanoidRig*> dropped;
    m_Resolver.ApplyReloads(reloads, mapsInUse, dropped);
    if (dropped.empty() && reloads.Maps.empty())
        return;

    // The events also cover an asset leaving memory (unloaded or destroyed); one that comes back is a new
    // object under the same GUID. Only the characters that use a dropped map or rig re-resolve on the next tick.
    for (auto& [_, entry] : m_Characters)
        entry.Bindings.Invalidate(dropped, reloads.Maps);
}

void HumanoidRetargetSystem::HoldLastPose(CharacterEntry& entry, uint32 runtimeId)
{
    // The held pose has the inputs of the last evaluated one, so a still scene settles.
    m_FramePaletteInputs.push_back(entry.EvaluatedInputs);
    // On the CPU path the runtime keeps its last palette and SkinningUploadSystem draws it.
    if (!entry.HasHeldGpuParams || !m_GPUStore || !m_RenderServices)
        return;
    auto* runtime = SkeletonStore::Instance().GetRuntime(runtimeId);
    if (!runtime)
        return;
    // A clear of the store's clips left the held header indices naming other words. The runtime's CPU palette is
    // not the held pose, so the held clips pack again. When they cannot, the hold falls to the CPU path, which draws
    // the palette that the runtime holds.
    if (entry.HeldClipGeneration != m_GPUStore->GetClipGeneration() && !PackHeldClipsAgain(entry))
    {
        entry.HasHeldGpuParams = false;
        return;
    }
    const uint32_t paletteOffset = m_RenderServices->GetSkinPaletteAtlas().Reserve(runtimeId, entry.HeldGpuParams.paletteJointCount);
    if (paletteOffset == UINT32_MAX)
    {
        runtime->SetAtlasPaletteOffset(SkinPaletteAtlas::kIdentityPaletteOffsetBones);
        return;
    }
    runtime->SetAtlasPaletteOffset(paletteOffset);
    m_GPUStore->RegisterHandledRuntime(runtimeId);
    GPURetargetCharacterParams held = entry.HeldGpuParams;
    held.paletteOffset = paletteOffset;
    m_GpuCharParams.push_back(held);
}

bool HumanoidRetargetSystem::PackHeldClipsAgain(CharacterEntry& entry)
{
    auto& skStore = SkeletonStore::Instance();
    const auto* source = skStore.Get(entry.HeldSourceSkeletonId);
    const SharedPtr<AnimationClip> clip = ClipStore::Instance().Get(entry.HeldClipIndex);
    if (!source || !clip)
        return false;
    const uint64 sourceStamp = skStore.GetSkeletonWriteStamp(entry.HeldSourceSkeletonId);
    GPURetargetCharacterParams& held = entry.HeldGpuParams;
    // The rig pair packs again from the node of the binding that evaluated it.
    const RetargetRigPairKey& pair = entry.HeldRigPair;
    const auto* target = skStore.Get(pair.TargetSkeletonId);
    const auto bindings = entry.Bindings.Entries();
    const auto binding = std::find_if(bindings.begin(), bindings.end(), [&pair](const RetargetBindings::Binding& b) {
        return b.Node && b.Map && b.Map->BuildStamp() == pair.MapStamp && b.RigsHash == pair.RigsHash &&
               b.SourceSkeletonId == pair.SourceSkeletonId;
    });
    if (!target || binding == bindings.end())
        return false;
    const uint32_t skinJointCount = target->SkinJointCount > 0 ? target->SkinJointCount : target->BoneCount;
    held.rigPairHeaderIdx = m_GPUStore->EnsureRigPairUploaded(pair, *binding->Node, *target, skinJointCount);
    if (held.rigPairHeaderIdx == kRetargetInvalidIndex)
        return false;
    held.clipHeaderIdx =
        m_GPUStore->EnsureClipUploaded(clip->GetGUID(), *clip, entry.HeldSourceSkeletonId, sourceStamp, *source);
    if (held.clipHeaderIdx == kRetargetInvalidIndex)
        return false;
    // As at the evaluation, a fade's outgoing clip that packs nothing drops the blend, not the character.
    if (held.prevClipHeaderIdx != kRetargetInvalidIndex)
    {
        const SharedPtr<AnimationClip> prev = ClipStore::Instance().Get(entry.HeldPrevClipIndex);
        held.prevClipHeaderIdx = prev ? m_GPUStore->EnsureClipUploaded(prev->GetGUID(), *prev, entry.HeldSourceSkeletonId,
                                                                       sourceStamp, *source)
                                      : kRetargetInvalidIndex;
    }
    entry.HeldClipGeneration = m_GPUStore->GetClipGeneration();
    return true;
}

RetargetRigPairKey HumanoidRetargetSystem::RigPairKey(const RetargetBindings::Binding& binding, uint32 sourceSkeletonId,
                                                      uint32 targetSkeletonId)
{
    auto& skeletons = SkeletonStore::Instance();
    return {binding.MapGUID,
            sourceSkeletonId,
            skeletons.GetSkeletonWriteStamp(sourceSkeletonId),
            targetSkeletonId,
            skeletons.GetSkeletonWriteStamp(targetSkeletonId),
            binding.Map->BuildStamp(),
            binding.RigsHash};
}

void HumanoidRetargetSystem::ApplyFaceRows(ECS::World& world)
{
    for (const FaceRow& row : m_FaceRows)
    {
        if (row.Morph)
        {
            MorphTargetWeights weights = *row.Morph;
            ApplyClipMorphWeights(world, row.Entity, m_MorphTargets, row.ClipIndex, *row.Clip, row.Time,
                                  row.MeshRenderer, &weights);
        }
        if (row.MovesParts)
            ApplyClipMorphWeightsToParts(world, m_MorphGroups.PartsOf(row.RuntimeId), m_MorphTargets, row.ClipIndex,
                                         *row.Clip, row.Time);
    }
    // The rows hold no clip between updates.
    m_FaceRows.clear();
}

uint32 HumanoidRetargetSystem::BindCharacterPart(ECS::World& world, WorldPlayback& playback, ECS::EntityHandle entity,
                                                 HumanoidRetargeterComponent& rc)
{
    auto& clipStore = ClipStore::Instance();
    using ::GameEngine::Components::AnimatorRef;
    // AnimatorRef is the source of truth when the entity has one: its clip selection is copied, and the source rig
    // re-resolves when the clip changes. The playback knobs are mirrored so the Animator inspector (Speed, Loop,
    // Paused) drives retarget playback as it drives the AnimationSystem route.
    AnimatorRef state;
    const AnimatorRef* anim = world.GetComponent<AnimatorRef>(entity);
    if (anim != nullptr)
    {
        if (anim->ClipIndex == 0)
        {
            rc.SourceClipIndex = 0;
            rc.ClipAnchorSeconds = 0.0f;
            return kNoCharacterPart;
        }
        if (anim->ClipIndex != rc.SourceClipIndex)
        {
            rc.SourceClipIndex = anim->ClipIndex;
            rc.SourceSkeletonId = 0; // re-resolved below from clip's source model
        }
        rc.Speed = anim->Speed;
        rc.Loop = anim->IsLooping();
        rc.Paused = anim->IsPaused();
        state = *anim;
    }
    else
    {
        // A retargeter with no AnimatorRef plays its own clip: its fields are the part's key and its anchor.
        state = Playback::RetargeterState(rc);
    }
    const SharedPtr<AnimationClip> clip = clipStore.Get(state.ClipIndex);
    if (!clip)
        return kNoCharacterPart;
    const uint32 partIndex = playback.Apply(entity, state, PlaybackRoute::Retarget, clip->GetDuration(), clipStore);
    playback.Part(partIndex).RetargeterClip = anim == nullptr;
    return partIndex;
}

void HumanoidRetargetSystem::CollectCharacterEvents(ECS::World& world, const WorldPlayback& playback,
                                                    ECS::EntityHandle entity, const PartPlayback& part, bool blending)
{
    // Leave the event claim to a playing part.
    if (part.Applied.IsPaused())
        return;
    Animation::AnimationEventCollector* events = ClaimClipPlaybackEvents(world, entity, part.Applied);
    if (events == nullptr)
        return;
    auto& clipStore = ClipStore::Instance();
    const float32 blendAlpha = blending ? playback.TimeOf(part.Fade, PlaybackRoute::Retarget) /
                                              part.Applied.BlendDuration
                                        : 1.0f;
    // A clip fires while its weight in the frame's pose is above 0: the outgoing clip until the fade ends, the
    // incoming one from the fade's first frame.
    Animation::PlaybackStep step;
    if (blending && playback.StepOf(part.PrevClip, PlaybackRoute::Retarget, step))
        if (const SharedPtr<AnimationClip> previous = clipStore.Get(part.Applied.PrevClipIndex))
            Animation::CollectCrossedEvents(previous->GetEventTrack(), step, *events);
    if (blendAlpha > 0.0f && playback.StepOf(part.Clip, PlaybackRoute::Retarget, step))
        if (const SharedPtr<AnimationClip> clip = clipStore.Get(part.Applied.ClipIndex))
            Animation::CollectCrossedEvents(clip->GetEventTrack(), step, *events);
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
    if (m_AssetManager && !m_Resolver.IsAttached())
        m_Resolver.AttachAssetEvents(*m_AssetManager);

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

    // Prune CharacterEntry rows whose target runtime is gone, or whose runtime id another body holds: the store reuses
    // freed ids at the frame start, and a held pose must not reach the new body. The SkeletonRef removal hook
    // (RenderWorldHooks.cpp) frees the runtime itself.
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
            if (skStore.GetRuntime(runtimeId) == nullptr ||
                skStore.GetRuntimeGeneration(runtimeId) != it->second.RuntimeGeneration)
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
    struct EndResolverUpdate
    {
        RetargetSourceResolver& Resolver;
        ~EndResolverUpdate() { Resolver.EndUpdate(); }
    } endResolverUpdate{m_Resolver};
    m_Resolver.BeginUpdate();
    ++m_UpdateCount;
    m_FramePaletteInputs.clear();

    // Per-frame collector for GPU character params, reused across updates.
    // Populated inside the q.Each lambda for every GPU-handled character and
    // flushed to the data store once after the loop.
    m_GpuCharParams.clear();

    // The retarget route of the world's playback: each character's part is brought up to its AnimatorRef (or, with no
    // AnimatorRef, to the retargeter's own playback fields), then the route's clocks advance once. AnimationSystem
    // skips the entities that carry a HumanoidRetargeterComponent, so no clock advances twice. The update writes no
    // AnimatorRef: the clip time is the clock's.
    WorldPlayback& playback = WorldPlayback::Acquire(world);
    playback.BeginVisit(PlaybackRoute::Retarget);
    m_CharacterParts.clear();
    m_FaceRows.clear();
    auto q = world.Query<ECS::Write<HumanoidRetargeterComponent>, ECS::Read<SkeletonRef>,
                         ECS::Optional<MeshRenderer>, ECS::Optional<MorphTargetWeights>>();
    const size_t rows = q.Count();
    m_CharacterParts.reserve(rows);
    m_FaceRows.reserve(rows);
    playback.ReserveParts(PlaybackRoute::Retarget, static_cast<uint32>(rows));
    q.Each([&](ECS::EntityHandle entity, HumanoidRetargeterComponent& rc, const SkeletonRef&, const MeshRenderer*,
               const MorphTargetWeights*) {
        m_CharacterParts.push_back(BindCharacterPart(world, playback, entity, rc));
    });
    playback.HoldUnvisited(PlaybackRoute::Retarget);
    playback.Clocks(PlaybackRoute::Retarget).Advance(static_cast<float64>(deltaTime));
    // With no morph part in the world this reads one count.
    m_MorphGroups.Refresh(world);

    size_t characterRow = 0;
    q.Each([&](ECS::EntityHandle entity, HumanoidRetargeterComponent& rc, const SkeletonRef& sref,
               const MeshRenderer* meshRenderer, const MorphTargetWeights* morph) {
        const uint32 partIndex = m_CharacterParts[characterRow++];
        if (partIndex == kNoCharacterPart)
            return;
        PartPlayback& part = playback.Part(partIndex);
        const PartTimes times = playback.TimesOf(part);
        const bool blending = WorldPlayback::IsBlending(part, times);
        const float32 clipTime = times.Clip;
        if (world.HasComponent<::GameEngine::Components::AnimatorRef>(entity))
            CollectCharacterEvents(world, playback, entity, part, blending);
        playback.ReleaseEndedFade(part);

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


        auto& entry = m_Characters[sref.runtimeId];
        entry.TargetRuntimeId = sref.runtimeId;
        entry.TargetSkeletonId = sref.skeletonId;
        entry.RuntimeGeneration = skStore.GetRuntimeGeneration(sref.runtimeId);

        // PoseHold evaluates nothing and draws the last evaluated pose. The atlas is per frame, so on the GPU path
        // the held dispatch writes that pose again into a new slot. The first frame at another level evaluates.
        ++stats.TotalCharacters;
        if (lod == ::GameEngine::Components::HumanoidRetargetLOD::PoseHold)
        {
            ++stats.LODPoseHoldCount;
            entry.LastLOD = lod;
            HoldLastPose(entry, sref.runtimeId);
            return;
        }

        // A clip that names no animation model keeps the source the character holds, or plays on its own skeleton.
        using ClipSource = RetargetSourceResolver::ClipSource;
        const ClipSource current = m_Resolver.ResolveClipSource(
            clip, ClipSource{rc.SourceSkeletonId ? rc.SourceSkeletonId : sref.skeletonId, {}}, entry.Bindings,
            sref.runtimeId);
        const auto* srcSkel = skStore.Get(current.SkeletonId);
        rc.SourceSkeletonId = srcSkel ? current.SkeletonId : 0;
        // A clip plays directly when it plays on the character's skeleton as it is: a clip of the character's own
        // model, or one whose channels all find their own bones there and whose model rests those bones at the same
        // places. A clip that names no model is compared with the source that the character holds. A clip whose model
        // has no skeleton needs only the bones. A missing model gives no places to compare, and a model that loads
        // decides nothing yet.
        using ClipModelState = RetargetSourceResolver::ClipModelState;
        const auto playsDirectly = [&](uint32 sourceSkeletonId, uint32 clipIndex, const AAnim::AnimationClip& played) {
            const ClipModelState model = m_Resolver.GetClipModelState(played);
            const auto* placesOf = model == ClipModelState::Ready || model == ClipModelState::NoModel
                                       ? skStore.Get(sourceSkeletonId)
                                       : nullptr;
            return sourceSkeletonId == sref.skeletonId ||
                   (model != ClipModelState::Loading && model != ClipModelState::Missing &&
                    m_ChannelBones.PlaysDirectly(sref.skeletonId, clipIndex, *tgtSkel, played, sourceSkeletonId,
                                                 placesOf,
                                                 placesOf ? m_Resolver.TargetHipsBone(rc.Map.ToGuid(), sref.skeletonId,
                                                                                      *tgtSkel)
                                                          : UINT32_MAX));
        };
        const bool currentDirect = playsDirectly(current.SkeletonId, rc.SourceClipIndex, *clip);
        // A clip whose animation model loads or is missing, or a retargeted clip whose model has no skeleton, draws
        // the last pose. A direct clip needs neither its animation model nor a map.
        if (!srcSkel && !currentDirect)
        {
            HoldLastPose(entry, sref.runtimeId);
            return;
        }

        // Capture live crossfade inputs for both the GPU params and the CPU
        // fallback path; the outgoing clip reference stays alive through the
        // character's iteration.
        std::shared_ptr<Animation::AnimationClip> blendPrevClipRef;
        const Animation::AnimationClip* blendPrevClip = nullptr;
        uint32 blendPrevClipIndex = 0;
        float32 blendPrevTime = 0.0f;
        float32 blendAlpha = 0.0f;
        if (blending)
        {
            if (auto prev = clipStore.Get(part.Applied.PrevClipIndex))
            {
                blendPrevClipRef = std::move(prev);
                blendPrevClip = blendPrevClipRef.get();
                blendPrevClipIndex = part.Applied.PrevClipIndex;
                blendPrevTime = times.PrevClip;
                blendAlpha = times.Fade / part.Applied.BlendDuration;
            }
        }

        // Each source keeps its binding after its clips stop, so a fade from it, or a return to it, builds nothing.
        const GUID componentMap = rc.Map.ToGuid();
        RetargetBindings::Binding* currentBinding = nullptr;
        if (!currentDirect)
        {
            currentBinding = &entry.Bindings.Acquire(componentMap, current, m_UpdateCount);
            // A binding that cannot evaluate yet (its map file loads) starts no clip on another rig: the character
            // draws its last pose until the map is there.
            if (!entry.Bindings.Prepare(*currentBinding, m_Resolver, componentMap, current, *srcSkel, *tgtSkel,
                                        entry.TargetSkeletonId, sref.runtimeId))
            {
                HoldLastPose(entry, sref.runtimeId);
                return;
            }
        }
        // A direct clip samples on the target skeleton, a retargeted clip on its source skeleton.
        const Animation::SkeletonData* sampleSkel = currentDirect ? tgtSkel : srcSkel;
        const uint32 sampleSkelId = currentDirect ? sref.skeletonId : current.SkeletonId;

        // The outgoing clip of a fade samples by its own rule. Two direct clips blend their poses on the target
        // skeleton, and two retargeted clips of one source skeleton blend their source poses. Two other sides share
        // no sample space: each side gives its target pose and the two target poses blend. A clip that names no model
        // shares the incoming clip's source.
        const Animation::SkeletonData* prevSampleSkel = sampleSkel;
        uint32 prevSampleSkelId = sampleSkelId;
        bool outgoingDirect = currentDirect;
        bool crossSourceFade = false;
        RetargetBindings::Binding* outgoingBinding = nullptr;
        if (blendPrevClip)
        {
            const ClipSource outgoing =
                m_Resolver.ResolveClipSource(blendPrevClipRef, current, entry.Bindings, sref.runtimeId);
            outgoingDirect = playsDirectly(outgoing.SkeletonId, blendPrevClipIndex, *blendPrevClip);
            prevSampleSkelId = outgoingDirect ? sref.skeletonId : outgoing.SkeletonId;
            prevSampleSkel = outgoingDirect ? tgtSkel : skStore.Get(outgoing.SkeletonId);
            if (!prevSampleSkel)
            {
                HoldLastPose(entry, sref.runtimeId);
                return;
            }
            crossSourceFade =
                outgoingDirect != currentDirect || (!currentDirect && outgoing.SkeletonId != current.SkeletonId);
            if (crossSourceFade && !outgoingDirect)
            {
                outgoingBinding = &entry.Bindings.Acquire(componentMap, outgoing, m_UpdateCount);
                if (!entry.Bindings.Prepare(*outgoingBinding, m_Resolver, componentMap, outgoing, *prevSampleSkel,
                                            *tgtSkel, entry.TargetSkeletonId, sref.runtimeId))
                {
                    HoldLastPose(entry, sref.runtimeId);
                    return;
                }
                // An Acquire can move the bindings: find the binding of the incoming clip again.
                if (currentBinding)
                    currentBinding = &entry.Bindings.Acquire(componentMap, current, m_UpdateCount);
            }
        }

        // The body is evaluated in this update, on the GPU or the CPU below: the face follows the incoming clip at
        // the same time, as on AnimationSystem. A row with no shapes, or a clip with no shape channel, adds nothing.
        // A runtime that the store does not have gets no palette on either path, so its face holds too.
        const SkeletonRuntimeState* runtimeState = skStore.GetRuntime(sref.runtimeId);
        if (runtimeState && (morph || !m_MorphGroups.PartsOf(sref.runtimeId).empty()) &&
            m_MorphTargets.DrivesShapes(rc.SourceClipIndex, *clip))
        {
            if (entry.FaceRowUpdate == m_UpdateCount)
                m_FaceRows[entry.FaceRow].MovesParts = false;
            entry.FaceRowUpdate = m_UpdateCount;
            entry.FaceRow = static_cast<uint32>(m_FaceRows.size());
            m_FaceRows.push_back(
                {entity, sref.runtimeId, rc.SourceClipIndex, clip, clipTime, meshRenderer, morph, true});
        }

        // GPU upload + atlas reservation. Reserves a SkinPaletteAtlas slot here BEFORE
        // RenderExtractionSystem builds the GPUInstance data (which reads
        // runtime->AtlasPaletteOffsetBones). Marks the runtime as GPU-handled
        // so SkinningUploadSystem skips its CPU upload of the same slot.
        // Reserve is sequential — the SkinPaletteAtlas allocator is non-atomic and the q.Each iteration
        // is single-threaded; switching to Parallel would corrupt offsets.
        // With the CPU path forced, no dispatch writes a reserved slot, so the
        // character reserves none and SkinningUploadSystem uploads its palette.
        // So does a character whose runtime a bone socket watches: the CPU evaluation copies the watched bones. A Pose
        // runtime has no palette for the dispatch to write. The kernel blends a fade in one source space, so a fade
        // between two source skeletons is evaluated on the CPU while it lasts. The kernel turns only rig bones and the
        // bones that follow them by name, and moves only the hips, so a direct clip samples on the CPU. A pair with
        // more bones than the kernel holds packs no rig pair, so its characters are evaluated on the CPU.
        const bool watched = runtimeState && !runtimeState->WatchedBones.empty();
        const bool hasPalette = skStore.GetRuntimeKind(sref.runtimeId) == SkeletonRuntimeKind::Skin;
        const bool playsDirect = currentDirect && !crossSourceFade;
        if (m_GPUStore && m_RenderServices && !cpuOnly && !watched && hasPalette && !crossSourceFade && !currentDirect)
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
                const uint32_t skinJointCount = (tgtSkel->SkinJointCount > 0)
                    ? tgtSkel->SkinJointCount : tgtSkel->BoneCount;

                const uint64 sourceStamp = skStore.GetSkeletonWriteStamp(current.SkeletonId);
                const RetargetRigPairKey pairKey = RigPairKey(*currentBinding, current.SkeletonId, sref.skeletonId);
                const uint32_t rigPairIdx =
                    m_GPUStore->EnsureRigPairUploaded(pairKey, *currentBinding->Node, *tgtSkel, skinJointCount);
                const uint32_t clipIdx = rigPairIdx != kRetargetInvalidIndex
                    ? m_GPUStore->EnsureClipUploaded(clip->GetGUID(), *clip, current.SkeletonId, sourceStamp, *srcSkel)
                    : kRetargetInvalidIndex;
                // A crossfade's outgoing clip, blended on the GPU as the CPU
                // path blends it above. An upload failure drops the blend, not
                // the character.
                const uint32_t prevClipIdx = (clipIdx != kRetargetInvalidIndex && blendPrevClip)
                    ? m_GPUStore->EnsureClipUploaded(blendPrevClip->GetGUID(), *blendPrevClip, current.SkeletonId,
                                                     sourceStamp, *srcSkel)
                    : kRetargetInvalidIndex;

                // Only call atlas.Reserve once both uploads succeeded — a
                // failed upload (asset error) doesn't burn an atlas slot
                // every frame.
                if (rigPairIdx != kRetargetInvalidIndex && clipIdx != kRetargetInvalidIndex)
                {
                    auto& atlas = m_RenderServices->GetSkinPaletteAtlas();
                    const uint32_t paletteOffset = atlas.Reserve(sref.runtimeId, skinJointCount);

                    if (paletteOffset != UINT32_MAX)
                    {
                        runtime->SetAtlasPaletteOffset(paletteOffset);
                        m_GPUStore->RegisterHandledRuntime(sref.runtimeId);

                        GPURetargetCharacterParams cp{};
                        cp.rigPairHeaderIdx = rigPairIdx;
                        cp.clipHeaderIdx    = clipIdx;
                        cp.clipTime         = clipTime;
                        cp.paletteOffset    = paletteOffset;
                        cp.paletteJointCount = skinJointCount;
                        if (prevClipIdx != kRetargetInvalidIndex)
                        {
                            cp.prevClipHeaderIdx = prevClipIdx;
                            cp.prevClipTime      = blendPrevTime;
                            cp.blendAlpha        = blendAlpha;
                        }
                        m_GpuCharParams.push_back(cp);
                        entry.HeldGpuParams = cp;
                        entry.HasHeldGpuParams = true;
                        entry.HeldClipIndex = rc.SourceClipIndex;
                        entry.HeldPrevClipIndex = blendPrevClipIndex;
                        entry.HeldSourceSkeletonId = current.SkeletonId;
                        entry.HeldRigPair = pairKey;
                        entry.HeldClipGeneration = m_GPUStore->GetClipGeneration();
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
            const auto& channelBones = m_ChannelBones.GetOrBind(sampleSkelId, rc.SourceClipIndex, *sampleSkel, *clip);
            SampleLocalAnimationPose(*sampleSkel, clip.get(), channelBones.Bones, clipTime, m_SourceSampleWorkspace);
            if (blendPrevClip)
                SampleLocalAnimationPose(*prevSampleSkel, blendPrevClip,
                                         m_ChannelBones.GetOrBind(prevSampleSkelId, blendPrevClipIndex, *prevSampleSkel,
                                                                  *blendPrevClip).Bones,
                                         blendPrevTime, m_BlendFromWorkspace);
            if (blendPrevClip && !crossSourceFade)
                BlendLocalPoses(m_SourceSampleWorkspace, m_BlendFromWorkspace, blendAlpha);
            stats.CpuSampleNanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - sampleStart).count());
        }
        // A direct clip, alone or in a fade with another direct clip, gives the palette that AnimationSystem gives on
        // the CPU: the same calls on the same sampled pose.
        if (!gpuOwnsAtlas && playsDirect)
        {
            entry.HasHeldGpuParams = false;
            auto* runtime = skStore.GetRuntime(sref.runtimeId);
            if (!runtime)
                return;
            const auto paletteStart = std::chrono::steady_clock::now();
            AAnim::BuildPoseToSkinMatrices(*tgtSkel, nullptr, skStore.WriteRuntimePalette(sref.runtimeId),
                                           m_SourceSampleWorkspace);
            CopyWatchedBones(*tgtSkel, m_SourceSampleWorkspace, *runtime);
            stats.CpuPaletteEmitNanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - paletteStart).count());
        }
        else if (!gpuOwnsAtlas)
        {
            const auto evalStart = std::chrono::steady_clock::now();
            entry.HasHeldGpuParams = false;
            // Each side gives its target pose: a retargeted side through its binding, a direct side as sampled. Here
            // a direct side is one side of a fade, so one pose holds it.
            const AAnim::AnimationPose* outLocalPtr = &m_DirectPose;
            if (currentDirect)
                WorkspaceToAnimationPose(m_SourceSampleWorkspace, tgtSkel->BoneCount, m_DirectPose);
            else
            {
                RetargetBindings::Evaluate(*currentBinding, m_SourceSampleWorkspace, *srcSkel, *tgtSkel, deltaTime,
                                           m_SourcePose, entry.ScratchStack);
                outLocalPtr = &currentBinding->OutLocalPose;
            }
            if (crossSourceFade)
            {
                const AAnim::AnimationPose* outgoingPose = &m_DirectPose;
                if (outgoingDirect)
                    WorkspaceToAnimationPose(m_BlendFromWorkspace, tgtSkel->BoneCount, m_DirectPose);
                else
                {
                    RetargetBindings::Evaluate(*outgoingBinding, m_BlendFromWorkspace, *prevSampleSkel, *tgtSkel,
                                               deltaTime, m_SourcePose, entry.ScratchStack);
                    outgoingPose = &outgoingBinding->OutLocalPose;
                }
                AAnim::AnimationPose::Blend(*outgoingPose, *outLocalPtr, Math::Clamp01(blendAlpha), entry.OutLocalPose);
                outLocalPtr = &entry.OutLocalPose;
            }
            const AAnim::AnimationPose& outLocal = *outLocalPtr;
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
            AAnim::EmitSkinMatricesFromAnimationPose(*tgtSkel, outLocal, skStore.WriteRuntimePalette(sref.runtimeId),
                                                     m_TargetPoseWorkspace);
            CopyWatchedBones(*tgtSkel, m_TargetPoseWorkspace, *runtime);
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
            sampleSkelId,
            entry.Bindings.BuildGeneration(),
            currentBinding ? currentBinding->MapGUID : GUID(),
            clip.get(),
            rc.SourceClipIndex,
            std::bit_cast<uint32>(clipTime),
            blendPrevClip,
            blendPrevClipIndex,
            std::bit_cast<uint32>(blendPrevTime),
            std::bit_cast<uint32>(blendAlpha),
            lod};
        m_FramePaletteInputs.push_back(entry.EvaluatedInputs);
    });
    ApplyFaceRows(world);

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

    SampleLocalAnimationPose(*srcSkel, clip.get(), sourceChannelBones, clipTime, s_SrcWs);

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

    AAnim::EmitSkinMatricesFromAnimationPose(*tgtSkel, outLocal, &runtime->CompactSkinMatrices.Write(), s_TgtWs);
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
