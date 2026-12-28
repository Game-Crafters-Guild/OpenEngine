#pragma once

#include "Animation/AnimationTimeline.h"
#include "AssetCore/GUID.h"
#include "Audio/AudioHandles.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/HierarchyQueries.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class AssetManager;
namespace Audio
{
class AudioSystem;
}
namespace Components
{
struct Animator;
}
namespace ECS
{
class World;
}
} // namespace GameEngine

namespace GameEngine::Engine::Renderer
{

uint32_t ResolveClipIndex(const GUID& clipGuid, AssetManager& assetManager);

/// What a request for a compiled timeline found.
enum class TimelineRequest : uint8
{
    Ready,   ///< The timeline is loaded and compiled.
    Pending, ///< The load runs; ask again on a later frame.
    Failed   ///< The load failed or the asset is not a timeline; it is not retried until its file changes.
};

/// The compiled timeline of `timelineGuid`, or Pending after it asks for the load. It never waits, so
/// a system can call it in its update. `outCompiled` is set only when the result is Ready.
TimelineRequest RequestCompiledTimeline(AssetManager& assetManager,
                                        const GUID& timelineGuid,
                                        std::shared_ptr<const Animation::CompiledTimeline>& outCompiled);

/// `root` first, then every entity under it level by level, without each BoneSocket under `root` and its subtree: the
/// entities whose pose the animation of `root` drives. Empty when `root` is not valid. It asks no memory when
/// `outSubtree` holds the subtree's size and `index` does not rebuild.
void CollectPoseSubtree(ECS::World& world,
                        ECS::EntityHandle root,
                        Components::ParentRelationIndex& index,
                        std::vector<ECS::EntityHandle>& outSubtree);

/// True when `animator` is active and plays an animation graph. Below another Animator, such an Animator poses a
/// character of its own, for example a rider on a mount.
bool PlaysGraph(const Components::Animator* animator);

/// Takes each entity below `subtree[0]` whose Animator PlaysGraph out of `subtree` (a pose subtree from
/// CollectPoseSubtree), with all below it: the other characters. `others` is memory that the caller keeps.
void LeaveOutOtherCharacters(const ECS::World& world,
                             std::vector<ECS::EntityHandle>& subtree,
                             FastHashSet<uint64>& others);

/// The model that `subtree` (a pose subtree from CollectPoseSubtree) animates: the source model of the first entity
/// whose SkeletonRef names one, else of the first entity whose MeshRenderer names one. A model root names its model
/// in its SkeletonRef, so the model is found also when every drawn part sits under a node carrier. Null when none does.
GUID FindInstanceModel(const ECS::World& world, const std::vector<ECS::EntityHandle>& subtree);

struct ResolvedTimelineAnimationClip
{
    uint32_t clipIndex = 0;
    float32 localTimeSeconds = 0.0f;
    float32 weight = 1.0f;
};

bool PickDominantAnimationClip(const Animation::TimelineEvaluationResult& evaluation,
                               AssetManager& assetManager,
                               ResolvedTimelineAnimationClip& outClip);

/// What ApplyTimelineEvaluation reads and writes. It applies nothing while world, assetManager or subtree is null.
struct TimelinePlaybackApplyContext
{
    ECS::World* world = nullptr;
    ECS::EntityHandle rootEntity;
    AssetManager* assetManager = nullptr;
    ::GameEngine::Audio::AudioSystem* audioSystem = nullptr;
    const std::vector<ECS::EntityHandle>* subtree = nullptr;
    std::string_view rootNodePath;
    float32 speedScale = 1.0f;
    bool loop = true;
    uint32_t audioMaxPolyphony = 32;
    std::vector<::GameEngine::Audio::AudioEmitterHandle>* activeVoices = nullptr;
};

/// The working list of ApplyTimelineEvaluation: the entity that each value sample drives. Keep one from frame to
/// frame, so a steady frame asks no memory for the list.
class TimelineValueTargets
{
    friend void ApplyTimelineEvaluation(const Animation::Timeline& timeline,
                                        const Animation::TimelineEvaluationResult& evaluation,
                                        const TimelinePlaybackApplyContext& context,
                                        Components::ParentRelationIndex& parentIndex,
                                        TimelineValueTargets& valueTargets);

    // In the order of the samples; not valid where a path names nothing.
    std::vector<ECS::EntityHandle> m_Entities;
    // The children whose Name the paths of the last evaluation compared. The tests read it through
    // TimelineValueTargetsTestAccess.
    std::size_t m_ComparedChildren = 0;
    friend struct TimelineValueTargetsTestAccess;
};

/// Applies `evaluation`, the result of an EvaluateTimeline call on `timeline`. Its samples name their tracks in
/// `timeline`, so give the timeline of that call. The target paths of the tracks read the children of an entity from
/// `parentIndex`, so give the index that the caller keeps for this World.
void ApplyTimelineEvaluation(const Animation::Timeline& timeline,
                             const Animation::TimelineEvaluationResult& evaluation,
                             const TimelinePlaybackApplyContext& context,
                             Components::ParentRelationIndex& parentIndex,
                             TimelineValueTargets& valueTargets);

using TimelineMethodCallback = std::function<void(ECS::World& world,
                                                  ECS::EntityHandle rootEntity,
                                                  const Animation::TimelineMethodEvent& event)>;

void RegisterTimelineMethodCallback(std::string methodName, TimelineMethodCallback callback);
void UnregisterTimelineMethodCallback(std::string_view methodName);
void ClearTimelineMethodCallbacks();
void DispatchTimelineMethodEvents(ECS::World& world,
                                  ECS::EntityHandle rootEntity,
                                  const std::vector<Animation::TimelineMethodEvent>& events);

using ManagedTimelineMethodListener = void (*)(uint64_t entityId,
                                                const char* methodNameUtf8,
                                                const char* argumentsUtf8);

void SetManagedTimelineMethodListener(ManagedTimelineMethodListener listener);

void EnsureTimelinePlaybackState(ECS::World& world, ECS::EntityHandle entity, const Components::TimelinePlaybackState& initial);

} // namespace GameEngine::Engine::Renderer
