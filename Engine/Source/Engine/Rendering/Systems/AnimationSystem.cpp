#include "ECSModules/Rendering/Systems/AnimationSystem.h"

#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/ECSTemplates.h"

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/AnimationEventDispatch.h"
#include "Animation/PoseToSkinMatrices.h"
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
#include "Mathematics/Interpolation.h"
#include "Platform/Environment.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <fstream>
#include <cmath>
#include <mutex>
#include <system_error>

namespace GameEngine { namespace Engine::Renderer {

using namespace GameEngine::Components;

namespace {

std::filesystem::path RetargetMapSidecarPath(const std::filesystem::path& tgtModelPath,
                                              const std::filesystem::path& srcModelPath)
{
    std::filesystem::path name = srcModelPath.stem();
    name += "_to_";
    name += tgtModelPath.stem();
    name += ".retargetmap.json";
    return tgtModelPath.parent_path() / name;
}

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

float SampleScalarChannel(const AnimChannel& channel, float time)
{
    if (channel.keys.empty())
        return 0.0f;

    size_t hi = 0;
    while (hi < channel.keys.size() && channel.keys[hi].time < time)
        ++hi;
    size_t lo = (hi == 0) ? 0 : (hi - 1);
    if (hi >= channel.keys.size())
        hi = channel.keys.size() - 1;

    const AnimKeyframe& k0 = channel.keys[lo];
    const AnimKeyframe& k1 = channel.keys[hi];
    const float dt = k1.time - k0.time;
    const float alpha = (dt > 0.0f) ? Math::Clamp01((time - k0.time) / dt) : 0.0f;
    const AnimInterp segInterp = k0.hasSegmentInterpOverride ? k0.segmentInterp : channel.interp;
    if (segInterp == AnimInterp::Step || dt <= 0.0f)
        return k0.translation[0];
    return k0.translation[0] + (k1.translation[0] - k0.translation[0]) * alpha;
}

void ApplyMorphAnimationChannels(ECS::World& world,
                                 ECS::EntityHandle entity,
                                 const AnimationClip& clip,
                                 float time,
                                 const Components::MeshRenderer* meshRenderer,
                                 Components::MorphTargetWeights* morph)
{
    if (!meshRenderer || !morph || morph->weightCount == 0)
        return;

    const GUID modelGuid = meshRenderer->modelAssetGuid.ToGuid();
    if (modelGuid.IsNull())
        return;

    // The model comes from the engine's AssetManager; a host that never built
    // one has no model to resolve the morph targets from.
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return;

    auto asset = assetManager->GetAsset(modelGuid);
    if (!asset)
        asset = assetManager->LoadAssetAsync(modelGuid).get();
    const auto* model = asset ? dynamic_cast<ModelAsset*>(asset.get()) : nullptr;
    if (!model || !model->IsLoaded() || meshRenderer->meshId >= model->GetMeshCount())
        return;

    const Mesh& mesh = model->GetMesh(meshRenderer->meshId);
    if (!mesh.HasMorphTargets())
        return;

    bool changed = false;
    const uint32 count = std::min<uint32>(morph->weightCount, static_cast<uint32>(mesh.MorphTargets.size()));
    for (const AnimChannel& channel : clip.GetChannels())
    {
        if (channel.path != AnimPath::MorphWeight)
            continue;
        if (channel.boneIndex != UINT32_MAX && mesh.SourceNodeIndex >= 0 &&
            channel.boneIndex != static_cast<uint32>(mesh.SourceNodeIndex))
            continue;

        for (uint32 i = 0; i < count; ++i)
        {
            const MorphTarget& target = mesh.MorphTargets[i];
            if (channel.targetNameId != 0)
            {
                const StringId targetId = target.Name.empty() ? 0u : HashStringId(target.Name);
                if (targetId != channel.targetNameId)
                    continue;
            }
            else if (!channel.targetName.empty() && channel.targetName != target.Name)
            {
                continue;
            }

            const float value = SampleScalarChannel(channel, time);
            if (std::abs(morph->weights[i] - value) > 1e-6f)
            {
                morph->weights[i] = value;
                changed = true;
            }
            break;
        }
    }

    if (changed)
    {
        ++morph->version;
        world.AddComponentImmediate(entity, *morph);
    }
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

} // anonymous namespace

void AnimationSystem::Update(ECS::World& world, float32 deltaTime) {
    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();

    // Phase 1 (sequential): advance animation time and collect per-runtime work items.
    // MeshRenderer is bound const: this query only reads modelAssetGuid/meshId
    // for morph channel routing. A mutable binding write-grants the column at
    // every visit (stamp-at-visit), which would fire Changed<MeshRenderer>
    // consumers every frame a clip plays anywhere in the scene.
    m_WorkItems.clear();
    auto q = world.Query<ECS::Write<AnimatorRef>,
                         ECS::Read<SkeletonRef>,
                         ECS::Optional<Components::MeshRenderer>,
                         ECS::Optional<Components::MorphTargetWeights>>();
    q.Each([&](ECS::EntityHandle entity,
               AnimatorRef& anim,
               const SkeletonRef& sref,
               const Components::MeshRenderer* meshRenderer,
               Components::MorphTargetWeights* morph) {
        if (anim.ClipIndex == 0 || sref.skeletonId == 0 || sref.runtimeId == 0) return;

        // Skip entities already routed through HumanoidRetargetSystem so we
        // don't double-sample the clip onto the (now-unused) AnimatorRef
        // path. The HumanoidRetargeter component takes precedence; the
        // animation wave runs Animation -> HumanoidRetarget sequentially.
        if (world.HasComponent<HumanoidRetargeterComponent>(entity)) return;

        auto clip = clipStore.Get(anim.ClipIndex);
        if (!clip) return;

        auto* skel = skStore.Get(sref.skeletonId);
        if (!skel || skel->BoneCount == 0) return;

        TickAnimatorRef(anim, clipStore, deltaTime, ClaimClipPlaybackEvents(world, entity));

        // Morph weights hard-cut to the incoming clip. Dual-sample lerp is
        // skeletal locals only.
        ApplyMorphAnimationChannels(world, entity, *clip, anim.Time, meshRenderer, morph);

        WorkItem item{};
        item.SkeletonId = sref.skeletonId;
        item.RuntimeId = sref.runtimeId;
        item.ClipIndex = anim.ClipIndex;
        item.Time = anim.Time;
        item.CachedSkeleton = skel;
        item.Entity = entity;
        item.PrevClipIndex = anim.IsBlending() ? anim.PrevClipIndex : 0u;
        item.PrevTime = anim.PrevTime;
        item.BlendAlpha = anim.BlendAlpha();
        m_WorkItems.push_back(item);
    });

    // Deduplicate by runtimeId — multi-submesh models sharing a runtimeId
    // collapse to one work item (last entity wins). Items leave in runtime id order.
    {
        m_ItemsByRuntimeId.clear();
        for (size_t i = 0; i < m_WorkItems.size(); ++i)
            m_ItemsByRuntimeId.emplace_back(m_WorkItems[i].RuntimeId, i);
        std::sort(m_ItemsByRuntimeId.begin(), m_ItemsByRuntimeId.end());

        m_CompactedWorkItems.clear();
        for (size_t i = 0; i < m_ItemsByRuntimeId.size(); ++i)
        {
            const bool lastOfRuntime = i + 1 == m_ItemsByRuntimeId.size() ||
                                       m_ItemsByRuntimeId[i + 1].first != m_ItemsByRuntimeId[i].first;
            if (lastOfRuntime)
                m_CompactedWorkItems.push_back(m_WorkItems[m_ItemsByRuntimeId[i].second]);
        }
        m_WorkItems.swap(m_CompactedWorkItems);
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
            constexpr AssetType types[] = {AssetType::SkeletonProfile, AssetType::HumanoidRig,
                                           AssetType::RetargetMap, AssetType::Model, AssetType::Animation};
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
        if (m_BootstrapContentDirty->exchange(false, std::memory_order_acq_rel) ||
            m_BootstrapSourceVersion != sourceVersion || m_BootstrapWorldId != world.GetWorldId() ||
            m_BootstrapWorldReset != reset)
        {
            m_BootstrapAttempted.clear();
            m_RefusedRetargetMaps.clear();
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
            // The registry gives its path in its key form (case folded where the file system ignores case), and the
            // skeleton keeps the file's spelling. So the GUIDs decide when the registry lists both models, and the
            // two paths compare in the registry's key form otherwise.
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
            // Every channel is tested, not only the body bones: rigs of one family can differ only in finger or
            // face bone indices. A clip with no source path (a cached or scripted clip) reaches this test also
            // when it was made for this rig.
            const SkeletonData& skeleton = *item.CachedSkeleton;
            bool structuralMismatchSeen = false;
            uint32 channelsPlayed = 0;
            std::vector<const AnimChannel*> channelsMissing;
            {
                // A channel that the sampler drops (SkeletonData::BoneOfChannel) is missing. A shared bone at another
                // index, or a missing channel mapped to a humanoid role on the source rig, starts the automatic
                // retarget when both models have humanoid rigs; otherwise the pair plays directly with one warning.
                for (const auto& channel : clipForBootstrap->GetChannels())
                {
                    if (!IsTransformAnimPath(channel.path)) continue;
                    const uint32 bone = skeleton.BoneOfChannel(channel);
                    if (bone == UINT32_MAX)
                    {
                        channelsMissing.push_back(&channel);
                        continue;
                    }
                    ++channelsPlayed;
                    if (channel.targetNameId == 0 || channel.boneIndex == UINT32_MAX) continue;
                    // A named channel whose bone is not its stored bone: the clip was made on another bone order.
                    if (bone != channel.boneIndex)
                        structuralMismatchSeen = true;
                }
                if (!structuralMismatchSeen && channelsMissing.empty())
                {
                    m_BootstrapAttempted.insert(key);
                    continue;
                }
            }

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

            if (!structuralMismatchSeen && !AnyMissingChannelIsHumanoidRole(*srcRig, channelsMissing))
            {
                FallbackMissingChannels(m_BootstrapAttempted, key, structuralMismatchSeen, srcModelPath,
                                        item.SkeletonId, skeleton, channelsMissing, channelsPlayed);
                continue;
            }

            // Successful bootstrap is entity-owned: snapshot restore can remove
            // the component and must allow the same pair to bootstrap again.
            // Failures are memoized until content, mounts or the world reset.
            Logger::Log::Info(
                "[AnimationSystem] auto-bootstrap: cross-rig detected "
                "(skeletonId={}, clipIndex={}, src='{}', tgt='{}')",
                item.SkeletonId, item.ClipIndex,
                PathToUtf8(srcModelPath), PathToUtf8(tgtModelPath));

            std::error_code ec;

            // A map file at the pair path is used when it loads and names its two models. Otherwise, or when no file
            // exists, the map is built in memory and no file is written. A refused file logs one error.
            const std::filesystem::path mapSidecar =
                RetargetMapSidecarPath(tgtModelPath, srcModelPath);
            GUID mapGuid;
            if (std::filesystem::exists(mapSidecar, ec) && !ec)
            {
                AssetType mapType = AssetType::Unknown;
                if (!lookup.TryGetGuidAndType(mapSidecar, mapGuid, mapType) || mapGuid.IsNull())
                    mapGuid = assetManager->ResolveAssetGuid(mapSidecar);
            }
            if (!mapGuid.IsNull() && m_RefusedRetargetMaps.contains(mapGuid))
                mapGuid = GUID();
            if (!mapGuid.IsNull())
            {
                auto loaded = std::dynamic_pointer_cast<Animation::RetargetMap>(
                    assetManager->LoadAssetAsync(mapGuid, AssetLoadPriority::High).get());
                if (!loaded || loaded->GetState() != AssetState::Loaded)
                {
                    Logger::Log::Error("[AnimationSystem] retarget map '{}' does not load, so the character uses a "
                                       "map that the engine builds: correct the file (its load error gives the "
                                       "reason), or delete the file and the engine builds the map itself",
                                       PathToUtf8(mapSidecar));
                    m_RefusedRetargetMaps.insert(mapGuid);
                    mapGuid = GUID();
                }
                else if (loaded->IsBroken())
                {
                    Logger::Log::Error("[AnimationSystem] retarget map '{}' does not name its two models, so the "
                                       "character uses a map that the engine builds: set sourceModelRef to {} ('{}') "
                                       "and targetModelRef to {} ('{}'), or delete the file and the engine builds "
                                       "the map itself",
                                       PathToUtf8(mapSidecar), srcModelGuid.ToString(), PathToUtf8(srcModelPath),
                                       tgtModelGuid.ToString(), PathToUtf8(tgtModelPath));
                    m_RefusedRetargetMaps.insert(mapGuid);
                    mapGuid = GUID();
                }
            }
            const bool usedSidecar = !mapGuid.IsNull();

            if (mapGuid.IsNull())
            {
                mapGuid = GUID::Derive(tgtModelGuid, "retarget-map:" + srcModelGuid.ToString());
                auto existing = std::dynamic_pointer_cast<Animation::RetargetMap>(
                    assetManager->GetAsset(mapGuid));
                if (!existing || existing->GetState() != AssetState::Loaded)
                {
                    auto map = Animation::RetargetMap::BuildDefault(
                        mapGuid, *srcRig, srcModelGuid, *tgtRig, tgtModelGuid);
                    assetManager->RegisterLoadedAsset(mapGuid, std::move(map));
                    Logger::Log::Info(
                        "[AnimationSystem] auto-bootstrap: built in-memory RetargetMap ({} -> {})",
                        PathToUtf8(srcModelPath), PathToUtf8(tgtModelPath));
                }
            }
            if (mapGuid.IsNull())
            {
                m_BootstrapAttempted.insert(key);
                continue;
            }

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
            ::GameEngine::Components::HumanoidRetargeterComponent rc;
            rc.Map.Set(mapGuid);
            rc.SourceClipIndex = item.ClipIndex;
            rc.SourceSkeletonId = sourceSkeletonId;
            rc.ClipTimeSeconds = item.Time;
            rc.Speed = 1.0f;
            rc.Loop = true;
            toAdd.push_back({item.Entity, rc});
            dropIndices.push_back(i);

            Logger::Log::Info(
                "[AnimationSystem] auto-bootstrap: cross-rig clip routed via HumanoidRetargetSystem "
                "(src='{}', tgt='{}', map='{}')",
                PathToUtf8(srcModelPath), PathToUtf8(tgtModelPath),
                usedSidecar ? PathToUtf8(mapSidecar) : mapGuid.ToString());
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
    //
    // GE_FORCE_CPU_ANIM=1 forces the CPU path globally for debugging.
    const bool forceCpu = Platform::EnvironmentSwitchEnabled("GE_FORCE_CPU_ANIM", false);
    // Without render services (a headless host) every item samples on the CPU.
    const bool gpuReady = !forceCpu && m_RenderServices && m_RenderServices->IsComputeSkinningReady();

    static bool s_LoggedFirst = false;

    for (const auto& item : m_WorkItems)
    {
        auto clipPtr = clipStore.Get(item.ClipIndex);
        if (!clipPtr) continue;

        // HumanoidRetargetSystem animates the entities with a HumanoidRetargeterComponent; this loop samples
        // each clip on its own rig only.

        const bool blending = item.PrevClipIndex != 0 && item.BlendAlpha < 1.0f;
        const bool itemGpuSafe = !blending && gpuReady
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
            SampleAnimationPose(*item.CachedSkeleton, prev.get(),
                                m_ChannelBones.GetOrBind(item.SkeletonId, item.PrevClipIndex, *item.CachedSkeleton, *prev).Bones,
                                item.PrevTime, nullptr, nullptr, m_BlendFrom);
            SampleAnimationPose(*item.CachedSkeleton, clipPtr.get(),
                                m_ChannelBones.GetOrBind(item.SkeletonId, item.ClipIndex, *item.CachedSkeleton, *clipPtr).Bones,
                                item.Time, nullptr, nullptr, m_Workspace);
            BlendLocalPoses(m_Workspace, m_BlendFrom, item.BlendAlpha);
            ::GameEngine::Animation::BuildPoseToSkinMatrices(
                *item.CachedSkeleton, nullptr, &runtime->CompactSkinMatrices, m_Workspace);
            continue;
        }

        const uint32 skelGPUIdx = itemGpuSafe ? m_RenderServices->GetGPUAnimationDataStore().EnsureSkeletonUploaded(item.SkeletonId)
                                              : GPUAnimationDataStore::kNotUploaded;
        // A route cached before a reload grew the skeleton past the limits:
        // the store refused it, so say why it now samples on the CPU.
        if (itemGpuSafe && skelGPUIdx == GPUAnimationDataStore::kNotUploaded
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

            uint32 clipGPUIdx = gpuStore.EnsureClipUploaded(item.ClipIndex);

            uint32 atlasOffset = atlas.Reserve(jc);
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

            if (runtime) runtime->SetAtlasPaletteOffset(atlasOffset);

            GPUAnimInstance gpuInst{};
            gpuInst.skeletonGPUIndex = skelGPUIdx;
            gpuInst.clipGPUIndex = clipGPUIdx;
            gpuInst.time = item.Time;
            gpuInst.atlasOutputOffset = atlasOffset;
            // Stash the runtime id so the skinning compute can read
            // the per-runtime visibility flag and early-out when off-screen.
            gpuInst.runtimeId = item.RuntimeId;
            gpuStore.AddInstance(gpuInst);
            gpuStore.MarkGPUHandled(item.RuntimeId);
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
                                item.Time, nullptr, &runtime->CompactSkinMatrices, m_Workspace);
        }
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

void SampleByRefsForTest(Components::AnimatorRef& animRef, uint32 skeletonId, float32 deltaTime)
{
    static PoseSampleWorkspace workspace;
    auto& clipStore = ClipStore::Instance();
    auto& skStore = SkeletonStore::Instance();

    if (animRef.ClipIndex == 0 || skeletonId == 0) return;
    auto clip = clipStore.Get(animRef.ClipIndex);
    auto* skel = skStore.Get(skeletonId);
    if (!clip || !skel || skel->BoneCount == 0) return;

    TickAnimatorRef(animRef, clipStore, deltaTime, nullptr);

    if (s_TestRuntimeId == 0 || s_TestRuntimeSkeletonId != skeletonId)
    {
        s_TestRuntimeId = skStore.CreateRuntime(skeletonId);
        s_TestRuntimeSkeletonId = skeletonId;
    }
    auto* runtime = skStore.GetRuntime(s_TestRuntimeId);
    if (!runtime) return;
    if (animRef.IsBlending())
    {
        static PoseSampleWorkspace blendFrom;
        auto prev = clipStore.Get(animRef.PrevClipIndex);
        if (prev)
        {
            SampleAnimationPose(*skel, prev.get(), Animation::BindClipChannels(*skel, *prev).Bones, animRef.PrevTime,
                                nullptr, nullptr, blendFrom);
            SampleAnimationPose(*skel, clip.get(), Animation::BindClipChannels(*skel, *clip).Bones, animRef.Time,
                                nullptr, nullptr, workspace);
            BlendLocalPoses(workspace, blendFrom, animRef.BlendAlpha());
            ::GameEngine::Animation::BuildPoseToSkinMatrices(
                *skel, nullptr, &runtime->CompactSkinMatrices, workspace);
            return;
        }
    }
    SampleAnimationPose(*skel, clip.get(), Animation::BindClipChannels(*skel, *clip).Bones, animRef.Time, nullptr,
                        &runtime->CompactSkinMatrices, workspace);
}

} // namespace TestHooks

} } // namespace GameEngine::Engine::Renderer
