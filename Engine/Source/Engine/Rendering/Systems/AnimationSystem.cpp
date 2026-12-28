#include "ECSModules/Rendering/Systems/AnimationSystem.h"

#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/ECSTemplates.h"

#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Hierarchy.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Mathematics/MatrixOps.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/AnimationEventDispatch.h"
#include "Engine/Rendering/ClipMorphWeights.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/Playback/WorldPlayback.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Logger/Logger.h"

#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonProfile.h"

#include "AssetCore/PathNormalization.h"
#include "Core/Engine.h"
#include "Types/FlatSet.h"
#include "Types/Fnv1a.h"
#include "Mathematics/Interpolation.h"
#include "Platform/Environment.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <filesystem>
#include <fstream>
#include <cmath>
#include <mutex>
#include <span>
#include <system_error>

namespace GameEngine { namespace Engine::Renderer {

using namespace GameEngine::Components;

namespace {

// Returns the humanoid rig that the model with `modelGuid` publishes under its derived rig GUID. Loads the
// model if it is not resident. Null if the model has no humanoid rig.
std::shared_ptr<const Animation::HumanoidRig> ResolveModelRig(AssetManager& assetManager,
                                                              const GUID& modelGuid)
{
    if (modelGuid.IsNull())
        return nullptr;
    if (auto rig = ModelAsset::FindPublishedHumanoidRig(assetManager, modelGuid))
        return rig;
    auto model = std::dynamic_pointer_cast<ModelAsset>(
        assetManager.LoadAssetAsync(modelGuid, AssetLoadPriority::High).get());
    if (!model || model->GetState() != AssetState::Loaded)
        return nullptr;
    return model->GetHumanoidRig();
}

bool IsTransformAnimPath(AnimPath path)
{
    return path == AnimPath::Translation || path == AnimPath::Rotation || path == AnimPath::Scale;
}

// The file name of the model a skeleton came from, for a warning.
std::string ModelNameOf(uint32 skeletonId, const SkeletonData& skeleton)
{
    return skeleton.SourceModelPath.empty() ? "skeleton " + std::to_string(skeletonId)
                                            : PathToUtf8(skeleton.SourceModelPath.filename());
}

// One line per skeleton that the GPU animation path cannot hold, naming its model.
// Once per process: the scene's animation system and the model thumbnail's each
// route the skeleton, on their own threads.
void WarnSkeletonOverGPULimitsOnce(uint32 skeletonId, const SkeletonData& skeleton)
{
    static std::mutex s_WarnedMutex;
    static FlatSet<uint32> s_WarnedSkeletons;
    {
        std::lock_guard<std::mutex> lock(s_WarnedMutex);
        if (!s_WarnedSkeletons.Insert(skeletonId))
            return;
    }
    Logger::Log::Warning(
        "Skeleton of '{}' needs {} GPU bones (joints and their ancestors) and {} levels; the GPU animation "
        "path holds {} and {}, so it animates on the CPU path. Split the rig under those counts, or accept "
        "CPU sampling.",
        ModelNameOf(skeletonId, skeleton), skeleton.JointClosure.size(), skeleton.JointClosureLevelCount(),
        GPUAnimationDataStore::kMaxBones, GPUAnimationDataStore::kMaxHierarchyLevels);
}

// One line per process when a frame asks the GPU animation path for more bodies than its instance ring holds.
void WarnGPUInstancesOverMaximumOnce(size_t askedCount, uint32 maxCount)
{
    static std::atomic<bool> s_Warned{false};
    if (s_Warned.exchange(true, std::memory_order_relaxed))
        return;
    Logger::Log::Warning(
        "At least {} animated bodies ask for GPU skinning in one frame; the GPU animation path holds {} a frame, "
        "so the others animate on the CPU path at a higher CPU cost. Bodies off-screen count, in every world "
        "that updates in the frame. Animate fewer bodies at once to keep them all on the GPU.",
        askedCount, maxCount);
}

constexpr size_t kMissingBoneNamesShown = 5;

// One line for a clip with channels that find no bone in the rig it plays on (SkeletonData::BoneOfChannel).
// The caller marks the pair as attempted, so the line comes once per clip and rig.
void WarnClipChannelsMissFromRig(const std::filesystem::path& clipPath, uint32 skeletonId,
                                 const SkeletonData& skeleton, const std::vector<const AnimChannel*>& missing,
                                 uint32 channelsPlayed)
{
    const std::string clip = PathToUtf8(clipPath.filename());
    const std::string model = ModelNameOf(skeletonId, skeleton);
    std::vector<std::string_view> names;
    for (const AnimChannel* channel : missing)
        if (names.size() < kMissingBoneNamesShown && !channel->targetName.empty()
            && std::ranges::find(names, channel->targetName) == names.end())
            names.push_back(channel->targetName);
    if (channelsPlayed == 0)
    {
        const std::string_view match = names.empty() ? "finds no bone in" : "shares no bone name with";
        Logger::Log::Warning(
            "Clip '{}' {} the rig of '{}', so the character stays in its bind pose. Give both models a humanoid rig, "
            "or play a clip made for this rig.",
            clip, match, model);
        return;
    }
    const std::string firstNames = names.empty() ? std::string() : " (first: " + Join(names, ", ") + ")";
    Logger::Log::Warning(
        "Clip '{}': {} of its {} bone channels find no bone in the rig of '{}'{}, so they do not play and the rest "
        "of the clip plays. Give both models a humanoid rig, or play a clip made for this rig.",
        clip, missing.size(), missing.size() + channelsPlayed, model, firstNames);
}

// Logs one missing-channels warning when direct playback stays active and marks the pair attempted.
void FallbackMissingChannels(FastHashSet<uint64>& bootstrapAttempted,
                             uint64 key,
                             bool structuralMismatchSeen,
                             const std::filesystem::path& clipPath,
                             uint32 skeletonId,
                             const SkeletonData& skeleton,
                             const std::vector<const AnimChannel*>& channelsMissing,
                             uint32 channelsPlayed)
{
    if (!structuralMismatchSeen && !channelsMissing.empty())
        WarnClipChannelsMissFromRig(clipPath, skeletonId, skeleton, channelsMissing, channelsPlayed);
    bootstrapAttempted.insert(key);
}

// True when any missing channel targets a bone mapped to a humanoid role on `sourceRig`.
bool AnyMissingChannelIsHumanoidRole(const Animation::HumanoidRig& sourceRig,
                                     const std::vector<const AnimChannel*>& channelsMissing)
{
    for (const AnimChannel* channel : channelsMissing)
    {
        for (const auto& mapping : sourceRig.BoneMap())
        {
            if (mapping.Canonical == Animation::HumanBone::None)
                continue;
            if (!channel->targetName.empty() && !mapping.SourceBoneName.empty())
            {
                if (mapping.SourceBoneName == channel->targetName)
                    return true;
                continue;
            }
            if (channel->targetNameId != 0 && !mapping.SourceBoneName.empty())
            {
                if (HashStringId(mapping.SourceBoneName) == channel->targetNameId)
                    return true;
                continue;
            }
            if (channel->boneIndex != UINT32_MAX && mapping.CachedSourceIndex == channel->boneIndex)
                return true;
        }
    }
    return false;
}

// The humanoid rig of a model without a wait: the rig it published, else the rig of the resident model. A model that
// is not resident is asked to load and `loading` is set.
std::shared_ptr<const Animation::HumanoidRig> FindModelRigWithoutWaiting(AssetManager& assetManager,
                                                                         const GUID& modelGuid, bool& loading)
{
    if (modelGuid.IsNull())
        return nullptr;
    if (auto rig = ModelAsset::FindPublishedHumanoidRig(assetManager, modelGuid))
        return rig;
    const AssetRequestResult request = assetManager.GetAssetOrRequestLoad(modelGuid, AssetLoadPriority::High);
    const auto* model = dynamic_cast<const ModelAsset*>(request.Instance.get());
    loading = loading || request.State == AssetRequestState::Loading || (model && !model->IsLoaded());
    return model && model->IsLoaded() ? model->GetHumanoidRig() : nullptr;
}

enum class BonePlaces : uint8
{
    Same,    // the clip plays directly
    Other,   // the clip needs the retarget
    Loading, // a model loads: ask again on a later update
};

// Whether the model `sourceModelGuid` rests the bones that `clip` keys at the places of `target`, by
// Animation::HaveSameBonePlaces with the hips of the target's rig, as HumanoidRetargetSystem judges each later clip.
// Other only when both models have a humanoid rig. Never waits on a load.
BonePlaces JudgeBonePlaces(AssetManager& assetManager, const GUID& sourceModelGuid, const GUID& targetModelGuid,
                           const SkeletonData& target, const AnimationClip& clip)
{
    if (sourceModelGuid.IsNull() || targetModelGuid.IsNull())
        return BonePlaces::Same;
    // The target's rig comes first: a character with none (an animal, a door) loads no other model for this answer.
    bool loading = false;
    const auto targetRig = FindModelRigWithoutWaiting(assetManager, targetModelGuid, loading);
    if (!targetRig)
        return loading ? BonePlaces::Loading : BonePlaces::Same;
    const AssetRequestResult request = assetManager.GetAssetOrRequestLoad(sourceModelGuid, AssetLoadPriority::High);
    if (request.State == AssetRequestState::Loading)
        return BonePlaces::Loading;
    const auto* model = dynamic_cast<const ModelAsset*>(request.Instance.get());
    if (!model)
        return BonePlaces::Same;
    if (!model->IsLoaded())
        return BonePlaces::Loading;
    const SkeletonData* source = model->GetSkeletonId() != 0 ? SkeletonStore::Instance().Get(model->GetSkeletonId())
                                                             : nullptr;
    if (!source)
        return BonePlaces::Same;
    if (!ModelAsset::FindPublishedHumanoidRig(assetManager, sourceModelGuid) && !model->GetHumanoidRig())
        return BonePlaces::Same;
    return Animation::HaveSameBonePlaces(target, *source, clip, targetRig->HipsBone(target)) ? BonePlaces::Same
                                                                                             : BonePlaces::Other;
}

// The component that retargets the clip `clipIndex` through `map`, from `clipTime` on.
HumanoidRetargeterComponent MakeRetargeter(const GUID& map, uint32 clipIndex, uint32 sourceSkeletonId, float32 clipTime)
{
    HumanoidRetargeterComponent component;
    component.Map.Set(map);
    component.SourceClipIndex = clipIndex;
    component.SourceSkeletonId = sourceSkeletonId;
    component.ClipAnchorSeconds = clipTime;
    component.Speed = 1.0f;
    component.Loop = true;
    return component;
}

// One update only. A collision can cost one more workgroup. Only equal shader inputs can share the output.
struct DispatchedPoses
{
    struct Entry
    {
        uint32 Skeleton;
        uint32 Clip;
        uint32 TimeBits;
        uint32 RuntimeId;
    };
    static constexpr size_t kCapacity = 256;
    std::array<Entry, kCapacity> Entries;
    std::bitset<kCapacity> Occupied;

