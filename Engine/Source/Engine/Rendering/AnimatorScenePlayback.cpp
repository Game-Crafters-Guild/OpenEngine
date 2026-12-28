#include "Engine/Rendering/AnimatorScenePlayback.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/ClipPlaybackState.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "AnimatorSourceResolution.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <utility>

namespace GameEngine::Engine::Renderer
{
namespace
{
using Components::Animator;
using Components::AnimatorPlaybackCommand;
using Components::AnimatorPlaybackSource;
using Components::AnimatorRef;
using Components::ClipPlaybackState;
using Components::SkeletonRef;

SharedPtr<Asset> TryAcquirePlaybackModel(AssetManager& assetManager, const GUID& guid, bool* sourcePending)
{
    if (guid.IsNull())
        return nullptr;
    if (SharedPtr<Asset> cached = assetManager.GetAsset(guid))
    {
        if (cached->IsLoaded())
            return cached;
        if (cached->GetState() == AssetState::Loading)
        {
            if (sourcePending) *sourcePending = true;
            return nullptr;
        }
    }
    AssetFuture future = assetManager.LoadAssetAsync(guid, AssetLoadPriority::High);
    if (!future.Valid())
        return nullptr;
    // Model completion may need a main-thread upload. Neither Editor entry
    // nor the runtime command owner may block waiting for that same thread.
    if (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
    {
        if (sourcePending) *sourcePending = true;
        return nullptr;
    }
    return future.get();
}

const char* DescribeSourceKind(AnimatorPlaybackSource source)
{
    switch (source)
    {
        case AnimatorPlaybackSource::Library: return "animation library";
        case AnimatorPlaybackSource::Controller: return "animation controller";
        case AnimatorPlaybackSource::Timeline: return "timeline";
        case AnimatorPlaybackSource::Graph: return "animation graph";
        case AnimatorPlaybackSource::Clip:
        default: return "clip";
    }
}

// The one warning for a library or controller start that has nothing to play: the source, the
// library entry it used and the clip that resolved to nothing, so the log names what to fix.
void WarnNothingToPlay(const Animator& animator, const ResolvedAnimatorPlayback& playback)
{
    const GUID sourceGuid = animator.source == AnimatorPlaybackSource::Library ? animator.libraryGuid.ToGuid()
                                                                               : animator.controllerGuid.ToGuid();
    std::string detail;
    if (!playback.LibraryEntry.empty())
        detail = "entry '" + playback.LibraryEntry + "'";
    if (!playback.UnresolvedClip.IsNull())
        detail += (detail.empty() ? "it names clip " : " names clip ") + playback.UnresolvedClip.ToString() +
                  ", which no loaded or indexed model contains";
    Logger::Log::Warning("Animator: no clip to play from {} {}{}; it stays at rest", DescribeSourceKind(animator.source),
                         sourceGuid.ToString(), detail.empty() ? std::string() : " (" + detail + ")");
}

// Diagnostic form of the durable source: an unresolved clip is almost always a
// stale or absent model/index pair, and the warning has to name it.
std::string DescribeClipSource(const Animator& animator)
{
    const GUID model = animator.clipSourceModelGuid.ToGuid();
    if (model.IsNull() || animator.clipSourceAnimationIndex == UINT32_MAX)
        return "none recorded";
    return "model " + model.ToString() + " animation "
        + std::to_string(animator.clipSourceAnimationIndex);
}

uint32_t ResolveEmbeddedClipIndex(const Animator& animator,
                                  const GUID& modelGuid,
                                  AssetManager& assetManager, bool* sourcePending)
{
    SharedPtr<Asset> asset = TryAcquirePlaybackModel(assetManager, modelGuid, sourcePending);
    auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
    if (!modelAsset || !modelAsset->IsLoaded())
        return 0;

    const auto& names = modelAsset->GetAnimationNames();
    const auto& embedGuids = modelAsset->GetEmbeddedClipGuids();
    if (names.empty() || names.size() != embedGuids.size())
        return 0;

    const std::string_view animationName = animator.AssignedAnimation();
    if (!animationName.empty())
    {
        for (size_t i = 0; i < names.size(); ++i)
        {
            if (names[i] != animationName)
                continue;
            if (uint32_t clipIndex = ResolveClipIndex(embedGuids[i], assetManager); clipIndex != 0)
                return clipIndex;
        }
    }

    return ResolveClipIndex(embedGuids.front(), assetManager);
}

uint32_t ResolveAnimatorClipIndexImpl(const Animator& animator,
                                  const GUID& fallbackModel,
                                  AssetManager& assetManager, bool* sourcePending)
{
    if (sourcePending) *sourcePending = false;
    const auto& registry = assetManager.GetRegistry();
    const GUID selected = registry.ResolveGuid(animator.clipGuid.ToGuid());
    if (!animator.clipSourceModelGuid.IsNull() && animator.clipSourceAnimationIndex != UINT32_MAX)
    {
        const GUID originalModel = animator.clipSourceModelGuid.ToGuid();
        const GUID modelGuid = registry.ResolveGuid(originalModel);
        const uint32 index = animator.clipSourceAnimationIndex;
        const GUID embedded = ModelAsset::DeriveEmbeddedClipGuid(modelGuid, index);
        if (selected.IsNull() || selected == embedded ||
            animator.clipGuid.ToGuid() == ModelAsset::DeriveEmbeddedClipGuid(originalModel, index))
            return ResolvePlaybackClipIndex(embedded, modelGuid, GUID::Null(), assetManager, sourcePending);
    }
    // Explicit clips, including standalone .anim and live embedded GUIDs, must
    // never be replaced by the target mesh's first animation.
    if (!selected.IsNull())
    {
        auto asset = assetManager.GetAsset(selected);
        AssetMetadata metadata{};
        const bool registered = asset || registry.TryGetAssetMetadata(selected, metadata);
        const bool model = asset ? asset->GetType() == AssetType::Model
                                 : registered && metadata.Type == AssetType::Model;
        if (model)
            return ResolveEmbeddedClipIndex(animator, selected, assetManager, sourcePending);
        // A scene authored without the source pair holds only the clip's GUID; it still selects
        // the exact authored clip.
        return ResolvePlaybackClipIndex(selected, GUID::Null(), fallbackModel, assetManager, sourcePending);
    }
    if (!animator.clipSourceModelGuid.IsNull() || animator.clipSourceAnimationIndex != UINT32_MAX)
        return 0;
    const GUID modelGuid = fallbackModel;
    if (!modelGuid.IsNull())
    {
        if (uint32_t clipIndex = ResolveEmbeddedClipIndex(animator, modelGuid, assetManager, sourcePending); clipIndex != 0)
            return clipIndex;
    }

    return ResolveClipIndex(animator.clipGuid.ToGuid(), assetManager);
}

// The scene can hold an already loaded model for a later binding slice. The skeleton binder skips these
// entities until the scene releases them.
bool AwaitsBinding(const ECS::World& world, const std::vector<ECS::EntityHandle>& subtree)
{
    auto* loop = EngineCore::GetInstance().GetRenderingLoop();
    if (!loop)
        return false;
    const auto& resolves = loop->GetSceneResolveService();
    return std::ranges::any_of(subtree, [&](ECS::EntityHandle part) { return resolves.IsResolving(world, part); });
}

// Only ask when no pose receiver accepted the clip.
bool TargetIsPending(const ECS::World& world, const std::vector<ECS::EntityHandle>& subtree,
                     AssetManager& assets, const GUID& model)
{
    if (AwaitsBinding(world, subtree))
        return true;
    if (model.IsNull())
        return false;
    const AssetRequestResult request = assets.GetAssetOrRequestLoad(model);
    return request.State == AssetRequestState::Loading || (request.Instance && request.Instance->IsLoading());
}

// Whether `part`, an entity of `root`'s pose subtree, has no other Animator between it and `root`.
bool IsOwnPart(const ECS::World& world, ECS::EntityHandle root, ECS::EntityHandle part)
{
    while (part != root && !world.GetComponent<Animator>(part))
        part = world.GetComponent<Components::Parent>(part)->Entity;
    return part == root;
}

bool ApplyPlayStateToSubtree(ECS::World& world,
                             const std::vector<ECS::EntityHandle>& subtree,
                             uint32_t clipIndex,
                             float timeSeconds,
                             float speedScale,
                             bool loop,
                             float blendSeconds,
                             bool section,
                             float sectionStartSeconds,
                             float sectionEndSeconds)
{
    if (clipIndex == 0)
        return false;

    uint32_t applied = 0;
    for (ECS::EntityHandle entity : subtree)
    {
        auto* anim = world.GetComponent<AnimatorRef>(entity);
        auto* skel = world.GetComponent<SkeletonRef>(entity);
        if (!anim || !skel)
            continue;
        ++applied;

        AnimatorRef updated = Playback::Snapshot(world, entity);
        Playback::SetAnimation(updated, clipIndex, blendSeconds);
        updated.AnchorTime = timeSeconds;
        updated.Speed = speedScale;
        updated.SectionStart = sectionStartSeconds;
        updated.SectionEnd = sectionEndSeconds;
        updated.Flags &= ~(AnimatorRef::kFlag_Paused | AnimatorRef::kFlag_Loop | AnimatorRef::kFlag_Section);
        if (loop)
            updated.Flags |= AnimatorRef::kFlag_Loop;
        if (section)
            updated.Flags |= AnimatorRef::kFlag_Section;
        if (IsOwnPart(world, subtree.front(), entity))
            updated.PlaybackSerial |= AnimatorRef::kPlaybackSerial_Decided;
        Playback::Reanchor(world, entity, updated);
    }

    return applied != 0;
}

// Returns how many parts it put at rest. `serialBits` is kPlaybackSerial_Decided for a command.
uint32_t ApplyRestToSubtree(ECS::World& world, const std::vector<ECS::EntityHandle>& subtree, uint32 serialBits = 0)
{
    uint32_t applied = 0;
    for (ECS::EntityHandle entity : subtree)
    {
        auto* anim = world.GetComponent<AnimatorRef>(entity);
        auto* skel = world.GetComponent<SkeletonRef>(entity);
        if (!anim || !skel)
            continue;
        ++applied;
        AnimatorRef updated = Playback::Snapshot(world, entity);
        Playback::SetAnimation(updated, 0);
        updated.Speed = 1.0f;
        updated.SectionStart = 0.0f;
        updated.SectionEnd = 0.0f;
        updated.Flags |= AnimatorRef::kFlag_Paused;
        updated.Flags &= ~AnimatorRef::kFlag_Section;
        updated.PlaybackSerial |= serialBits;
        Playback::Reanchor(world, entity, updated);
    }
    return applied;
}

// Timeline and graph sources start in their own systems. A start begins at seekTimeSeconds, so it takes the place of a
// pending Seek.
bool StartsOnEnter(const Animator& animator)
{
    return animator.active && animator.autoPlayOnEnterPlayMode &&
           animator.source != AnimatorPlaybackSource::Timeline && animator.source != AnimatorPlaybackSource::Graph &&
           (animator.pendingCommand == AnimatorPlaybackCommand::None ||
            animator.pendingCommand == AnimatorPlaybackCommand::Seek);
}

// Whether queries leave out the Animator of `entity`: the entity, one above it or the component is switched off.
bool IsSwitchedOff(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.HasComponent<ECS::Disabled>(entity) || world.HasComponent<ECS::DisabledInHierarchy>(entity) ||
           world.HasComponent<ECS::ComponentDisabled<Animator>>(entity);
}

// Whether the start of `root` leaves `part`, a part under a nested Animator, as it is.
bool IsLeftByTheStart(const ECS::World& world, ECS::EntityHandle root, ECS::EntityHandle part)
{
    const auto* playback = world.GetComponent<AnimatorRef>(part);
    if (playback && (playback->IsDecided() || playback->ClipIndex != 0))
        return true;
    for (ECS::EntityHandle entity = part; entity != root;
         entity = world.GetComponent<Components::Parent>(entity)->Entity)
    {
        const auto* nested = world.GetComponent<Animator>(entity);
        // An Animator component that is switched off takes no command, so its parts play with the outer one.
        if (nested && nested->active && nested->pendingCommand != AnimatorPlaybackCommand::None &&
            nested->pendingCommand != AnimatorPlaybackCommand::Seek &&
            !world.HasComponent<ECS::ComponentDisabled<Animator>>(entity))
            return true;
    }
    return false;
}

void ApplyClipSpeedToSubtree(ECS::World& world, float32 speed, const std::vector<ECS::EntityHandle>& subtree)
{
    for (ECS::EntityHandle entity : subtree)
    {
        const auto* anim = world.GetComponent<AnimatorRef>(entity);
        if (!anim || !world.GetComponent<SkeletonRef>(entity) || anim->Speed == speed)
            continue;
        AnimatorRef updated = *anim;
        updated.Speed = speed;
        world.AddComponentImmediate(entity, updated);
    }
}

uint32_t ApplyClipCommandToSubtree(ECS::World& world,
                                   const Animator& animator,
                                   const std::vector<ECS::EntityHandle>& subtree,
                                   uint32_t clipIndex)
{
    const AnimatorPlaybackCommand command = animator.pendingCommand;
    const bool autoplay = command == AnimatorPlaybackCommand::Autoplay;
    const bool section = (autoplay || command == AnimatorPlaybackCommand::PlaySection)
        && animator.sectionEndSeconds > animator.sectionStartSeconds;
    const float32 blendSeconds =
        autoplay || command == AnimatorPlaybackCommand::PlayWithBlend ? animator.blendSeconds : 0.0f;

    uint32_t applied = 0;
    for (ECS::EntityHandle entity : subtree)
    {
        auto* anim = world.GetComponent<AnimatorRef>(entity);
        auto* skel = world.GetComponent<SkeletonRef>(entity);
        if (!anim || !skel)
            continue;
        ++applied;

        AnimatorRef updated = Playback::Snapshot(world, entity);
        switch (command)
        {
        case AnimatorPlaybackCommand::Pause:
            updated.Flags |= AnimatorRef::kFlag_Paused;
            break;
        case AnimatorPlaybackCommand::Seek:
            updated.AnchorTime = std::max(0.0f, animator.seekTimeSeconds);
            updated.Flags &= ~AnimatorRef::kFlag_Paused;
            // It opens its Animator to a start again, and none that is nested below.
            if (updated.ClipIndex == 0 && IsOwnPart(world, subtree.front(), entity))
                updated.PlaybackSerial &= ~AnimatorRef::kPlaybackSerial_Decided;
            break;
        case AnimatorPlaybackCommand::Play:
        case AnimatorPlaybackCommand::PlayWithBlend:
        case AnimatorPlaybackCommand::PlaySection:
        case AnimatorPlaybackCommand::Autoplay:
            Playback::SetAnimation(updated, clipIndex, blendSeconds);
            // Play is a hard cut: the clip that already plays starts again from 0.
            if (command == AnimatorPlaybackCommand::Play)
            {
                updated.ClearBlend();
                updated.AnchorTime = 0.0f;
            }
            if (section)
                updated.AnchorTime = animator.sectionStartSeconds;
            else if (autoplay)
                updated.AnchorTime = std::max(0.0f, animator.seekTimeSeconds);
            updated.Speed = AnimatorPlaybackSpeed(animator);
            updated.SectionStart = animator.sectionStartSeconds;
            updated.SectionEnd = animator.sectionEndSeconds;
            updated.Flags &= ~(AnimatorRef::kFlag_Paused | AnimatorRef::kFlag_Loop | AnimatorRef::kFlag_Section);
            if (animator.loop)
                updated.Flags |= AnimatorRef::kFlag_Loop;
            if (section)
                updated.Flags |= AnimatorRef::kFlag_Section;
            break;
        default:
            break;
        }
        if (autoplay ? IsOwnPart(world, subtree.front(), entity) : command != AnimatorPlaybackCommand::Seek)
            updated.PlaybackSerial |= AnimatorRef::kPlaybackSerial_Decided;
        Playback::Reanchor(world, entity, updated);
    }
    return applied;
}
} // namespace

uint32_t ResolvePlaybackClipIndex(const GUID& clipGuid,
                                  const GUID& sourceModel,
                                  const GUID& subtreeModel,
                                  AssetManager& assetManager,
                                  bool* sourcePending)
{
    if (sourcePending) *sourcePending = false;
    if (clipGuid.IsNull())
        return 0;
    auto& clipStore = ClipStore::Instance();
    if (const uint32_t clipIndex = clipStore.GetIndexIfPresent(clipGuid); clipIndex != 0)
        return clipIndex;

    const auto& registry = assetManager.GetRegistry();
    if (assetManager.GetAsset(clipGuid) || registry.HasAssetMetadata(clipGuid))
        return ResolveClipIndex(clipGuid, assetManager);

    GUID container = sourceModel;
    if (container.IsNull())
        container = registry.FindSubassetContainer(clipGuid);
    if (container.IsNull())
        container = subtreeModel;
    if (container.IsNull())
        return 0;
    container = registry.ResolveGuid(container);

    bool pending = false;
    SharedPtr<Asset> asset = TryAcquirePlaybackModel(assetManager, container, &pending);
    if (sourcePending) *sourcePending = pending;
    if (pending)
        return 0;
    auto* model = dynamic_cast<ModelAsset*>(asset.get());
    if (!model || !model->IsLoaded())
        return 0;
    return clipStore.GetIndexIfPresent(clipGuid);
}

uint32_t ResolveAnimatorClipIndex(const Components::Animator& animator,
                                  const GUID& fallbackModel, AssetManager& assetManager, bool* sourcePending)
{
    return ResolveAnimatorClipIndexImpl(animator, fallbackModel, assetManager, sourcePending);
}

void BootstrapSceneAnimators(ECS::World& world)
{
    auto& assetManager = EngineCore::GetInstance().GetAssetManager();
    BootstrapSceneAnimators(world, assetManager);
}

// Takes the parts that a start leaves alone out of `subtree`. False when it leaves nothing to start or to wait for.
static bool LeaveNestedParts(const ECS::World& world, AssetManager& assetManager,
                             std::vector<ECS::EntityHandle>& subtree)
{
    if (subtree.empty())
        return false;
    const ECS::EntityHandle root = subtree.front();
    const std::size_t left = std::erase_if(subtree, [&world, root](ECS::EntityHandle part) {
        return !IsOwnPart(world, root, part) && IsLeftByTheStart(world, root, part);
    });
    const auto hasPlayback = [&world](ECS::EntityHandle part) { return world.GetComponent<AnimatorRef>(part) != nullptr; };
    return left == 0 || std::ranges::any_of(subtree, hasPlayback) ||
           TargetIsPending(world, subtree, assetManager, FindInstanceModel(world, subtree));
}

void StartAnimatorFromSource(ECS::World& world, AssetManager& assetManager, Animator& animator,
                             std::vector<ECS::EntityHandle>& subtree)
{
    // All parts of a character begin together. A nested Animator shows whether it has a clip once its parts are bound.
    if (AwaitsBinding(world, subtree))
    {
        animator.pendingCommand = AnimatorPlaybackCommand::Autoplay;
        return;
    }
    if (!LeaveNestedParts(world, assetManager, subtree))
        return;
    animator.pendingCommand = AnimatorPlaybackCommand::None;
    const GUID target = FindInstanceModel(world, subtree);
    const ResolvedAnimatorPlayback playback = ResolveAnimatorPlayback(animator, target, assetManager);
    if (playback.ClipIndex == 0)
    {
        ApplyRestToSubtree(world, subtree);
        // A source still loading starts once it lands: ProcessClipAnimatorCommands retries it
        // every frame. A container that never leaves loading (a stalled decode) is retried for as
        // long as playback lasts: each frame, each such Animator collects its subtree twice, resolves
        // its source again (asset-manager and registry lookups) and rewrites the subtree's rest
        // pose.
        if (playback.SourcePending)
        {
            animator.pendingCommand = AnimatorPlaybackCommand::Autoplay;
            return;
        }
        // Nothing to wait for: the start ends here, so it is said once.
        if (animator.source == AnimatorPlaybackSource::Library ||
            animator.source == AnimatorPlaybackSource::Controller)
            WarnNothingToPlay(animator, playback);
        else
            Logger::Log::Warning("Animator: could not resolve clip (clipGuid={}, animation='{}', source: {})",
                                 animator.clipGuid.ToGuid().ToString(), animator.AssignedAnimation(),
                                 DescribeClipSource(animator));
        return;
    }

    const auto clip = ClipStore::Instance().Get(playback.ClipIndex);
    if (!clip || clip->IsEmpty())
    {
        if (clip)
            Logger::Log::Warning("Animator: clip {} of '{}' has no length and no key, so it cannot play; it stays at "
                                 "rest. Add a key to the animation in its source file.",
                                 clip->GetGUID().ToString(), clip->GetName());
        else
            Logger::Log::Warning("Animator: no clip is loaded at clip index {}, so nothing plays; it stays at rest. "
                                 "Import the clip's source file again.",
                                 playback.ClipIndex);
        ApplyRestToSubtree(world, subtree);
        return;
    }

    const bool section = animator.sectionEndSeconds > animator.sectionStartSeconds;
    if (!ApplyPlayStateToSubtree(world, subtree, playback.ClipIndex, playback.TimeSeconds, playback.SpeedScale,
                                 playback.Loop, animator.blendSeconds, section, animator.sectionStartSeconds,
                                 animator.sectionEndSeconds))
    {
        if (TargetIsPending(world, subtree, assetManager, target))
            animator.pendingCommand = AnimatorPlaybackCommand::Autoplay;
        else
            Logger::Log::Warning(
                "Animator: clip {} resolved but no entity in the subtree carries "
                "AnimatorRef+SkeletonRef — the model likely loaded unskinned (bind pose)",
                playback.ClipIndex);
        return;
    }
    Logger::Log::Info("Animator: playing clip index {} ({:.2f} s) from its {} source", playback.ClipIndex,
                      clip->GetDuration(), DescribeSourceKind(animator.source));
}

// The inner of two nested ones first: its pose subtree is the smaller.
static void SortInnerFirst(std::vector<SizedPoseRoot>& roots)
{
    std::ranges::sort(roots);
}

// The Animators that a start of `sortedRoots`, or of the whole world, takes, also the ones that are switched off: the
// inner of two nested ones first.
static std::vector<ECS::EntityHandle> AnimatorsToStart(ECS::World& world,
                                                       const std::vector<ECS::EntityHandle>* sortedRoots)
{
    std::vector<ECS::EntityHandle> subtree;
    Components::ParentRelationIndex parentIndex;
    std::vector<SizedPoseRoot> sized;
    world.Query<ECS::Read<Animator>>().IncludeDisabled().Each([&](ECS::EntityHandle rootEntity,
                                                                   const Animator& animator) {
        if (!StartsOnEnter(animator) || (sortedRoots && !std::ranges::binary_search(*sortedRoots, rootEntity)))
            return;
        CollectPoseSubtree(world, rootEntity, parentIndex, subtree);
        const bool decided = std::ranges::any_of(subtree, [&world, rootEntity](ECS::EntityHandle entity) {
            const auto* part = world.GetComponent<AnimatorRef>(entity);
            return part && part->IsDecided() && IsOwnPart(world, rootEntity, entity);
        });
        if (!decided)
            sized.emplace_back(subtree.size(), rootEntity);
    });
    SortInnerFirst(sized);
    std::vector<ECS::EntityHandle> roots;
    roots.reserve(sized.size());
    for (const auto& [size, rootEntity] : sized)
        roots.push_back(rootEntity);
    return roots;
}

bool LeaveStartUntilSwitchedOn(ECS::World& world, ECS::EntityHandle animatorEntity)
{
    if (!IsSwitchedOff(world, animatorEntity))
        return false;
    if (StartsOnEnter(*world.GetComponent<Animator>(animatorEntity)))
        world.GetComponentForWrite<Animator>(animatorEntity)->pendingCommand = AnimatorPlaybackCommand::Autoplay;
    return true;
}

void BootstrapSceneAnimators(ECS::World& world, AssetManager& assetManager,
                             const std::vector<ECS::EntityHandle>* sortedRoots)
{
    std::vector<ECS::EntityHandle> subtree;
    Components::ParentRelationIndex parentIndex;
    std::vector<ECS::EntityHandle> clipRoots;
    for (const ECS::EntityHandle rootEntity : AnimatorsToStart(world, sortedRoots))
    {
        if (LeaveStartUntilSwitchedOn(world, rootEntity))
            continue;
        CollectPoseSubtree(world, rootEntity, parentIndex, subtree);
        Animator& animator = *world.GetComponentForWrite<Animator>(rootEntity);
        StartAnimatorFromSource(world, assetManager, animator, subtree);
        if (animator.source == AnimatorPlaybackSource::Clip)
            clipRoots.push_back(rootEntity);
    }
    RecordAppliedClipSpeeds(world, clipRoots);
}

void QueueSceneAnimatorStarts(ECS::World& world, const std::vector<ECS::EntityHandle>* sortedRoots)
{
    for (const ECS::EntityHandle rootEntity : AnimatorsToStart(world, sortedRoots))
        world.GetComponentForWrite<Animator>(rootEntity)->pendingCommand = AnimatorPlaybackCommand::Autoplay;
}

void ProcessClipAnimatorCommands(ECS::World& world,
                                 AssetManager& assetManager,
                                 Components::ParentRelationIndex& parentIndex,
                                 ClipCommandScratch& scratch)
{
    std::vector<ECS::EntityHandle>& subtree = scratch.Subtree;
    scratch.Starts.clear();
    scratch.Commands.clear();
    world.Query<ECS::Read<Animator>>().Each([&](ECS::EntityHandle rootEntity, const Animator& pending) {
        if (!pending.active || pending.pendingCommand == AnimatorPlaybackCommand::None)
            return;

        if (pending.source == AnimatorPlaybackSource::Timeline ||
            pending.source == AnimatorPlaybackSource::Graph)
            return;

        if (pending.pendingCommand != AnimatorPlaybackCommand::Autoplay)
        {
            scratch.Commands.push_back(rootEntity);
            return;
        }
        CollectPoseSubtree(world, rootEntity, parentIndex, subtree);
        scratch.Starts.emplace_back(subtree.size(), rootEntity);
    });
    SortInnerFirst(scratch.Starts);

    std::vector<ECS::EntityHandle> untrackedRoots;
    const auto apply = [&](ECS::EntityHandle rootEntity) {
        // Only an animator with a command of its own to take gets the write grant, so the others are not marked changed.
        Animator& animator = *world.GetComponentForWrite<Animator>(rootEntity);

        // A game takes a start that waits back with autoPlayOnEnterPlayMode.
        if (animator.pendingCommand == AnimatorPlaybackCommand::Autoplay && !animator.autoPlayOnEnterPlayMode)
        {
            animator.pendingCommand = AnimatorPlaybackCommand::None;
            return;
        }

        if (animator.source != AnimatorPlaybackSource::Clip)
        {
            // Retry a library or controller start while its source loads or its target awaits binding.
            if (animator.pendingCommand == AnimatorPlaybackCommand::Autoplay &&
                (animator.source == AnimatorPlaybackSource::Library ||
                 animator.source == AnimatorPlaybackSource::Controller))
            {
                animator.pendingCommand = AnimatorPlaybackCommand::None;
                CollectPoseSubtree(world, rootEntity, parentIndex, subtree);
                StartAnimatorFromSource(world, assetManager, animator, subtree);
                return;
            }
            Logger::Log::Warning(
                "ProcessClipAnimatorCommands: dropping pendingCommand on non-Clip Animator (source={})",
                static_cast<int>(animator.source));
            animator.pendingCommand = AnimatorPlaybackCommand::None;
            return;
        }

        CollectPoseSubtree(world, rootEntity, parentIndex, subtree);

        const AnimatorPlaybackCommand command = animator.pendingCommand;
        if (command == AnimatorPlaybackCommand::Autoplay && AwaitsBinding(world, subtree))
            return;
        if (command == AnimatorPlaybackCommand::Autoplay && !LeaveNestedParts(world, assetManager, subtree))
        {
            animator.pendingCommand = AnimatorPlaybackCommand::None;
            return;
        }
        const GUID target = FindInstanceModel(world, subtree);
        if (command == AnimatorPlaybackCommand::Stop || command == AnimatorPlaybackCommand::Pause)
        {
            const uint32_t applied = command == AnimatorPlaybackCommand::Stop
                                         ? ApplyRestToSubtree(world, subtree, AnimatorRef::kPlaybackSerial_Decided)
                                         : ApplyClipCommandToSubtree(world, animator, subtree, 0);
            // Like a Play, it waits for a model that is not bound yet, so that a load's reveal does not start it.
            if (applied == 0 && TargetIsPending(world, subtree, assetManager, target))
                return;
            animator.pendingCommand = AnimatorPlaybackCommand::None;
            return;
        }

        if (command == AnimatorPlaybackCommand::Seek)
        {
            ApplyClipCommandToSubtree(world, animator, subtree, 0);
            animator.pendingCommand = AnimatorPlaybackCommand::None;
            return;
        }

        bool sourcePending = false;
        const uint32_t clipIndex = ResolveAnimatorClipIndex(animator, target, assetManager, &sourcePending);
        if (clipIndex == 0)
        {
            if (sourcePending) return;
            Logger::Log::Warning(
                "ProcessClipAnimatorCommands: could not resolve clip (clipGuid={}, animation='{}', source: {})",
                animator.clipGuid.ToGuid().ToString(),
                animator.AssignedAnimation(),
                DescribeClipSource(animator));
            animator.pendingCommand = AnimatorPlaybackCommand::None;
            return;
        }

        if (ApplyClipCommandToSubtree(world, animator, subtree, clipIndex) == 0)
        {
            if (TargetIsPending(world, subtree, assetManager, target))
                return;
            Logger::Log::Warning(
                "ProcessClipAnimatorCommands: clip {} resolved but no entity in the subtree carries "
                "AnimatorRef+SkeletonRef — the model likely loaded unskinned (bind pose)",
                clipIndex);
        }
        animator.pendingCommand = AnimatorPlaybackCommand::None;
        // An add can move a parented root, and the index builds again after it: the adds wait for the last subtree.
        const auto* state = world.GetComponent<ClipPlaybackState>(rootEntity);
        if (!state)
            untrackedRoots.push_back(rootEntity);
        else if (state->appliedSpeedScale != animator.speedScale)
            world.GetComponentForWrite<ClipPlaybackState>(rootEntity)->appliedSpeedScale = animator.speedScale;
    };
    for (const auto& [size, rootEntity] : scratch.Starts)
        apply(rootEntity);
    for (const ECS::EntityHandle rootEntity : scratch.Commands)
        apply(rootEntity);
    RecordAppliedClipSpeeds(world, untrackedRoots);
}

void ProcessClipAnimatorCommands(ECS::World& world)
{
    ProcessClipAnimatorCommands(world, EngineCore::GetInstance().GetAssetManager());
}

void ProcessClipAnimatorCommands(ECS::World& world, AssetManager& assetManager)
{
    Components::ParentRelationIndex parentIndex;
    ClipCommandScratch scratch;
    ProcessClipAnimatorCommands(world, assetManager, parentIndex, scratch);
}

void RecordAppliedClipSpeeds(ECS::World& world, const std::vector<ECS::EntityHandle>& roots)
{
    for (ECS::EntityHandle rootEntity : roots)
    {
        const float32 speedScale = world.GetComponent<Animator>(rootEntity)->speedScale;
        if (auto* state = world.GetComponentForWrite<ClipPlaybackState>(rootEntity))
            state->appliedSpeedScale = speedScale;
        else
            world.AddComponentImmediate(rootEntity, ClipPlaybackState{speedScale});
    }
}

void ApplyClipAnimatorSpeeds(ECS::World& world, Components::ParentRelationIndex& parentIndex, ClipSpeedScratch& scratch)
{
    scratch.UntrackedRoots.clear();
    scratch.ChangedRoots.clear();
    world.Query<ECS::Read<Animator>>().Each([&](ECS::EntityHandle rootEntity, const Animator& animator) {
        if (!animator.active || animator.source != AnimatorPlaybackSource::Clip)
            return;
        const auto* state = world.GetComponent<ClipPlaybackState>(rootEntity);
        if (!state)
            scratch.UntrackedRoots.push_back(rootEntity);
        else if (state->appliedSpeedScale != animator.speedScale)
            scratch.ChangedRoots.push_back(rootEntity);
    });

    // A start or a Play command records the speedScale it applies. A root with no record has not
    // started, so its start applies the speed: record speedScale only.
    RecordAppliedClipSpeeds(world, scratch.UntrackedRoots);

    for (ECS::EntityHandle rootEntity : scratch.ChangedRoots)
    {
        const Animator* animator = world.GetComponent<Animator>(rootEntity);
        const float32 speedScale = animator->speedScale;
        CollectPoseSubtree(world, rootEntity, parentIndex, scratch.Subtree);
        ApplyClipSpeedToSubtree(world, AnimatorPlaybackSpeed(*animator), scratch.Subtree);
        world.GetComponentForWrite<ClipPlaybackState>(rootEntity)->appliedSpeedScale = speedScale;
    }
}

} // namespace GameEngine::Engine::Renderer
