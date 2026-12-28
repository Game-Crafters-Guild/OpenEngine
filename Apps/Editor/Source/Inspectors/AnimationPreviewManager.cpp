#include "Inspectors/AnimationPreviewManager.h"
#include "PlayMode/AnimationPlayModeHelpers.h"

#include "Assets/AssetManager.h"
#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/AnimationClip.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"

#include <vector>

namespace GameEngine::Editor
{

namespace
{

using PreviewMap = FlatMap<ECS::EntityHandle, AnimationPreviewManager::PreviewState>;

// entity -> originally-requested clip GUID (may be null = "use embedded default").
using PendingMap = FlatMap<ECS::EntityHandle, GUID>;

PreviewMap& GetActivePreviews()
{
    static PreviewMap s_Previews;
    return s_Previews;
}

PendingMap& GetPendingPreviews()
{
    static PendingMap s_Pending;
    return s_Pending;
}

// The model GUID backing this entity's subtree, or null if none is referenced.
GUID SubtreeModelGuid(ECS::World& world, ECS::EntityHandle rootEntity)
{
    std::vector<ECS::EntityHandle> subtree;
    Components::ParentRelationIndex parentIndex;
    Engine::Renderer::CollectPoseSubtree(world, rootEntity, parentIndex, subtree);
    return Engine::Renderer::FindInstanceModel(world, subtree);
}

// The Animation system runs only in Play; a preview that runs lets it run in edit mode too.
void UpdateAnimationEditModeAllowance()
{
    auto* loop = EngineCore::GetInstance().GetRenderingLoop();
    ECS::SystemManager* systems = loop ? loop->GetSystemManager() : nullptr;
    if (systems)
        systems->SetAllowedInEditMode<Engine::Renderer::AnimationSystem>(!GetActivePreviews().Empty());
}

// Puts the skeleton runtimes of `subtree` back in their bind pose, so the body and its sockets draw what they draw
// before any preview. No producer writes a runtime whose clip is cleared, so without this the last pose stays.
void ShowBindPose(ECS::World& world, const std::vector<ECS::EntityHandle>& subtree)
{
    auto& store = Engine::Renderer::SkeletonStore::Instance();
    for (ECS::EntityHandle entity : subtree)
    {
        const auto* skeletonRef = world.GetComponent<Components::SkeletonRef>(entity);
        if (skeletonRef && skeletonRef->runtimeId != 0)
            store.ShowBindPose(skeletonRef->runtimeId);
    }
}

} // namespace

AnimationPreviewManager::EnableResult AnimationPreviewManager::TryResolveAndEnable(
    ECS::World& world, ECS::EntityHandle rootEntity, const GUID& clipGuid, bool logOnFailure)
{
    auto& am = EngineCore::GetInstance().GetAssetManager();

    GUID effectiveClipGuid = clipGuid;
    if (effectiveClipGuid.IsNull())
        effectiveClipGuid = ResolveDefaultEmbeddedClip(world, rootEntity, am).clipGuid;

    if (!effectiveClipGuid.IsNull())
    {
        uint32_t clipIndex = ResolveClipIndexForEntity(world, rootEntity, effectiveClipGuid, am);
        if (clipIndex != 0)
        {
            PreviewState entry{};
            Components::ParentRelationIndex parentIndex;
            Engine::Renderer::CollectPoseSubtree(world, rootEntity, parentIndex, entry.subtree);

            auto resolved = Engine::Renderer::ClipStore::Instance().Get(clipIndex);
            entry.clipIndex = clipIndex;
            entry.clipGuid = effectiveClipGuid;
            entry.duration = resolved ? resolved->GetDuration() : 0.0f;

            const auto* animator = world.GetComponent<Components::Animator>(rootEntity);
            entry.speed = animator ? std::max(0.0f, animator->speedScale) : 1.0f;
            const bool loop = animator ? animator->loop : true;

            ApplyAnimatorPlayState(world, entry.subtree, clipIndex, 0.0f, entry.speed, loop);
            const size_t subtreeSize = entry.subtree.size();
            const float durationCopy = entry.duration;
            GetActivePreviews().InsertOrAssign(rootEntity, std::move(entry));

            UpdateAnimationEditModeAllowance();
            Logger::Log::Info(
                "AnimationPreview: enabled for entity {} clipIdx={} duration={:.2f}s subtree={}",
                rootEntity.ToString(), clipIndex, durationCopy, subtreeSize);
            return EnableResult::Enabled;
        }
    }

    // Couldn't resolve a clip. If the subtree references a model that isn't
    // resident yet, the load was just kicked (non-blocking) — treat as pending
    // and retry once it loads rather than reporting a failure.
    const GUID modelGuid = SubtreeModelGuid(world, rootEntity);
    if (!modelGuid.IsNull() && !am.GetAsset(modelGuid))
        return EnableResult::Pending;

    if (logOnFailure)
    {
        if (clipGuid.IsNull())
            Logger::Log::Warning("AnimationPreview: no clip assigned for entity {}", rootEntity.ToString());
        else
            Logger::Log::Warning("AnimationPreview: could not resolve clip {} (entity {})",
                                 clipGuid.ToCompactString(), rootEntity.ToString());
    }
    return EnableResult::Failed;
}

bool AnimationPreviewManager::EnablePreview(ECS::World& world, ECS::EntityHandle rootEntity,
                                            const GUID& clipGuid)
{
    auto& previews = GetActivePreviews();

    // Already active — switch clip instead
    if (previews.Contains(rootEntity))
        return SwitchClip(world, rootEntity, clipGuid);

    // First attempt: suppress the failure warning so a still-loading model
    // registers as pending instead of logging.
    switch (TryResolveAndEnable(world, rootEntity, clipGuid, /*logOnFailure*/ false))
    {
        case EnableResult::Enabled:
            GetPendingPreviews().Erase(rootEntity);
            return true;
        case EnableResult::Pending:
            GetPendingPreviews().InsertOrAssign(rootEntity, clipGuid);
            return true; // pending, not a hard failure
        case EnableResult::Failed:
            // Re-run once with logging to emit the genuine warning.
            (void)TryResolveAndEnable(world, rootEntity, clipGuid, /*logOnFailure*/ true);
            return false;
    }
    return false;
}

void AnimationPreviewManager::TickPending(ECS::World& world)
{
    auto& pending = GetPendingPreviews();
    if (pending.Empty())
        return;

    auto& am = EngineCore::GetInstance().GetAssetManager();

    // TryResolveAndEnable writes only the active previews, so the pending map stays as it is in the loop.
    std::vector<ECS::EntityHandle> finished;
    for (const auto& [root, clipGuid] : pending)
    {
        if (!world.IsValid(root))
        {
            finished.push_back(root);
            continue;
        }

        // Still loading? Keep waiting.
        const GUID modelGuid = SubtreeModelGuid(world, root);
        if (!modelGuid.IsNull() && !am.GetAsset(modelGuid))
            continue;

        // Model is resident (or none referenced). Resolve once, logging a
        // genuine no-clip failure since the model is no longer the holdup.
        // A Pending result means the model load was kicked again between the check and resolve; keep waiting.
        if (TryResolveAndEnable(world, root, clipGuid, /*logOnFailure*/ true) != EnableResult::Pending)
            finished.push_back(root);
    }
    for (const ECS::EntityHandle root : finished)
        pending.Erase(root);
}

void AnimationPreviewManager::DisablePreview(ECS::World& world, ECS::EntityHandle rootEntity)
{
    auto& previews = GetActivePreviews();

    // A deselect/clear should also cancel a not-yet-resolved pending retry.
    GetPendingPreviews().Erase(rootEntity);

    PreviewState* preview = previews.Find(rootEntity);
    if (!preview)
        return;

    ApplyAnimatorRestState(world, preview->subtree);
    ShowBindPose(world, preview->subtree);
    previews.Erase(rootEntity);

    UpdateAnimationEditModeAllowance();
}

bool AnimationPreviewManager::SwitchClip(ECS::World& world, ECS::EntityHandle rootEntity,
                                         const GUID& clipGuid)
{
    auto& previews = GetActivePreviews();

    // If this entity's preview is still pending (model loading), just retarget
    // the requested clip — it'll resolve on the next TickPending.
    if (GUID* pendingClip = GetPendingPreviews().Find(rootEntity))
    {
        *pendingClip = clipGuid;
        return true;
    }

    PreviewState* preview = previews.Find(rootEntity);
    if (!preview)
        return false;

    PreviewState& entry = *preview;
    auto& am = EngineCore::GetInstance().GetAssetManager();

    uint32_t clipIndex = ResolveClipIndexForEntity(world, rootEntity, clipGuid, am);
    if (clipIndex == 0)
        return false;

    auto resolved = Engine::Renderer::ClipStore::Instance().Get(clipIndex);
    entry.clipIndex = clipIndex;
    entry.clipGuid = clipGuid;
    entry.duration = resolved ? resolved->GetDuration() : 0.0f;

    // Update ClipIndex and restart at 0, but preserve existing Flags and Speed.
    for (ECS::EntityHandle e : entry.subtree)
    {
        auto* anim = world.GetComponent<Components::AnimatorRef>(e);
        auto* skel = world.GetComponent<Components::SkeletonRef>(e);
        if (!anim || !skel)
            continue;

        Components::AnimatorRef updated = Engine::Renderer::Playback::Snapshot(world, e);
        updated.ClipIndex = clipIndex;
        updated.AnchorTime = 0.0f;
        Engine::Renderer::Playback::Reanchor(world, e, updated);
    }

    return true;
}

void AnimationPreviewManager::SetPaused(ECS::World& world, ECS::EntityHandle rootEntity, bool paused)
{
    auto& previews = GetActivePreviews();
    PreviewState* preview = previews.Find(rootEntity);
    if (!preview)
        return;

    for (ECS::EntityHandle e : preview->subtree)
    {
        auto* anim = world.GetComponent<Components::AnimatorRef>(e);
        auto* skel = world.GetComponent<Components::SkeletonRef>(e);
        if (!anim || !skel)
            continue;

        Components::AnimatorRef updated = Engine::Renderer::Playback::Snapshot(world, e);
        if (paused)
            updated.Flags |= Components::AnimatorRef::kFlag_Paused;
        else
            updated.Flags &= ~Components::AnimatorRef::kFlag_Paused;
        Engine::Renderer::Playback::Reanchor(world, e, updated);
    }
}

void AnimationPreviewManager::SetSpeed(ECS::World& world, ECS::EntityHandle rootEntity, float speed)
{
    auto& previews = GetActivePreviews();
    PreviewState* preview = previews.Find(rootEntity);
    if (!preview)
        return;

    preview->speed = speed;

    for (ECS::EntityHandle e : preview->subtree)
    {
        auto* anim = world.GetComponent<Components::AnimatorRef>(e);
        auto* skel = world.GetComponent<Components::SkeletonRef>(e);
        if (!anim || !skel)
            continue;

        Components::AnimatorRef updated = *anim;
        updated.Speed = speed;
        world.AddComponentImmediate(e, updated);
    }
}

void AnimationPreviewManager::SetTime(ECS::World& world, ECS::EntityHandle rootEntity, float time)
{
    auto& previews = GetActivePreviews();
    PreviewState* preview = previews.Find(rootEntity);
    if (!preview)
        return;

    for (ECS::EntityHandle e : preview->subtree)
    {
        auto* anim = world.GetComponent<Components::AnimatorRef>(e);
        auto* skel = world.GetComponent<Components::SkeletonRef>(e);
        if (!anim || !skel)
            continue;

        Components::AnimatorRef updated = Engine::Renderer::Playback::Snapshot(world, e);
        updated.AnchorTime = time;
        Engine::Renderer::Playback::Reanchor(world, e, updated);
    }
}

bool AnimationPreviewManager::IsPreviewActive(ECS::EntityHandle rootEntity)
{
    return GetActivePreviews().Contains(rootEntity);
}

const AnimationPreviewManager::PreviewState* AnimationPreviewManager::GetState(ECS::EntityHandle rootEntity)
{
    auto& previews = GetActivePreviews();
    PreviewState* preview = previews.Find(rootEntity);
    if (!preview)
        return nullptr;
    return preview;
}

void AnimationPreviewManager::DisableAllPreviews(ECS::World& world)
{
    auto& previews = GetActivePreviews();
    for (auto& [key, entry] : previews)
    {
        ApplyAnimatorRestState(world, entry.subtree);
        ShowBindPose(world, entry.subtree);
    }

    previews.Clear();
    GetPendingPreviews().Clear();
    UpdateAnimationEditModeAllowance();
}

} // namespace GameEngine::Editor
