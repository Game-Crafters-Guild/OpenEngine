#pragma once

#include "Animation/AnimationTimeline.h"
#include "AssetCore/GUID.h"
#include "Audio/AudioHandles.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/HierarchyQueries.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
class AssetManager;
namespace Audio
{
class AudioSystem;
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

/// Puts `root` first and then every entity under it, level by level. The list is empty when `root` is not valid.
void CollectEntitiesInSubtree(ECS::World& world, ECS::EntityHandle root, std::vector<ECS::EntityHandle>& outSubtree);

/// The same list read from a kept parent index. It asks no memory when `outSubtree` holds the subtree's size
/// and `index` does not rebuild.
void CollectEntitiesInSubtree(ECS::World& world,
                              ECS::EntityHandle root,
                              Components::ParentRelationIndex& index,
                              std::vector<ECS::EntityHandle>& outSubtree);

ECS::EntityHandle ResolveEntityByTargetPath(ECS::World& world,
                                            ECS::EntityHandle rootEntity,
                                            std::string_view targetPath,
                                            const std::vector<ECS::EntityHandle>& subtree,
                                            std::string_view rootNodeOverride = {});

struct ResolvedTimelineAnimationClip
{
    uint32_t clipIndex = 0;
    float32 localTimeSeconds = 0.0f;
    float32 weight = 1.0f;
};

bool PickDominantAnimationClip(const Animation::TimelineEvaluationResult& evaluation,
                               AssetManager& assetManager,
                               ResolvedTimelineAnimationClip& outClip);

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

/// Applies `evaluation`, the result of an EvaluateTimeline call on `timeline`. Its samples name their tracks in
/// `timeline`, so give the timeline of that call.
void ApplyTimelineEvaluation(const Animation::Timeline& timeline,
                             const Animation::TimelineEvaluationResult& evaluation,
                             const TimelinePlaybackApplyContext& context);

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
