#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"

#include "Animation/AnimationTimeline.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Audio/AudioSystem.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/Name.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <memory>
#include <string>

namespace GameEngine::Engine::Renderer
{
namespace
{

using namespace GameEngine::Components;

float32 WrapTimelineTime(float32 time, float32 duration, bool loop)
{
    if (duration <= 0.0f)
        return std::max(0.0f, time);
    if (!loop)
        return std::clamp(time, 0.0f, duration);
    return Math::Wrap(time, duration);
}

// Applies the pending command of `animator` to its timeline state. The caller clears the command.
void ProcessAnimatorCommands(const Animator& animator, TimelinePlaybackState& state)
{
    switch (animator.pendingCommand)
    {
    case AnimatorPlaybackCommand::Play:
    case AnimatorPlaybackCommand::PlaySection:
    case AnimatorPlaybackCommand::PlayWithBlend:
        state.playing = true;
        state.paused = false;
        if (animator.seekTimeSeconds > 0.0f)
        {
            state.timeSeconds = animator.seekTimeSeconds;
            state.previousTimeSeconds = animator.seekTimeSeconds;
        }
        break;
    case AnimatorPlaybackCommand::Seek:
        state.timeSeconds = std::max(0.0f, animator.seekTimeSeconds);
        state.previousTimeSeconds = state.timeSeconds;
        state.playing = true;
        break;
    case AnimatorPlaybackCommand::Pause:
        state.paused = true;
        break;
    case AnimatorPlaybackCommand::Stop:
        state.playing = false;
        state.paused = false;
        state.timeSeconds = 0.0f;
        state.previousTimeSeconds = 0.0f;
        break;
    case AnimatorPlaybackCommand::None:
    default:
        break;
    }
}

// How a log line names a timeline: its path in the registry, or its GUID when the registry has no path.
std::string TimelineLogName(const AssetManager& assets, const GUID& guid)
{
    AssetMetadata metadata{};
    if (assets.GetRegistry().TryGetAssetMetadata(guid, metadata))
        return PathToUtf8(metadata.Path);
    return guid.ToString();
}

// How a log line names an entity: its Name in quotes when it has one, or its text "index:version".
std::string EntityLogName(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = world.GetComponent<Name>(entity);
    if (name && !name->View().empty())
        return std::format("'{}'", name->View());
    return "entity " + entity.ToString();
}

} // namespace

TimelinePlaybackSystem::TimelinePlaybackSystem(Audio::AudioSystem* audioSystem)
    : m_AudioSystem(audioSystem)
{
}

void TimelinePlaybackSystem::Update(ECS::World& world, float32 deltaTime)
{
    AssetManager& assetManager = EngineCore::GetInstance().GetAssetManager();
    ProcessClipAnimatorCommands(world, assetManager, m_ParentIndex, m_ClipCommandScratch);
    ApplyClipAnimatorSpeeds(world, m_ParentIndex, m_ClipSpeedScratch);

    Audio::AudioSystem* audio = m_AudioSystem;
    if (!audio)
        audio = EngineCore::GetInstance().GetAudioSystem();

    world.Query<ECS::Read<Animator>>().Each(
        [this, &world, &assetManager, audio, deltaTime](ECS::EntityHandle rootEntity, const Animator& animator)
        { UpdatePlayer(world, assetManager, audio, deltaTime, rootEntity, animator); });
}

void TimelinePlaybackSystem::UpdatePlayer(ECS::World& world, AssetManager& assetManager, Audio::AudioSystem* audio,
                                          float32 deltaTime, ECS::EntityHandle rootEntity, const Animator& animator)
{
    if (!animator.active || animator.source != AnimatorPlaybackSource::Timeline || animator.timelineGuid.IsNull())
        return;

    const TimelinePlaybackState* playback = world.GetComponent<TimelinePlaybackState>(rootEntity);
    if (!playback)
    {
        TimelinePlaybackState initial;
        initial.playing = animator.autoPlayOnEnterPlayMode;
        initial.timeSeconds = std::max(0.0f, animator.seekTimeSeconds);
        initial.previousTimeSeconds = initial.timeSeconds;
        EnsureTimelinePlaybackState(world, rootEntity, initial);
        playback = world.GetComponent<TimelinePlaybackState>(rootEntity);
        if (!playback)
            return;
    }

    if (animator.pendingCommand != AnimatorPlaybackCommand::None)
    {
        ProcessAnimatorCommands(animator, *world.GetComponentForWrite<TimelinePlaybackState>(rootEntity));
        world.GetComponentForWrite<Animator>(rootEntity)->pendingCommand = AnimatorPlaybackCommand::None;
    }

    if (!playback->playing || playback->paused)
        return;

    std::shared_ptr<const Animation::CompiledTimeline> compiled;
    const GUID timelineGuid = animator.timelineGuid.ToGuid();
    const TimelineRequest request = RequestCompiledTimeline(assetManager, timelineGuid, compiled);
    if (request == TimelineRequest::Pending)
        return;
    // Above, only a taken command writes the state. From here each path writes it.
    TimelinePlaybackState* state = world.GetComponentForWrite<TimelinePlaybackState>(rootEntity);
    if (request == TimelineRequest::Failed)
    {
        state->playing = false;
        Logger::Log::Warning("Timeline '{}' did not load, so the play on {} stops; the log line of its load "
                             "names the fix",
                             TimelineLogName(assetManager, timelineGuid), EntityLogName(world, rootEntity));
        return;
    }

    const Animation::Timeline& timeline = compiled->Content;
    const float32 duration = compiled->Duration;
    const float32 dt = std::max(0.0f, deltaTime) * std::max(0.0f, animator.speedScale);
    const float32 previousTime = state->timeSeconds;
    float32 currentTime = previousTime + dt;
    currentTime = WrapTimelineTime(currentTime, duration, animator.loop);
    state->previousTimeSeconds = previousTime;
    state->timeSeconds = currentTime;

    Animation::TimelineEvaluateOptions options;
    options.Loop = animator.loop;
    options.DurationOverride = duration;
    Animation::EvaluateTimeline(timeline, previousTime, currentTime, m_Evaluation, options);

    CollectPoseSubtree(world, rootEntity, m_ParentIndex, m_Subtree);

    m_ActiveVoices.clear();
    TimelinePlaybackApplyContext context;
    context.world = &world;
    context.rootEntity = rootEntity;
    context.assetManager = &assetManager;
    context.audioSystem = audio;
    context.subtree = &m_Subtree;
    context.rootNodePath = animator.RootNode();
    context.speedScale = animator.speedScale;
    context.loop = animator.loop;
    context.audioMaxPolyphony = std::max(1u, animator.audioMaxPolyphony);
    context.activeVoices = &m_ActiveVoices;

    ApplyTimelineEvaluation(timeline, m_Evaluation, context, m_ParentIndex, m_ValueTargets);
}

} // namespace GameEngine::Engine::Renderer
