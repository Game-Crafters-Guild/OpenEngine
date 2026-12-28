#include "Engine/Rendering/TimelinePlayback.h"

#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineAsset.h"
#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Audio/AudioSystem.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Logger/Logger.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <glm/gtc/quaternion.hpp>
#include <mutex>
#include <string_view>

namespace GameEngine::Engine::Renderer
{
namespace
{

using namespace GameEngine::Components;
using Mathematics::Quaternion;
using Mathematics::Vector3;

std::mutex g_MethodCallbackMutex;
FastHashMap<std::string, TimelineMethodCallback> g_MethodCallbacks;
ManagedTimelineMethodListener g_ManagedMethodListener = nullptr;

float32 DbToLinear(float32 volumeDb)
{
    return std::pow(10.0f, volumeDb / 20.0f);
}

Quaternion RotationFromSample(const Animation::TimelineValueSample& sample)
{
    if (sample.ComponentCount >= 4)
    {
        return Quaternion(sample.Value[3], sample.Value[0], sample.Value[1], sample.Value[2]).Normalized();
    }
    const float32 degToRad = 3.14159265358979323846f / 180.0f;
    const glm::quat q = glm::quat(glm::vec3(sample.Value[0] * degToRad,
                                             sample.Value[1] * degToRad,
                                             sample.Value[2] * degToRad));
    return Quaternion(q);
}

bool PathSegmentEquals(std::string_view segment, std::string_view entityName)
{
    return !segment.empty() && segment == entityName;
}

// The first child of `parent` whose Name is `segment`, in the World's row order. The index also lists the children
// that are switched off: a path binds against the authored hierarchy.
ECS::EntityHandle FindChildByName(ECS::World& world,
                                  ECS::EntityHandle parent,
                                  std::string_view segment,
                                  ParentRelationIndex& parentIndex,
                                  std::size_t& comparedChildren)
{
    const auto* children = parentIndex.GetSources(world, parent);
    if (!children)
        return {};
    for (ECS::EntityHandle child : *children)
    {
        ++comparedChildren;
        const auto* name = world.GetComponent<Name>(child);
        if (name && PathSegmentEquals(segment, name->View()))
            return child;
    }
    return {};
}

// The entity that `targetPath` names from `start`: `start` itself for an empty path, and not valid when a segment
// names no child.
ECS::EntityHandle ResolveEntityByTargetPath(ECS::World& world,
                                            ECS::EntityHandle start,
                                            std::string_view targetPath,
                                            ParentRelationIndex& parentIndex,
                                            std::size_t& comparedChildren)
{
    size_t segmentStart = 0;
    ECS::EntityHandle current = start;
    while (segmentStart <= targetPath.size())
    {
        const size_t slash = targetPath.find('/', segmentStart);
        const std::string_view segment = (slash == std::string_view::npos)
                                             ? targetPath.substr(segmentStart)
                                             : targetPath.substr(segmentStart, slash - segmentStart);
        if (!segment.empty())
        {
            const auto* currentName = world.GetComponent<Name>(current);
            if (currentName && PathSegmentEquals(segment, currentName->View()))
            {
                // Path segment names the current node.
            }
            else
            {
                current = FindChildByName(world, current, segment, parentIndex, comparedChildren);
                if (!current.IsValid())
                    return {};
            }
        }
        if (slash == std::string_view::npos)
            break;
        segmentStart = slash + 1;
    }
    return current;
}

// Fills the target of each value sample from the paths of the timeline. It writes nothing to the World.
void ResolveValueTargets(const Animation::Timeline& timeline,
                         const Animation::TimelineEvaluationResult& evaluation,
                         const TimelinePlaybackApplyContext& context,
                         ParentRelationIndex& parentIndex,
                         std::vector<ECS::EntityHandle>& outTargets,
                         std::size_t& outComparedChildren)
{
    outTargets.clear();
    outComparedChildren = 0;
    if (evaluation.ValueSamples.empty())
        return;

    ECS::World& world = *context.world;
    ECS::EntityHandle bindRoot = ResolveEntityByTargetPath(world, context.rootEntity, context.rootNodePath,
                                                           parentIndex, outComparedChildren);
    // A root node path that names nothing leaves the tracks on the playing entity.
    if (!bindRoot.IsValid())
        bindRoot = context.rootEntity;
    for (const auto& sample : evaluation.ValueSamples)
    {
        outTargets.push_back(ResolveEntityByTargetPath(world, bindRoot, timeline.Tracks[sample.TrackIndex].TargetPath,
                                                       parentIndex, outComparedChildren));
    }
}

void ApplyAnimatorClipToSubtree(ECS::World& world,
                                const std::vector<ECS::EntityHandle>& subtree,
                                uint32_t clipIndex,
                                float32 localTimeSeconds,
                                float32 speedScale,
                                bool loop)
{
    for (ECS::EntityHandle entity : subtree)
    {
        const auto* anim = world.GetComponent<AnimatorRef>(entity);
        auto* skel = world.GetComponent<SkeletonRef>(entity);
        if (!anim || !skel)
            continue;

        AnimatorRef updated = Playback::Snapshot(world, entity);
        updated.ClipIndex = clipIndex;
        updated.AnchorTime = localTimeSeconds;
        updated.Speed = speedScale;
        // Timeline drives absolute clip time each frame; AnimationSystem must not add deltaTime.
        updated.Flags |= AnimatorRef::kFlag_Paused;
        if (loop)
            updated.Flags |= AnimatorRef::kFlag_Loop;
        else
            updated.Flags &= ~AnimatorRef::kFlag_Loop;
        Playback::Reanchor(world, entity, updated);
    }
}

void ApplyScalarPropertyPath(Components::Light* light,
                             Components::PostProcessVolume* postProcess,
                             std::string_view propertyPath,
                             float32 value)
{
    if (propertyPath == "Light.intensity" || propertyPath == "Light.Intensity")
    {
        if (light)
            light->Intensity = value;
        return;
    }
    if (propertyPath == "PostProcessVolume.weight" || propertyPath == "PostProcess.Weight")
    {
        if (postProcess)
            postProcess->Weight = value;
        return;
    }
    // Any other track path matches nothing and is ignored. Exposure is a property of the camera,
    // so "PostProcessVolume.exposure" is such a path.
}

// `propertyPath` is the property path of the sample's track.
void ApplyValueSample(ECS::World& world,
                      ECS::EntityHandle target,
                      std::string_view propertyPath,
                      const Animation::TimelineValueSample& sample)
{
    // Write grants are branch-scoped: each track type dirties only the column it
    // actually writes (a Light-only track must not re-trigger Changed<Transform> gates).
    switch (sample.TrackType)
    {
    case Animation::TimelineTrackType::Position3D:
    {
        auto* transform = world.GetComponentForWrite<Transform>(target);
        if (!transform)
            return;
        const Mathematics::WorldPosition position{sample.Value[0], sample.Value[1], sample.Value[2]};
        *transform = Transform::FromTRS(position, transform->GetRotation(), transform->GetScale());
        return;
    }
    case Animation::TimelineTrackType::Rotation3D:
    {
        auto* transform = world.GetComponentForWrite<Transform>(target);
        if (!transform)
            return;
        const Quaternion rotation = RotationFromSample(sample);
        *transform = Transform::FromTRS(transform->GetPosition(), rotation, transform->GetScale());
        return;
    }
    case Animation::TimelineTrackType::Scale3D:
    {
        auto* transform = world.GetComponentForWrite<Transform>(target);
        if (!transform)
            return;
        const Vector3 scale(sample.Value[0], sample.Value[1], sample.Value[2]);
        *transform = Transform::FromTRS(transform->GetPosition(), transform->GetRotation(), scale);
        return;
    }
    case Animation::TimelineTrackType::Property:
    case Animation::TimelineTrackType::Bezier:
    {
        // ApplyScalarPropertyPath only addresses Light.* / PostProcessVolume.* paths;
        // Transform.* paths are handled below and must not grant those columns.
        const bool transformPath = propertyPath.starts_with("Transform.");
        if (sample.ComponentCount >= 1 && !propertyPath.empty() && !transformPath)
        {
            auto* light = world.GetComponentForWrite<Light>(target);
            auto* postProcess = world.GetComponentForWrite<PostProcessVolume>(target);
            ApplyScalarPropertyPath(light, postProcess, propertyPath, sample.Value[0]);
        }

        if (!transformPath)
            return;

        auto* transform = world.GetComponentForWrite<Transform>(target);
        if (!transform)
            return;

        if (propertyPath == "Transform.position" && sample.ComponentCount >= 3)
        {
            const Mathematics::WorldPosition position{sample.Value[0], sample.Value[1], sample.Value[2]};
            *transform = Transform::FromTRS(position, transform->GetRotation(), transform->GetScale());
            return;
        }
        if (propertyPath == "Transform.scale" && sample.ComponentCount >= 3)
        {
            const Vector3 scale(sample.Value[0], sample.Value[1], sample.Value[2]);
            *transform = Transform::FromTRS(transform->GetPosition(), transform->GetRotation(), scale);
            return;
        }
        if (propertyPath == Animation::kTransformRotationPropertyPath && sample.ComponentCount >= 3)
        {
            const Quaternion rotation = RotationFromSample(sample);
            *transform = Transform::FromTRS(transform->GetPosition(), rotation, transform->GetScale());
            return;
        }
        return;
    }
    case Animation::TimelineTrackType::BlendShape:
    {
        auto* morph = world.GetComponentForWrite<MorphTargetWeights>(target);
        if (!morph || sample.ComponentCount < 1)
            return;
        if (morph->weightCount > 0)
        {
            morph->weights[0] = sample.Value[0];
            world.AddComponentImmediate(target, *morph);
        }
        return;
    }
    default:
        return;
    }
}

void PlayTimelineAudioEvent(Audio::AudioSystem& audio,
                           const Animation::TimelineAudioEvent& event,
                           ECS::World& world,
                           ECS::EntityHandle rootEntity,
                           std::vector<Audio::AudioEmitterHandle>& activeVoices,
                           uint32_t maxPolyphony)
{
    if (event.AudioGuid.IsNull())
        return;

    Audio::PlayOptions options;
    options.volume = DbToLinear(event.VolumeDb);
    options.pitch = std::max(0.01f, event.PitchScale);
    options.loop = false;

    // An entity with a Transform always has a WorldTransform (Transform requires it), so an entity
    // without a WorldTransform has no place and its event plays in 2D.
    Audio::AudioEmitterHandle voice{};
    if (const auto* worldTransform = world.GetComponent<WorldTransform>(rootEntity))
        voice = audio.Play3D(event.AudioGuid, 0, worldTransform->GetPosition(), Vector3{}, options);
    else
        voice = audio.Play2D(event.AudioGuid, options);

    if (!voice.IsValid())
        return;

    activeVoices.push_back(voice);
    while (activeVoices.size() > maxPolyphony)
    {
        audio.Stop(activeVoices.front());
        activeVoices.erase(activeVoices.begin());
    }
}

} // namespace

uint32_t ResolveClipIndex(const GUID& clipGuid, AssetManager& assetManager)
{
    if (clipGuid.IsNull())
        return 0;

    auto& clipStore = ClipStore::Instance();
    if (uint32_t idx = clipStore.GetIndexIfPresent(clipGuid); idx != 0)
        return idx;

    return clipStore.GetOrLoadClipIndex(clipGuid, assetManager);
}

TimelineRequest RequestCompiledTimeline(AssetManager& assetManager,
                                        const GUID& timelineGuid,
                                        std::shared_ptr<const Animation::CompiledTimeline>& outCompiled)
{
    if (timelineGuid.IsNull())
        return TimelineRequest::Failed;
    SharedPtr<Asset> asset = assetManager.GetAsset(timelineGuid);
    if (!asset)
    {
        // The asset manager joins a load already in flight and refuses a failed one until its
        // file changes, so asking again each frame reads the file once.
        AssetFuture load = assetManager.LoadAssetAsync(timelineGuid, AssetLoadPriority::High);
        if (!load.Valid())
            return TimelineRequest::Failed;
        if (load.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
            return TimelineRequest::Pending;
        asset = load.get();
    }
    const auto* timeline = asset ? dynamic_cast<const Animation::TimelineAsset*>(asset.get()) : nullptr;
    std::shared_ptr<const Animation::CompiledTimeline> compiled = timeline ? timeline->GetCompiled() : nullptr;
    if (!compiled)
        return TimelineRequest::Failed;
    outCompiled = std::move(compiled);
    return TimelineRequest::Ready;
}

void CollectPoseSubtree(ECS::World& world,
                        ECS::EntityHandle root,
                        Components::ParentRelationIndex& index,
                        std::vector<ECS::EntityHandle>& outSubtree)
{
    outSubtree.clear();
    if (!root.IsValid())
        return;

    // `outSubtree` is the walk's queue, as in the indexed DescendantsOf. The index lists each entity once,
    // under its one Parent, so a Parent cycle can lead back only to `root`, and the walk skips it.
    outSubtree.push_back(root);
    for (std::size_t next = 0; next < outSubtree.size(); ++next)
    {
        const auto* children = index.GetSources(world, outSubtree[next]);
        if (!children)
            continue;
        for (ECS::EntityHandle child : *children)
        {
            if (child != root && !world.GetComponent<BoneSocket>(child))
                outSubtree.push_back(child);
        }
    }
}

bool PlaysGraph(const Components::Animator* animator)
{
    return animator && animator->active && animator->source == Components::AnimatorPlaybackSource::Graph;
}

void LeaveOutOtherCharacters(const ECS::World& world,
                             std::vector<ECS::EntityHandle>& subtree,
                             FastHashSet<uint64>& others)
{
    others.clear();
    std::size_t kept = 1; // The first entity is the one with the Animator.
    for (std::size_t i = kept; i < subtree.size(); ++i)
    {
        // The walk gives each parent before its children.
        const ECS::EntityHandle entity = subtree[i];
        const auto* parent = world.GetComponent<Components::Parent>(entity);
        const bool isBelowOther = parent && others.contains(parent->Entity.Bits());
        if (isBelowOther || PlaysGraph(world.GetComponent<Components::Animator>(entity)))
            others.insert(entity.Bits());
        else
            subtree[kept++] = entity;
    }
    subtree.resize(kept);
}

GUID FindInstanceModel(const ECS::World& world, const std::vector<ECS::EntityHandle>& subtree)
{
    for (ECS::EntityHandle entity : subtree)
    {
        const auto* skeletonRef = world.GetComponent<SkeletonRef>(entity);
        if (skeletonRef && !skeletonRef->sourceModelGuid.IsNull())
            return skeletonRef->sourceModelGuid.ToGuid();
    }
    for (ECS::EntityHandle entity : subtree)
    {
        const auto* meshRenderer = world.GetComponent<MeshRenderer>(entity);
        if (meshRenderer && !meshRenderer->modelAssetGuid.IsNull())
            return meshRenderer->modelAssetGuid.ToGuid();
    }
    return GUID::Null();
}

bool PickDominantAnimationClip(const Animation::TimelineEvaluationResult& evaluation,
                               AssetManager& assetManager,
                               ResolvedTimelineAnimationClip& outClip)
{
    float32 bestWeight = -1.0f;
    ResolvedTimelineAnimationClip best;
    for (const auto& sample : evaluation.ActiveClips)
    {
        if (sample.ClipAssetType != AssetType::Animation)
            continue;
        const uint32_t clipIndex = ResolveClipIndex(sample.ClipGuid, assetManager);
        if (clipIndex == 0)
            continue;
        if (sample.Weight >= bestWeight)
        {
            bestWeight = sample.Weight;
            best.clipIndex = clipIndex;
            best.localTimeSeconds = sample.LocalTime;
            best.weight = sample.Weight;
        }
    }
    if (best.clipIndex == 0)
        return false;
    outClip = best;
    return true;
}

void ApplyTimelineEvaluation(const Animation::Timeline& timeline,
                             const Animation::TimelineEvaluationResult& evaluation,
                             const TimelinePlaybackApplyContext& context,
                             ParentRelationIndex& parentIndex,
                             TimelineValueTargets& valueTargets)
{
    if (!context.world || !context.assetManager || !context.subtree)
        return;

    // Before the first write: a write of any component makes the next read of the index check every Parent chunk.
    ResolveValueTargets(timeline, evaluation, context, parentIndex, valueTargets.m_Entities,
                        valueTargets.m_ComparedChildren);

    ECS::World& world = *context.world;
    ResolvedTimelineAnimationClip clip;
    if (PickDominantAnimationClip(evaluation, *context.assetManager, clip))
    {
        ApplyAnimatorClipToSubtree(world,
                                   *context.subtree,
                                   clip.clipIndex,
                                   clip.localTimeSeconds,
                                   context.speedScale,
                                   context.loop);
    }

    for (std::size_t index = 0; index < evaluation.ValueSamples.size(); ++index)
    {
        const ECS::EntityHandle target = valueTargets.m_Entities[index];
        if (!target.IsValid())
            continue;
        const Animation::TimelineValueSample& sample = evaluation.ValueSamples[index];
        ApplyValueSample(world, target, timeline.Tracks[sample.TrackIndex].PropertyPath, sample);
    }

    if (context.audioSystem && context.activeVoices)
    {
        for (const auto& audioEvent : evaluation.AudioEvents)
            PlayTimelineAudioEvent(*context.audioSystem,
                                   audioEvent,
                                   world,
                                   context.rootEntity,
                                   *context.activeVoices,
                                   context.audioMaxPolyphony);
    }

    DispatchTimelineMethodEvents(world, context.rootEntity, evaluation.MethodEvents);
}

void RegisterTimelineMethodCallback(std::string methodName, TimelineMethodCallback callback)
{
    std::lock_guard lock(g_MethodCallbackMutex);
    g_MethodCallbacks[std::move(methodName)] = std::move(callback);
}

void UnregisterTimelineMethodCallback(std::string_view methodName)
{
    std::lock_guard lock(g_MethodCallbackMutex);
    g_MethodCallbacks.erase(std::string(methodName));
}

void ClearTimelineMethodCallbacks()
{
    std::lock_guard lock(g_MethodCallbackMutex);
    g_MethodCallbacks.clear();
}

void SetManagedTimelineMethodListener(ManagedTimelineMethodListener listener)
{
    g_ManagedMethodListener = listener;
}

void DispatchTimelineMethodEvents(ECS::World& world,
                                  ECS::EntityHandle rootEntity,
                                  const std::vector<Animation::TimelineMethodEvent>& events)
{
    for (const auto& event : events)
    {
        if (g_ManagedMethodListener)
        {
            g_ManagedMethodListener(rootEntity.Bits(),
                                    event.MethodName.c_str(),
                                    event.Arguments.c_str());
        }
    }

    std::lock_guard lock(g_MethodCallbackMutex);
    for (const auto& event : events)
    {
        const auto it = g_MethodCallbacks.find(event.MethodName);
        if (it != g_MethodCallbacks.end())
            it->second(world, rootEntity, event);
        else if (!g_ManagedMethodListener)
            Logger::Log::Debug("Timeline method event '{}' had no registered callback", event.MethodName);
    }
}

void EnsureTimelinePlaybackState(ECS::World& world, ECS::EntityHandle entity, const TimelinePlaybackState& initial)
{
    world.AddComponentImmediate(entity, initial);
}

} // namespace GameEngine::Engine::Renderer