    uint32 Submit(GPUAnimationDataStore& store, SkinPaletteAtlas& atlas, uint32 runtimeId,
                  const GPUAnimInstance& pose)
    {
        const uint32 timeBits = std::bit_cast<uint32>(pose.time);
        const auto pair = Hashing::HashCombine(pose.skeletonGPUIndex, pose.clipGPUIndex);
        const size_t index = Hashing::PcgHash32(timeBits ^ static_cast<uint32>(pair)) % kCapacity;
        Entry& entry = Entries[index];
        if (Occupied[index] && entry.Skeleton == pose.skeletonGPUIndex && entry.Clip == pose.clipGPUIndex &&
            entry.TimeBits == timeBits)
        {
            const uint32 shared = atlas.ShareReservation(entry.RuntimeId, runtimeId);
            if (shared != UINT32_MAX)
                return shared;
        }

        store.AddInstance(pose, runtimeId);
        entry = {pose.skeletonGPUIndex, pose.clipGPUIndex, timeBits, runtimeId};
        Occupied[index] = true;
        return pose.atlasOutputOffset;
    }
};

} // anonymous namespace

void AnimationSystem::CollectRow(WorldPlayback& playback, ECS::EntityHandle entity,
                                 const AnimatorRef& anim, const SkeletonRef& sref,
                                 const Components::MeshRenderer* meshRenderer, const Components::MorphTargetWeights* morph,
                                 const Components::Animator* animator, const Components::Parent* parent, bool retargeted)
{
    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();
    if (sref.skeletonId == 0) return;
    if (sref.runtimeId == 0)
    {
        // A clip on a model instance with no runtime asks the resolver to create one at the next frame start.
        if (anim.ClipIndex != 0)
            skStore.RequestRuntimeDemandCheck();
        return;
    }
    FrameRuntime& frame = m_FrameRuntimes[sref.runtimeId];
    if (anim.ClipIndex == 0)
        return;
    frame.Played = true;
    if (retargeted)
        return; // HumanoidRetargetSystem plays this row in a later wave.

    // Sibling meshes usually play the same clip. Retain the last successful lookup during this
    // update only. A missing clip or skeleton must not erase the pose from an earlier valid row.
    auto* skel = skStore.Get(sref.skeletonId);
    if (!skel || skel->BoneCount == 0) return;
    if (!frame.Clip || frame.ClipIndex != anim.ClipIndex)
    {
        auto clip = clipStore.Get(anim.ClipIndex);
        if (!clip)
            return;
        frame.Clip = std::move(clip);
        frame.ClipIndex = anim.ClipIndex;
    }

    // The last playable part supplies the shared pose. A later part with no clip cannot replace it.
    frame.Last.Entity = entity;
    PlayingRow& row = m_PlayingRows.emplace_back();
    row.Part = playback.Apply(entity, anim, PlaybackRoute::Clip, frame.Clip->GetDuration(), clipStore);
    row.Entity = entity;
    row.SkeletonId = sref.skeletonId;
    row.RuntimeId = sref.runtimeId;
    row.Skeleton = skel;
    row.Clip = frame.Clip;
    row.ClipIndex = frame.ClipIndex;
    row.MeshRenderer = meshRenderer;
    row.Morph = morph;
    row.Animator = animator;
    row.Parent = parent;
}

void AnimationSystem::PlayRow(ECS::World& world, WorldPlayback& playback, PlayingRow& row)
{
    PartPlayback& part = playback.Part(row.Part);
    const AnimatorRef& state = part.Applied;
    FrameRuntime& frame = m_FrameRuntimes[row.RuntimeId];

    // Leave the event claim to a playing part. A paused seek still updates morphs and the pose.
    // A clip fires while its weight in the frame's pose is above 0: the outgoing clip until the fade ends, the
    // incoming one from the fade's first frame.
    Animation::AnimationEventCollector* events =
        state.IsPaused() ? nullptr : frame.EventOwner.Claim(world, row.Entity, state, row.Animator, row.Parent);
    // All parts keep their clocks and retire their fades, even when only a sibling needs a pose.
    const bool suppliesPose = frame.Last.Entity == row.Entity;
    if (!suppliesPose && !events && !row.Morph)
    {
        playback.ReleaseEndedFade(part);
        return;
    }
    const PartTimes times = playback.TimesOf(part);
    const bool blending = WorldPlayback::IsBlending(part, times);
    const float32 blendAlpha = blending ? times.Fade / state.BlendDuration : 1.0f;
    if (events != nullptr)
    {
        Animation::PlaybackStep step;
        if (blending && playback.StepOf(part.PrevClip, PlaybackRoute::Clip, step))
            if (const SharedPtr<AnimationClip> previous = ClipStore::Instance().Get(state.PrevClipIndex))
                Animation::CollectCrossedEvents(previous->GetEventTrack(), step, *events);
        if (blendAlpha > 0.0f && playback.StepOf(part.Clip, PlaybackRoute::Clip, step))
            Animation::CollectCrossedEvents(row.Clip->GetEventTrack(), step, *events);
    }
    playback.ReleaseEndedFade(part);

    // Morph weights hard-cut to the incoming clip. Dual-sample lerp is
    // skeletal locals only. The weights change on a copy, which is written back only on a change.
    if (row.Morph)
    {
        Components::MorphTargetWeights weights = *row.Morph;
        ApplyClipMorphWeights(world, row.Entity, m_MorphTargets, row.ClipIndex, *row.Clip, times.Clip,
                              row.MeshRenderer, &weights);
    }

    if (!suppliesPose)
        return;
    WorkItem& item = frame.Last;
    item.SkeletonId = row.SkeletonId;
    item.RuntimeId = row.RuntimeId;
    item.ClipIndex = state.ClipIndex;
    item.Time = times.Clip;
    item.CachedSkeleton = row.Skeleton;
    item.PrevClipIndex = blending ? state.PrevClipIndex : 0u;
    item.PrevTime = times.PrevClip;
    item.BlendAlpha = blendAlpha;
}

void AnimationSystem::Update(ECS::World& world, float32 deltaTime) {
    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();

    // Phase 1 (sequential): bind each part to its clocks, advance the clocks once, then collect the work items. The
    // update writes no AnimatorRef. ApplyClipMorphWeights writes only weights that change.
    m_WorkItems.clear();
    m_PlayingRows.clear();
    WorldPlayback& playback = WorldPlayback::Acquire(world);
    playback.BeginVisit(PlaybackRoute::Clip);
    auto q = world.Query<ECS::Read<AnimatorRef>,
                         ECS::Read<SkeletonRef>,
                         ECS::Optional<Components::MeshRenderer>,
                         ECS::Optional<Components::MorphTargetWeights>,
                         ECS::Optional<Components::Animator>,
                         ECS::Optional<Components::Parent>>();
    // A component lookup sees disabled components too. Keep the same nearest Animator as the parent walk.
    q.IncludeDisabled<Components::Animator, Components::Parent>();
    // Room for every row, also a row with no clip yet: a part that gains a clip in a warm world asks for no memory.
    const size_t rows = q.Count();
    m_PlayingRows.reserve(rows);
    m_WorkItems.reserve(rows);
    playback.ReserveParts(PlaybackRoute::Clip, static_cast<uint32>(rows));
    q.BatchEach([&](const ECS::EntityHandle* entities,
                    const AnimatorRef* anims,
                    const SkeletonRef* srefs,
                    const Components::MeshRenderer* meshRenderers,
                    const Components::MorphTargetWeights* morphs,
                    const Components::Animator* animators,
                    const Components::Parent* parents,
                    size_t count) {
        // All rows of a chunk have the same component set.
        const bool retargeted = count != 0 && world.HasComponent<HumanoidRetargeterComponent>(entities[0]);
        for (size_t row = 0; row < count; ++row)
            CollectRow(playback, entities[row], anims[row], srefs[row],
                       meshRenderers ? &meshRenderers[row] : nullptr, morphs ? &morphs[row] : nullptr,
                       animators ? &animators[row] : nullptr, parents ? &parents[row] : nullptr, retargeted);
    });
    playback.HoldUnvisited(PlaybackRoute::Clip);
    playback.Clocks(PlaybackRoute::Clip).Advance(static_cast<float64>(deltaTime));
    for (PlayingRow& row : m_PlayingRows)
        PlayRow(world, playback, row);
    m_PlayingRows.clear();
    // Resolve idle demand once per runtime, after every part has had the chance to play.
    // Preserve ascending runtime order for palette comparisons and GPU slot assignment.
    for (const auto& [id, frame] : m_FrameRuntimes)
    {
        if (SkeletonRuntimeState* runtime = skStore.GetRuntime(id))
        {
            if (frame.Played)
                runtime->NoClipReported = false;
            else if (!runtime->NoClipReported && skStore.GetRuntimeKind(id) == SkeletonRuntimeKind::Pose)
            {
                runtime->NoClipReported = true;
                skStore.RequestRuntimeDemandCheck();
            }
        }
        if (frame.Last.RuntimeId != 0)
            m_WorkItems.push_back(frame.Last);
    }
    m_FrameRuntimes.clear();
    std::ranges::sort(m_WorkItems, {}, &WorkItem::RuntimeId);

    // A morph part of an instance carries no AnimatorRef: the item of its instance runtime applies the clip to it. A
    // retargeted clip of the same runtime that drives the same shape writes it again later (HumanoidRetargetSystem).
    m_MorphGroups.Refresh(world);
    for (const WorkItem& item : m_WorkItems)
    {
        const std::span<const ECS::EntityHandle> parts = m_MorphGroups.PartsOf(item.RuntimeId);
        if (parts.empty())
            continue;
        if (const auto clip = clipStore.Get(item.ClipIndex))
            ApplyClipMorphWeightsToParts(world, parts, m_MorphTargets, item.ClipIndex, *clip, item.Time);
    }

    // Compares this frame's palette inputs with last frame's list, entry by entry, and writes
    // each entry that differs. It runs before the empty return, so a runtime that leaves the
    // list counts as a change; a paused animator keeps its item and compares equal.
    {
        bool paletteChanged = m_WorkItems.size() != m_LastPaletteInputs.size();
        m_LastPaletteInputs.resize(m_WorkItems.size());
        for (size_t i = 0; i < m_WorkItems.size(); ++i)
        {
            const WorkItem& item = m_WorkItems[i];
            const PaletteInputs inputs{item.RuntimeId,
                                       item.SkeletonId,
                                       item.ClipIndex,
                                       std::bit_cast<uint32>(item.Time),
                                       item.PrevClipIndex,
                                       std::bit_cast<uint32>(item.PrevTime),
                                       std::bit_cast<uint32>(item.BlendAlpha)};
            if (inputs != m_LastPaletteInputs[i])
            {
                m_LastPaletteInputs[i] = inputs;
                paletteChanged = true;
            }
        }
        if (paletteChanged && m_RenderServices)
            m_RenderServices->NotifySkinPaletteContentChanged(world.GetWorldId());
    }

    if (m_WorkItems.empty())
        return;

    // Phase 1.5: cross-rig auto-bootstrap. Detects work items where the
    // clip and skeleton don't share bone naming (the GPU path would write
    // the wrong bones; the CPU path would silently drop channels and
    // produce a mostly-T-pose). For those pairs we ask the source and target
    // models for their humanoid rigs, synthesize a default RetargetMap, and AddComponent<
    // HumanoidRetargeterComponent> on the entity. HumanoidRetargetSystem
    // (next system in the wave) then drives the entity properly.
    //
    // The work item is removed for this frame so AnimationSystem doesn't
    // also write a same-rig pose into the same skin matrices on the way
    // out. From frame N+1 forward the early-out at the top of the per-
    // entity lambda skips it because HasComponent<HumanoidRetargeter>
    // returns true.
    //
    // Every step of the phase — the content watchers, the source-set version,
    // the rig and profile lookups — goes through the engine's AssetManager, so
    // a host that never built one (a bare harness driving the system without
    // EngineCore::Initialize) has nothing to bootstrap from and skips the
    // phase instead of dereferencing a null manager. Phase 2 below still runs:
    // same-rig playback needs no assets.
    // Source the AssetManager from EngineCore, not the
    // thread-local. AnimationSystem runs on the ECS schedule wave
    // which has no ScopedThreadAssetManager active, so
    // GetThreadCurrent() returns null here and the bootstrap path
    // silently bails at `if (!assetManager) continue;` below —
    // marking (skel,clip) attempted on the way out, so subsequent
    // frames also bail with no log line. EngineCore's AssetManager
    // is canonical for the whole engine. We also push it as the
    // thread-current for this scope so any reentrant Asset::Load
    // (e.g. ResolveOrAutoImportRig synchronous get) can resolve
    // imports inline.
    if (AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager())
    {
        AssetManager::ScopedThreadAssetManager threadCtx(assetManager);
        if (!m_BootstrapWatching)
        {
            constexpr AssetType types[] = {AssetType::SkeletonProfile, AssetType::HumanoidRig, AssetType::Model,
                                           AssetType::Animation};
            for (size_t n = 0; n < m_BootstrapWatchers.size(); ++n)
                m_BootstrapWatchers[n] = AssetReloadInvalidator(
                    assetManager->GetEventDispatcher(), types[n],
                    [dirty = m_BootstrapContentDirty](const GUID&)
                    {
                        // Watcher callbacks own only a signal, never the system.
                        dirty->store(true, std::memory_order_release);
                    },
                    AssetReloadInvalidator::EventSet::ContentEvents);
            m_BootstrapWatching = true;
        }
        const auto sourceVersion = assetManager->GetSourceSetVersion();
        const auto reset = world.GetLifecycleResetGeneration();
        const uint64 mapChanges = m_PairMaps->ForgetChangedFiles(*assetManager);
        if (m_BootstrapContentDirty->exchange(false, std::memory_order_acq_rel) ||
            m_BootstrapMapChanges != mapChanges || m_BootstrapSourceVersion != sourceVersion ||
            m_BootstrapWorldId != world.GetWorldId() || m_BootstrapWorldReset != reset)
        {
            m_BootstrapAttempted.clear();
            m_BootstrapRouted.clear();
            m_PairMaps->Clear();
            m_BootstrapMapChanges = mapChanges;
            m_BootstrapSourceVersion = sourceVersion;
            m_BootstrapWorldId = world.GetWorldId();
            m_BootstrapWorldReset = reset;
        }

        struct Bootstrapped
        {
            ECS::EntityHandle Entity;
            ::GameEngine::Components::HumanoidRetargeterComponent Component;
        };
        std::vector<Bootstrapped> toAdd;
        std::vector<size_t> dropIndices; // indices into m_WorkItems to skip this frame
        std::unique_ptr<Animation::SkeletonProfile> profile;
        bool profileAttempted = false;

        for (size_t i = 0; i < m_WorkItems.size(); ++i)
        {
            const auto& item = m_WorkItems[i];
            const uint64_t key = (static_cast<uint64_t>(item.SkeletonId) << 32)
                                  | static_cast<uint64_t>(item.ClipIndex);
            if (m_BootstrapAttempted.count(key)) continue;
            if (const auto routed = m_BootstrapRouted.find(key); routed != m_BootstrapRouted.end())
            {
                toAdd.push_back({item.Entity, MakeRetargeter(routed->second.Map, item.ClipIndex,
                                                             routed->second.SourceSkeletonId, item.Time)});
                dropIndices.push_back(i);
                continue;
            }

            // IsClipSkeletonGPUSafe says only whether the GPU kernel can drive the pair. A clip made on another
            // rig whose bone names sit at the same indices passes it and still needs a retarget, so a structural
            // test decides. A clip from the skeleton's own source model needs no test.
            auto clipForBootstrap = clipStore.Get(item.ClipIndex);
            if (!clipForBootstrap) continue;
            const std::filesystem::path tgtModelPath = item.CachedSkeleton->SourceModelPath;
            // The model the clip names, else the clip asset's own file: a cached, scripted or reloaded clip names
            // none. For a clip in an FBX file both are that file.
            // A lookup through the resolver's const queries: the unknown-file mode has no effect.
            const Scene::AssetManagerSceneResolver lookup(*assetManager, assetManager->GetAssetRoot(),
                                                          Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
            const AssetReference srcModel = ResolveClipSourceModel(lookup, *clipForBootstrap);
            const std::filesystem::path srcModelPath = PathFromUtf8(srcModel.path);
            // The two paths can spell one file in different ways. So the GUIDs decide when the registry lists both
            // models, and the paths compare in the registry's key form otherwise.
            GUID tgtModelGuid;
            AssetType tgtModelType = AssetType::Unknown;
            const bool tgtListed = !tgtModelPath.empty() &&
                                   lookup.TryGetGuidAndType(tgtModelPath, tgtModelGuid, tgtModelType);
            const bool bothListed = !srcModel.guid.IsNull() && tgtListed;
            const bool sameSourceModel =
                bothListed ? tgtModelGuid == srcModel.guid
                           : !tgtModelPath.empty() && !srcModelPath.empty() &&
                                 AssetPaths::NormalizeForRegistryMap(tgtModelPath) ==
                                     AssetPaths::NormalizeForRegistryMap(srcModelPath);
            if (sameSourceModel)
            {
                m_BootstrapAttempted.insert(key);
                continue;
            }
            // A clip with no source path (a cached or scripted clip) reaches this test also when it was made for this
            // rig. A shared bone at another index, or a missing channel mapped to a humanoid role on the source rig,
            // starts the automatic retarget when both models have humanoid rigs; otherwise the pair plays directly with
            // one warning.
            const SkeletonData& skeleton = *item.CachedSkeleton;
            const Animation::ClipChannelFit fit = Animation::FitClipChannels(skeleton, *clipForBootstrap);
            // A clip whose bones sit at their own numbers plays directly unless the model it names rests them at other
            // places. While that model loads, the clip plays directly and the next update asks again.
            bool otherPlaces = false;
            if (fit.FitsBoneOrder())
            {
                const BonePlaces places =
                    srcModel.type == AssetType::Model
                        ? JudgeBonePlaces(*assetManager, srcModel.guid, tgtModelGuid, skeleton, *clipForBootstrap)
                        : BonePlaces::Same;
                if (places == BonePlaces::Loading)
                    continue;
                if (places == BonePlaces::Same)
                {
                    m_BootstrapAttempted.insert(key);
                    continue;
                }
                otherPlaces = true;
            }
            const bool structuralMismatchSeen = fit.OtherBoneOrder;
            const std::vector<const AnimChannel*>& channelsMissing = fit.ChannelsMissing;
            const uint32 channelsPlayed = fit.ChannelsPlayed;

            if (tgtModelPath.empty() || srcModelPath.empty())
            {
                if (structuralMismatchSeen)
                    Logger::Log::Warning(
                        "[AnimationSystem] auto-bootstrap: empty model path "
                        "(tgt='{}', src='{}'); skipping",
                        PathToUtf8(tgtModelPath), PathToUtf8(srcModelPath));
                FallbackMissingChannels(m_BootstrapAttempted, key, structuralMismatchSeen, srcModelPath,
                                        item.SkeletonId, skeleton, channelsMissing, channelsPlayed);
                continue;
            }

            if (!profileAttempted)
            {
                profile = LoadRuntimeHumanoidProfile(*assetManager);
                profileAttempted = true;
            }
            if (!profile)
            {
                if (structuralMismatchSeen)
                    Logger::Log::Warning("[AnimationSystem] auto-bootstrap: profile unavailable ('{}')",
                                         kRuntimeHumanoidProfilePath);
                FallbackMissingChannels(m_BootstrapAttempted, key, structuralMismatchSeen, srcModelPath,
                                        item.SkeletonId, skeleton, channelsMissing, channelsPlayed);
                continue;
            }

            // A clip that names a model this build does not hold cannot play on another rig. Said once per pair.
            if (clipForBootstrap->NamesSourceModel() && srcModel.guid.IsNull())
            {
                Logger::Log::Error(
                    "[AnimationSystem] clip '{}' plays on '{}' and needs the rig of '{}', which is not in this build. "
                    "In a game, ship that model: use it in a shipped scene or set its Ship in builds to Always. In "
                    "the Editor, the project does not hold it: restore the model.",
                    PathToUtf8(clipForBootstrap->GetPath()), PathToUtf8(tgtModelPath),
                    srcModel.path.empty() ? clipForBootstrap->GetSourceModel().guid.ToString() : srcModel.path);
                m_BootstrapAttempted.insert(key);
                continue;
            }

            // Use the read-only GUIDs from the manifest/registry when listed so packaged builds never mutate the
            // registry; fall back to ResolveAssetGuid only for an unregistered file in an authoring mount.
            if (tgtModelGuid.IsNull())
                tgtModelGuid = assetManager->ResolveAssetGuid(tgtModelPath);
            GUID srcModelGuid = srcModel.guid;
            if (srcModelGuid.IsNull())
                srcModelGuid = assetManager->ResolveAssetGuid(srcModelPath);

            // Each model publishes its rig under its derived rig GUID; no rig file is read.
            const std::shared_ptr<const Animation::HumanoidRig> tgtOwner = ResolveModelRig(*assetManager, tgtModelGuid);
            const Animation::HumanoidRig* tgtRig = tgtOwner.get();
            if (!tgtRig)
            {
                if (structuralMismatchSeen)
                    Logger::Log::Warning(
                        "[AnimationSystem] auto-bootstrap: target rig unresolved for '{}'",
                        PathToUtf8(tgtModelPath));
                FallbackMissingChannels(m_BootstrapAttempted, key, structuralMismatchSeen, srcModelPath,
                                        item.SkeletonId, skeleton, channelsMissing, channelsPlayed);
                continue;
            }
            const std::shared_ptr<const Animation::HumanoidRig> srcOwner = ResolveModelRig(*assetManager, srcModelGuid);
            const Animation::HumanoidRig* srcRig = srcOwner.get();
            if (!srcRig)
            {
                if (structuralMismatchSeen)
                    Logger::Log::Warning(
                        "[AnimationSystem] auto-bootstrap: source rig unresolved: the model '{}' has no humanoid rig",
                        PathToUtf8(srcModelPath));
                FallbackMissingChannels(m_BootstrapAttempted, key, structuralMismatchSeen, srcModelPath,
                                        item.SkeletonId, skeleton, channelsMissing, channelsPlayed);
                continue;
            }

            if (!structuralMismatchSeen && !otherPlaces && !AnyMissingChannelIsHumanoidRole(*srcRig, channelsMissing))
            {
                FallbackMissingChannels(m_BootstrapAttempted, key, structuralMismatchSeen, srcModelPath,
                                        item.SkeletonId, skeleton, channelsMissing, channelsPlayed);
                continue;
            }

            // While the map files load, the next update asks again: a worker of the wave never waits on a load.
            // Meanwhile the item writes no pose, or plays directly when its bones sit at their own numbers.
            const PairRetargetMaps::Found pairMap = m_PairMaps->FindOrBuild(
                *assetManager, {srcModelGuid, srcModelPath, tgtModelGuid, tgtModelPath}, *srcRig, *tgtRig);
            const GUID mapGuid = pairMap.Map;
            if (mapGuid.IsNull())
            {
                if (!otherPlaces)
                    dropIndices.push_back(i);
                continue;
            }

            // The component is entity-owned: snapshot restore can remove it, and the pair's answer in
            // m_BootstrapRouted adds it again. Both answers and failures are kept until a content event (also the
            // rig event of a rig that an edited rig file publishes again), a mount change or the world reset.
            Logger::Log::Info(
                "[AnimationSystem] auto-bootstrap: cross-rig detected "
                "(skeletonId={}, clipIndex={}, src='{}', tgt='{}')",
                item.SkeletonId, item.ClipIndex,
                PathToUtf8(srcModelPath), PathToUtf8(tgtModelPath));

            // Seed the component's source skeleton and make the source
            // ModelAsset resident, so the retarget system's own non-blocking
            // resolve hits on the entity's first update instead of holding the
            // character at bind pose for a frame. Its SkeletonStore
            // registration carries the bind matrices the clip is sampled
            // against; a clip that names no source model keeps this value as
            // its only source.
            uint32 sourceSkeletonId = 0;
            {
                if (!srcModelGuid.IsNull())
                {
                    auto srcModelAsset = assetManager->GetAsset(srcModelGuid);
                    if (!srcModelAsset)
                        srcModelAsset = assetManager->LoadAssetAsync(
                            srcModelGuid, AssetLoadPriority::High).get();
                    if (auto* m = dynamic_cast<ModelAsset*>(srcModelAsset.get());
                        m && m->IsLoaded())
                    {
                        sourceSkeletonId = m->GetSkeletonId();
                    }
                }
                if (sourceSkeletonId == 0)
                {
                    Logger::Log::Warning(
                        "[AnimationSystem] auto-bootstrap: no source skeleton in "
                        "animation model '{}' — the character holds its pose until "
                        "that model imports with one",
                        PathToUtf8(srcModelPath));
                }
            }

            // Stage the AddComponent<HumanoidRetargeterComponent>. Performed
            // after the work-item dispatch loop so we don't structurally
            // mutate the world while iterating.
            toAdd.push_back({item.Entity, MakeRetargeter(mapGuid, item.ClipIndex, sourceSkeletonId, item.Time)});
            dropIndices.push_back(i);
            m_BootstrapRouted.insert_or_assign(key, RoutedPair{mapGuid, sourceSkeletonId});

            Logger::Log::Info(
                "[AnimationSystem] auto-bootstrap: cross-rig clip routed via HumanoidRetargetSystem "
                "(src='{}', tgt='{}', map='{}')",
                PathToUtf8(srcModelPath), PathToUtf8(tgtModelPath),
                pairMap.File.empty() ? mapGuid.ToString() : PathToUtf8(pairMap.File));
        }

        // Drop the bootstrapped items so we don't double-write the pose
        // this frame. dropIndices is in ascending order by construction.
        for (auto it = dropIndices.rbegin(); it != dropIndices.rend(); ++it)
            m_WorkItems.erase(m_WorkItems.begin() + *it);

        // Now structurally mutate.
        for (const auto& b : toAdd)
            world.AddComponent<::GameEngine::Components::HumanoidRetargeterComponent>(
                b.Entity, b.Component);
    }

    if (m_WorkItems.empty())
        return;

    // Phase 2: GPU compute when safe; CPU sample otherwise.
    //
    // The GPU clip upload bakes `channel.boneIndex` (the clip's source-
    // skeleton index) directly into the GPU clip data, so the GPU compute
    // shader can only correctly drive a skeleton whose bone indexing
    // matches the clip's source. The CPU sample path binds each channel to
    // a bone by hashed name once a pair (`ClipChannelBonesTable`,
    // `BindClipChannels`) and skips the channels that find none, so it
    // works across rigs.
    //
    // Routing per work item: CPU when the joint closure is over the kernel's limits, or when a channel's bone by
    // SkeletonData::BoneOfChannel is not its stored bone; else GPU. The verdict is cached per pair and judged again
    // after a write of the skeleton or of the clip's channels; a skeleton the GPU store refuses samples on the CPU.
    // The body limit counts every GPU runtime in every world, including those that share a pose.
    //
    // GE_FORCE_CPU_ANIM=1 forces the CPU path globally for debugging.
    const bool forceCpu = Platform::EnvironmentSwitchEnabled("GE_FORCE_CPU_ANIM", false);
    // Without render services (a headless host) every item samples on the CPU.
    const bool gpuReady = !forceCpu && m_RenderServices && m_RenderServices->IsComputeSkinningReady();
    size_t itemsPastGpuInstanceMaximum = 0;

    static bool s_LoggedFirst = false;
    DispatchedPoses poses;

    for (const auto& item : m_WorkItems)
    {
        auto clipPtr = clipStore.Get(item.ClipIndex);
        if (!clipPtr) continue;

        // HumanoidRetargetSystem animates the entities with a HumanoidRetargeterComponent; this loop samples
        // each clip on its own rig only.

        const bool blending = item.PrevClipIndex != 0 && item.BlendAlpha < 1.0f;
        // A runtime that a bone socket watches samples on the CPU, where the watched bones are copied. A Pose runtime has
        // no palette for the GPU kernel to write, so a watched Pose runtime samples on the CPU too.
        const SkeletonRuntimeState* watchRuntime = skStore.GetRuntime(item.RuntimeId);
        const bool watched = watchRuntime && !watchRuntime->WatchedBones.empty();
        const bool hasPalette = skStore.GetRuntimeKind(item.RuntimeId) == SkeletonRuntimeKind::Skin;
        // The pose of a Pose runtime with no watched bone has no reader, so it is not sampled. Its clock, events and
        // morph weights advanced in the collection above. A watch that the resolve pass adds is seen here in its frame.
        if (!hasPalette && !watched)
            continue;
        const bool itemGpuSafe = !blending && gpuReady && !watched && hasPalette
            && IsClipSkeletonGPUSafe(item.SkeletonId, item.ClipIndex,
                                     *item.CachedSkeleton, clipPtr.get());

        if (!s_LoggedFirst) {
            Logger::Log::Info("[AnimationSystem] First animated frame: gpuReady={}, gpuSafe={}, workItems={}",
                              gpuReady ? 1 : 0, itemGpuSafe ? 1 : 0, m_WorkItems.size());
            s_LoggedFirst = true;
        }

        if (blending)
        {
            auto prev = clipStore.Get(item.PrevClipIndex);
            auto* runtime = skStore.GetRuntime(item.RuntimeId);
            if (!prev || !runtime || !item.CachedSkeleton) continue;
            SampleLocalAnimationPose(*item.CachedSkeleton, prev.get(),
                                     m_ChannelBones.GetOrBind(item.SkeletonId, item.PrevClipIndex, *item.CachedSkeleton, *prev).Bones,
                                     item.PrevTime, m_BlendFrom);
            SampleLocalAnimationPose(*item.CachedSkeleton, clipPtr.get(),
                                     m_ChannelBones.GetOrBind(item.SkeletonId, item.ClipIndex, *item.CachedSkeleton, *clipPtr).Bones,
                                     item.Time, m_Workspace);
            BlendLocalPoses(m_Workspace, m_BlendFrom, item.BlendAlpha);
            ::GameEngine::Animation::BuildPoseToSkinMatrices(
                *item.CachedSkeleton, nullptr, skStore.WriteRuntimePalette(item.RuntimeId), m_Workspace);
            CopyWatchedBones(*item.CachedSkeleton, m_Workspace, *runtime);
            m_CPUPoseSampleCount.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        const bool pastGpuInstanceMaximum = itemGpuSafe
            && m_RenderServices->GetGPUAnimationDataStore().GetSubmittedBodyCount()
                   >= m_RenderServices->GetGPUAnimationDataStore().GetMaxInstanceCount();
        itemsPastGpuInstanceMaximum += pastGpuInstanceMaximum ? 1u : 0u;
        const bool routeGpu = itemGpuSafe && !pastGpuInstanceMaximum;
        const uint32 skelGPUIdx = routeGpu ? m_RenderServices->GetGPUAnimationDataStore().EnsureSkeletonUploaded(item.SkeletonId)
                                           : GPUAnimationDataStore::kNotUploaded;
        // A route cached before a reload grew the skeleton past the limits:
        // the store refused it, so say why it now samples on the CPU.
        if (routeGpu && skelGPUIdx == GPUAnimationDataStore::kNotUploaded
            && !GPUAnimationDataStore::FitsKernelLimits(*item.CachedSkeleton))
            WarnSkeletonOverGPULimitsOnce(item.SkeletonId, *item.CachedSkeleton);
        if (skelGPUIdx != GPUAnimationDataStore::kNotUploaded)
        {
            // Uploaded, so gpuReady held and the render services exist.
            auto& gpuStore = m_RenderServices->GetGPUAnimationDataStore();
            auto& atlas = m_RenderServices->GetSkinPaletteAtlas();
            const uint32 jc = (item.CachedSkeleton->SkinJointCount > 0)
                ? item.CachedSkeleton->SkinJointCount : item.CachedSkeleton->BoneCount;
            if (jc == 0) continue;

            const uint32 clipGPUIdx = gpuStore.EnsureClipUploaded(item.ClipIndex, *clipPtr);

            // Each runtime keeps its range for a split and is subject to the same atlas limit.
            const uint32 atlasOffset = atlas.Reserve(item.RuntimeId, jc);
            auto* runtime = skStore.GetRuntime(item.RuntimeId);
            if (atlasOffset == UINT32_MAX)
            {
                // Refused: retire the offset to the identity block so this frame
                // renders bind pose. Keeping the previous value would skin the
                // entity with whichever runtime now owns that slot.
                if (runtime)
                    runtime->SetAtlasPaletteOffset(
                        SkinPaletteAtlas::kIdentityPaletteOffsetBones);
                continue;
            }

            const uint32 current = poses.Submit(gpuStore, atlas, item.RuntimeId,
                                                {skelGPUIdx, clipGPUIdx, item.Time, atlasOffset});
            if (runtime) runtime->SetAtlasPaletteOffset(current);
            gpuStore.MarkGPUHandled(item.RuntimeId, current != atlasOffset);
        }
        else
        {
            // CPU sample: name-resolution-aware, and no bone or level limit.
            // SkinningUploadSystem will upload the resulting
            // CompactSkinMatrices to the atlas SSBO.
            auto clip = clipStore.Get(item.ClipIndex);
            auto* runtime = skStore.GetRuntime(item.RuntimeId);
            if (!clip || !runtime || !item.CachedSkeleton) continue;
            SampleAnimationPose(*item.CachedSkeleton, clip.get(),
                                m_ChannelBones.GetOrBind(item.SkeletonId, item.ClipIndex, *item.CachedSkeleton, *clip).Bones,
                                item.Time, nullptr, skStore.WriteRuntimePalette(item.RuntimeId), m_Workspace);
            CopyWatchedBones(*item.CachedSkeleton, m_Workspace, *runtime);
            m_CPUPoseSampleCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    if (itemsPastGpuInstanceMaximum > 0)
    {
        const auto& gpuStore = m_RenderServices->GetGPUAnimationDataStore();
        WarnGPUInstancesOverMaximumOnce(gpuStore.GetSubmittedBodyCount() + itemsPastGpuInstanceMaximum,
                                        gpuStore.GetMaxInstanceCount());
    }
}

namespace {

// The first transform channel that is placed by its stored bone index (the channel has no name, or the
// skeleton's name lookup is empty, as in the sampler) and whose index is past the skeleton's bones; null if none.
const AnimChannel* FindChannelPastSkeletonBones(const AnimationClip& clip, const SkeletonData& skeleton)
{
    const bool skeletonHasNames = !skeleton.BoneNameLookup.empty();
    for (const AnimChannel& channel : clip.GetChannels())
    {
        const bool placedByIndex = channel.targetNameId == 0 || !skeletonHasNames;
        if (IsTransformAnimPath(channel.path) && placedByIndex && channel.boneIndex >= skeleton.BoneCount)
            return &channel;
    }
    return nullptr;
}

// One line per clip whose stored bone index the GPU path cannot hold, naming the clip.
void WarnClipBoneIndexPastSkeletonOnce(const AnimationClip& clip, uint32 boneIndex, const SkeletonData& skeleton)
{
    static std::mutex s_WarnedMutex;
    static FlatSet<GUID> s_WarnedClips;
    {
        std::lock_guard<std::mutex> lock(s_WarnedMutex);
        if (!s_WarnedClips.Insert(clip.GetGUID()))
            return;
    }
    Logger::Log::Warning(
        "Animation clip '{}' stores bone index {} on a skeleton of {} bones, so the GPU animation path does not play "
        "it: it animates on the CPU path, which skips that channel. Export the clip again from the model it animates, "
        "or play it on that model.",
        clip.GetName(), boneIndex, skeleton.BoneCount);
}

// The judgement of AnimationSystem::IsClipSkeletonGPUSafe, with no cache.
bool JudgeClipSkeletonGPUSafe(uint32 skeletonId, uint32 clipIndex, const SkeletonData& skeleton,
                              const AnimationClip* clip)
{
    if (!GPUAnimationDataStore::FitsKernelLimits(skeleton))
    {
        WarnSkeletonOverGPULimitsOnce(skeletonId, skeleton);
        return false;
    }

    // The GPU clip upload sizes its per-bone tables by the largest stored bone index.
    if (const AnimChannel* channel = clip ? FindChannelPastSkeletonBones(*clip, skeleton) : nullptr)
    {
        WarnClipBoneIndexPastSkeletonOnce(*clip, channel->boneIndex, skeleton);
        return false;
    }

    bool safe = true;
    if (clip)
    {
        for (const auto& channel : clip->GetChannels())
        {
            if (!IsTransformAnimPath(channel.path)) continue;

            // The GPU route writes each channel's stored bone, so the pair is safe only when the CPU route's bone
            // (SkeletonData::BoneOfChannel) is that stored bone. A clip made on another rig fails and samples on the CPU.
            const uint32 bone = skeleton.BoneOfChannel(channel);
            if (bone == UINT32_MAX || bone != channel.boneIndex)
            {
                safe = false;
                static const bool s_Diag = Platform::EnvironmentSwitchEnabled("GE_ANIM_GPUSAFE_DIAG", false);
                if (s_Diag)
                {
                    Logger::Log::Info(
                        "[AnimGPUSafeDiag] skeletonId={} clipIndex={} channelName={} "
                        "stored={} bone={} reason={} (boneCount={}, namedBones={})",
                        skeletonId, clipIndex, channel.targetNameId,
                        channel.boneIndex, bone,
                        bone == UINT32_MAX ? "no-bone" : "other-bone",
                        skeleton.BoneCount, skeleton.BoneNameIds.size());
                }
                break;
            }
        }
    }
    return safe;
}

} // anonymous namespace

bool AnimationSystem::IsClipSkeletonGPUSafe(uint32 skeletonId, uint32 clipIndex,
                                             const SkeletonData& skeleton,
                                             const AnimationClip* clip) {
    // Read the stamps before the judgement reads the skeleton and the clip: a write during it leaves a stale stamp.
    const uint64 skeletonStamp = SkeletonStore::Instance().GetSkeletonWriteStamp(skeletonId);
    const uint64 clipStamp = clip ? clip->GetChannelsStamp() : 0;
    const uint64_t key = (static_cast<uint64_t>(skeletonId) << 32) | static_cast<uint64_t>(clipIndex);
    if (auto it = m_GPUSafeCache.find(key); it != m_GPUSafeCache.end()
        && it->second.SkeletonStamp == skeletonStamp && it->second.ClipStamp == clipStamp)
        return it->second.Safe;

    const bool safe = JudgeClipSkeletonGPUSafe(skeletonId, clipIndex, skeleton, clip);
    m_GPUSafeCache[key] = GPUSafeEntry{skeletonStamp, clipStamp, safe};
    return safe;
}


// ===== Test Hooks Implementations =====
namespace TestHooks {

bool SetClipCacheForTest(const GUID& guid, SharedPtr<AnimationClip> clip)
{
    auto& store = ClipStore::Instance();
    return store.RegisterRuntimeClip(guid, std::move(clip)) != 0;
}

void ClearClipCacheForTest()
{
    ClipStore::Instance().ClearForTest();
}

bool IsClipSkeletonGPUSafeForTest(uint32 skeletonId, uint32 clipIndex)
{
    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();
    auto* skel = skStore.Get(skeletonId);
    if (!skel) return false;
    AnimationSystem probe(nullptr);
    const auto clip = clipStore.Get(clipIndex);
    return probe.IsClipSkeletonGPUSafe(skeletonId, clipIndex, *skel, clip.get());
}

namespace {
    uint32 s_TestRuntimeId = 0;
    uint32 s_TestRuntimeSkeletonId = 0;
}

uint32 GetLastTestRuntimeId()
{
    return s_TestRuntimeId;
}

void SampleByRefsForTest(const Components::AnimatorRef& animRef, uint32 skeletonId)
{
    static PoseSampleWorkspace workspace;
    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();

    if (animRef.ClipIndex == 0 || skeletonId == 0) return;
    auto clip = clipStore.Get(animRef.ClipIndex);
    auto* skel = skStore.Get(skeletonId);
    if (!clip || !skel || skel->BoneCount == 0) return;

    if (s_TestRuntimeId == 0 || s_TestRuntimeSkeletonId != skeletonId)
    {
        s_TestRuntimeId = skStore.CreateRuntime(skeletonId, SkeletonRuntimeKind::Skin);
        s_TestRuntimeSkeletonId = skeletonId;
    }
    auto* runtime = skStore.GetRuntime(s_TestRuntimeId);
    if (!runtime) return;
    if (Playback::IsBlending(animRef))
    {
        static PoseSampleWorkspace blendFrom;
        auto prev = clipStore.Get(animRef.PrevClipIndex);
        if (prev)
        {
            SampleLocalAnimationPose(*skel, prev.get(), Animation::BindClipChannels(*skel, *prev).Bones,
                                     animRef.PrevAnchorTime,
                                     blendFrom);
            SampleLocalAnimationPose(*skel, clip.get(), Animation::BindClipChannels(*skel, *clip).Bones,
                                     animRef.AnchorTime,
                                     workspace);
            BlendLocalPoses(workspace, blendFrom, Playback::BlendAlpha(animRef));
            ::GameEngine::Animation::BuildPoseToSkinMatrices(
                *skel, nullptr, &runtime->CompactSkinMatrices.Write(), workspace);
            return;
        }
    }
    SampleAnimationPose(*skel, clip.get(), Animation::BindClipChannels(*skel, *clip).Bones, animRef.AnchorTime,
                        nullptr,
                        &runtime->CompactSkinMatrices.Write(), workspace);
}

} // namespace TestHooks

} } // namespace GameEngine::Engine::Renderer
