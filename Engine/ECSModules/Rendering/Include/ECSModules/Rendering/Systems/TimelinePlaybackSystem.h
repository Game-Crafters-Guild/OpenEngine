#pragma once

#include "Animation/AnimationTimeline.h"
#include "Audio/AudioHandles.h"
#include "ECS/Systems.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"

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
namespace Engine::Renderer
{

// Advances Animator timeline playback, evaluates .timeline assets each frame,
// and applies animation clips, transform/property samples, audio events, and
// registered method callbacks.
class TimelinePlaybackSystem : public ECS::ISystem
{
public:
    // A timeline that plays in edit mode moves the scene's entities, and a save writes the moved values.
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    explicit TimelinePlaybackSystem(Audio::AudioSystem* audioSystem = nullptr);
    const char* GetName() const override { return "TimelinePlaybackSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // Advances, evaluates and applies the timeline of one Animator.
    void UpdatePlayer(ECS::World& world, AssetManager& assetManager, Audio::AudioSystem* audio, float32 deltaTime,
                      ECS::EntityHandle rootEntity, Components::Animator& animator);

    Audio::AudioSystem* m_AudioSystem = nullptr;
    // Each subtree walk of this system reads this index, so it asks no memory per frame.
    Components::ParentRelationIndex m_ParentIndex;
    ClipSpeedScratch m_ClipSpeedScratch;
    // The subtree of the clip command or the timeline that this system handles now.
    std::vector<ECS::EntityHandle> m_Subtree;
    // The evaluation and the started voices of the timeline that this system handles now. Each player
    // fills them again, and their lists keep their capacity, so a steady frame asks no memory for the lists.
    // The samples name tracks of that player's timeline: UpdatePlayer reads them only while it holds that timeline.
    Animation::TimelineEvaluationResult m_Evaluation;
    std::vector<::GameEngine::Audio::AudioEmitterHandle> m_ActiveVoices;
};

} // namespace Engine::Renderer
} // namespace GameEngine
