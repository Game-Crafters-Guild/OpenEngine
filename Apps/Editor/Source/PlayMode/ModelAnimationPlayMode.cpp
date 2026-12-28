#include "PlayMode/ModelAnimationPlayMode.h"
#include "PlayMode/AnimationPlayModeHelpers.h"

#include "Animation/AnimationTimeline.h"
#include "Assets/AssetManager.h"
#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/Animation/SkeletonRef.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::Components;

namespace GameEngine::Editor
{

void ApplyAnimatorOnEnterPlayMode(ECS::World& world)
{
    auto& am = EngineCore::GetInstance().GetAssetManager();
    Components::ParentRelationIndex parentIndex;
    ApplyAnimatorOnEnterPlayMode(world, am, parentIndex);
}

namespace
{

// An animator to start, and its pose subtree as a range of the list that holds every subtree.
struct AnimatorStart
{
    ECS::EntityHandle Root;
    std::size_t First = 0;
    std::size_t Count = 0;
};

// Shows the timeline of the started root at the time of its playback state. The root's Animator is read here, after
// the start added that state: the add moves the root, and a reference taken before it reads the row's next entity.
void ApplyTimelineAtStart(ECS::World& world, AssetManager& am, ECS::EntityHandle rootEntity,
                          const std::vector<ECS::EntityHandle>& subtree, Components::ParentRelationIndex& parentIndex)
{
    const Components::Animator* animator = world.GetComponent<Components::Animator>(rootEntity);
    const TimelinePlaybackState* state = world.GetComponent<TimelinePlaybackState>(rootEntity);
    if (!animator || !state)
        return;

    // A timeline still loading is not shown here; the playback system starts it when it arrives.
    std::shared_ptr<const Animation::CompiledTimeline> compiled;
    if (Engine::Renderer::RequestCompiledTimeline(am, animator->timelineGuid.ToGuid(), compiled) !=
        Engine::Renderer::TimelineRequest::Ready)
        return;

    Animation::TimelineEvaluateOptions options;
    options.Loop = animator->loop;
    options.DurationOverride = compiled->Duration;
    Animation::TimelineEvaluationResult evaluation;
    Animation::EvaluateTimeline(compiled->Content, state->timeSeconds, state->timeSeconds, evaluation, options);
    Engine::Renderer::TimelinePlaybackApplyContext context;
    context.world = &world;
    context.rootEntity = rootEntity;
    context.assetManager = &am;
    context.subtree = &subtree;
    context.rootNodePath = animator->RootNode();
    context.speedScale = animator->speedScale;
    context.loop = animator->loop;
    context.audioMaxPolyphony = std::max(1u, animator->audioMaxPolyphony);
    Engine::Renderer::TimelineValueTargets valueTargets;
    Engine::Renderer::ApplyTimelineEvaluation(compiled->Content, evaluation, context, parentIndex, valueTargets);
}

// Returns true when it started a timeline, whose first frame ApplyTimelineAtStart then shows.
[[nodiscard]] bool StartAnimatorPlayback(ECS::World& world, AssetManager& am, ECS::EntityHandle rootEntity,
                                         Components::Animator& animator, std::vector<ECS::EntityHandle>& subtree)
{
    if (animator.pendingCommand != AnimatorPlaybackCommand::None)
        return false;

    if (!animator.active || !animator.autoPlayOnEnterPlayMode)
    {
        ApplyAnimatorRestState(world, subtree);
        return false;
    }

    // Clip playback acquires its own source model without blocking
    // (ResolveAnimatorClipIndex); the other sources still need the
    // entity's model resident so its embedded clips are registered.
    const GUID modelGuid = Engine::Renderer::FindInstanceModel(world, subtree);
    if (!modelGuid.IsNull() && animator.source != AnimatorPlaybackSource::Clip)
    {
        SharedPtr<Asset> modelAsset = TryAcquireModelAsset(am, modelGuid);
        if (modelAsset && modelAsset->GetType() != AssetType::Model)
        {
            Logger::Log::Warning("Animator: asset {} is not a model (type {})",
                modelGuid.ToCompactString(),
                static_cast<int>(modelAsset->GetType()));
            ApplyAnimatorRestState(world, subtree);
            return false;
        }
    }

    Logger::Log::Debug("Animator: starting playback, clip={} subtreeSize={}",
        animator.clipGuid.ToGuid().ToCompactString(), subtree.size());

    if (animator.source == AnimatorPlaybackSource::Graph)
        return false;

    if (animator.source == AnimatorPlaybackSource::Timeline)
    {
        TimelinePlaybackState playbackState;
        playbackState.playing = animator.autoPlayOnEnterPlayMode;
        playbackState.timeSeconds = std::max(0.0f, animator.seekTimeSeconds);
        playbackState.previousTimeSeconds = playbackState.timeSeconds;
        Engine::Renderer::EnsureTimelinePlaybackState(world, rootEntity, playbackState);
        return true;
    }

    Engine::Renderer::StartAnimatorFromSource(world, am, animator, subtree);
    return false;
}

// Copies the pose subtree of `start` out of the list that holds every subtree.
void TakeSubtree(const std::vector<ECS::EntityHandle>& subtrees, const AnimatorStart& start,
                 std::vector<ECS::EntityHandle>& outSubtree)
{
    const auto first = subtrees.begin() + static_cast<std::ptrdiff_t>(start.First);
    outSubtree.assign(first, first + static_cast<std::ptrdiff_t>(start.Count));
}

} // namespace

void ApplyAnimatorOnEnterPlayMode(ECS::World& world, AssetManager& am, Components::ParentRelationIndex& parentIndex)
{
    // Every subtree is read before the first start. A start adds components (a timeline start adds its playback
    // state), and an add that moves a parented entity makes the index rebuild at its next read.
    std::vector<AnimatorStart> starts;
    std::vector<ECS::EntityHandle> subtrees;
    std::vector<ECS::EntityHandle> subtree;
    world.Query<ECS::Read<Components::Animator>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle rootEntity, const Components::Animator&)
        {
            Engine::Renderer::CollectPoseSubtree(world, rootEntity, parentIndex, subtree);
            starts.push_back({rootEntity, subtrees.size(), subtree.size()});
            subtrees.insert(subtrees.end(), subtree.begin(), subtree.end());
        });

    // First those that stay at rest, then the inner of two nested ones, whose pose subtree is the smaller: a start leaves
    // the parts that play already.
    std::ranges::stable_sort(starts, {}, [&world](const AnimatorStart& start) {
        const auto* animator = world.GetComponent<Components::Animator>(start.Root);
        return std::pair(animator->active && animator->autoPlayOnEnterPlayMode, start.Count);
    });

    std::vector<ECS::EntityHandle> clipRoots;
    std::vector<AnimatorStart> timelineStarts;
    for (const AnimatorStart& start : starts)
    {
        // The list holds handles: read the Animator again, as an earlier timeline start moves rows of this archetype.
        Components::Animator* animator = world.GetComponentForWrite<Components::Animator>(start.Root);
        if (!animator || Engine::Renderer::LeaveStartUntilSwitchedOn(world, start.Root))
            continue;
        // Read before the start: a start that adds a component to the root moves its Animator.
        const bool clipSource = animator->source == AnimatorPlaybackSource::Clip;
        TakeSubtree(subtrees, start, subtree);
        if (StartAnimatorPlayback(world, am, start.Root, *animator, subtree))
            timelineStarts.push_back(start);
        if (clipSource)
            clipRoots.push_back(start.Root);
    }

    // The tracks find their targets through the index, so every timeline start above moves its root first: the index
    // builds again once here, and not once for each timeline.
    for (const AnimatorStart& start : timelineStarts)
    {
        TakeSubtree(subtrees, start, subtree);
        ApplyTimelineAtStart(world, am, start.Root, subtree, parentIndex);
    }
    Engine::Renderer::RecordAppliedClipSpeeds(world, clipRoots);
}

} // namespace GameEngine::Editor
