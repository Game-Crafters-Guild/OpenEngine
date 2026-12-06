// A timeline with auto-play plays only in Play: in a scene open for editing, the entity keeps the position that
// the scene file holds, and a save writes it. Each Play starts the timeline at its first frame, Stop puts the
// entity back, the pause keeps the timeline system on, and a clip preview runs with the timeline system off.

#include <gtest/gtest.h>

#include "PlayModeEditingWorldFixture.h"

#include "Animation/AnimationClip.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "Inspectors/AnimationPreviewManager.h"
#include "PlayMode/PlayModeManager.h"

#include <optional>
#include <string>

namespace GameEngine::Editor
{
namespace
{

using PlayModeEditingWorldTesting::EntityXWith;
using PlayModeEditingWorldTesting::PlayModeEditingWorldFixture;
using PlayModeEditingWorldTesting::PropertyLine;
using PlayModeEditingWorldTesting::RunOneFrame;
using PlayModeEditingWorldTesting::RunsNow;

// One position track on the entity that plays it: x moves from 0 to 10 in 10 seconds.
constexpr const char* kMoveTimeline = R"({"schemaVersion": 1, "assetType": "Timeline", "tracks": [
  {"type": "position3d", "name": "Move", "valueKeys": [
    {"time": 0, "value": [0, 0, 0], "componentCount": 3},
    {"time": 10, "value": [10, 0, 0], "componentCount": 3}]}]})";

constexpr const char* kSourceAlias = "play-mode-timeline-tests";
constexpr int kLaterFrames = 4;
// The track evaluates in single precision.
constexpr float64 kPositionTolerance = 1e-4;
// An edit in the scene moves the entity this far along x, away from the timeline's first frame.
constexpr float32 kEditedX = -3.0f;
constexpr float32 kPreviewClipSeconds = 2.0f;
constexpr float32 kPreviewSpeed = 0.5f;

// Moves the entity with the Animator along x, as an edit in the Scene View does.
void MovePlayerX(ECS::World& world, float32 deltaX)
{
    world.Query<ECS::Read<Components::Animator>, ECS::Write<Components::Transform>>().Each(
        [deltaX](const Components::Animator&, Components::Transform& transform)
        {
            transform.Translate(deltaX, 0.0f, 0.0f);
        });
}

// True when the entity with the Animator has the play state of a timeline.
bool HasTimelinePlayState(ECS::World& world)
{
    bool found = false;
    world.Query<ECS::Read<Components::Animator>, ECS::Read<Components::TimelinePlaybackState>>().Each(
        [&found](const Components::Animator&, const Components::TimelinePlaybackState&) { found = true; });
    return found;
}

// The authored entity has an Animator with the move timeline and every other field at its default.
class PlayModeTimelineTests : public PlayModeEditingWorldFixture
{
  protected:
    static void SetUpTestSuite()
    {
        AddSuiteAsset(kSourceAlias, "ge_play_mode_timeline", "move.timeline", kMoveTimeline);
        if (HasFatalFailure())
            return;

        Components::Animator animator{};
        animator.source = Components::AnimatorPlaybackSource::Timeline;
        animator.timelineGuid.Set(s_AssetGuid);
        SaveAuthoredScene(animator);
    }

    void SetUp() override
    {
        PlayModeEditingWorldFixture::SetUp();
        if (HasFatalFailure())
            return;
        ECS::SystemManager* systems = EngineCore::GetInstance().GetRenderingLoop()->GetSystemManager();
        m_TimelinePlayback = systems->GetSystem<Engine::Renderer::TimelinePlaybackSystem>();
        ASSERT_NE(m_TimelinePlayback, nullptr);
        m_Animation = systems->GetSystem<Engine::Renderer::AnimationSystem>();
        ASSERT_NE(m_Animation, nullptr);
    }

    // Runs after a failed ASSERT too, so the next test gets no preview.
    void TearDown() override
    {
        AnimationPreviewManager::DisableAllPreviews(m_World);
        PlayModeEditingWorldFixture::TearDown();
    }

    ECS::ISystem* m_TimelinePlayback = nullptr;
    ECS::ISystem* m_Animation = nullptr;
};

} // namespace

TEST_F(PlayModeTimelineTests, ATimelineWithAutoPlayDoesNotMoveItsEntityInTheEditingWorld)
{
    const std::string authoredLine = PropertyLine(m_Scene, "Transform.position");
    ASSERT_FALSE(authoredLine.empty());
    const std::optional<float64> authoredX = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(authoredX.has_value());
    ASSERT_NEAR(*authoredX, 0.0, kPositionTolerance);

    RunOneFrame(*m_TimelinePlayback, m_World);
    const std::optional<float64> xAfterOneFrame = EntityXWith<Components::Animator>(m_World);
    RecordProperty("PlayerXAfterOneFrame", ::testing::PrintToString(xAfterOneFrame));
    ASSERT_TRUE(xAfterOneFrame.has_value());
    EXPECT_NEAR(*xAfterOneFrame, 0.0, kPositionTolerance) << "one frame of the editing world";
    for (int frame = 0; frame < kLaterFrames; ++frame)
        RunOneFrame(*m_TimelinePlayback, m_World);
    const std::optional<float64> xAfterFiveFrames = EntityXWith<Components::Animator>(m_World);
    RecordProperty("PlayerXAfterFiveFrames", ::testing::PrintToString(xAfterFiveFrames));
    ASSERT_TRUE(xAfterFiveFrames.has_value());
    EXPECT_NEAR(*xAfterFiveFrames, 0.0, kPositionTolerance) << "five frames of the editing world";

    RecordProperty("SceneMarkedChanged", m_Document.IsDirty() ? "true" : "false");
    ASSERT_TRUE(m_Document.Save());
    RecordProperty("SavedPositionLine", PropertyLine(m_Scene, "Transform.position"));
    EXPECT_EQ(PropertyLine(m_Scene, "Transform.position"), authoredLine)
        << "a save writes the position that the scene file held";
}

TEST_F(PlayModeTimelineTests, PlayMovesTheEntityAlongItsTimelineAndStopPutsItBack)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    RunOneFrame(*m_TimelinePlayback, m_World);
    const std::optional<float64> xAfterOneFrame = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(xAfterOneFrame.has_value());
    EXPECT_NEAR(*xAfterOneFrame, 1.0, kPositionTolerance) << "one frame of Play moves the entity along its timeline";

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    const std::optional<float64> xAfterStop = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(xAfterStop.has_value());
    EXPECT_NEAR(*xAfterStop, 0.0, kPositionTolerance) << "Stop puts the entity back";
    RunOneFrame(*m_TimelinePlayback, m_World);
    const std::optional<float64> xAfterAFrameAfterStop = EntityXWith<Components::Animator>(m_World);
    RecordProperty("PlayerXAfterAFrameAfterStop", ::testing::PrintToString(xAfterAFrameAfterStop));
    ASSERT_TRUE(xAfterAFrameAfterStop.has_value());
    EXPECT_NEAR(*xAfterAFrameAfterStop, 0.0, kPositionTolerance)
        << "after Stop, the timeline does not play in the editing world";
}

TEST_F(PlayModeTimelineTests, EachPlayStartsTheTimelineAtItsFirstFrame)
{
    MovePlayerX(m_World, kEditedX);
    for (int play = 1; play <= 2; ++play)
    {
        SCOPED_TRACE("Play " + std::to_string(play));
        m_PlayMode.EnterPlayMode();
        ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
        const std::optional<float64> xAtPlay = EntityXWith<Components::Animator>(m_World);
        ASSERT_TRUE(xAtPlay.has_value());
        EXPECT_NEAR(*xAtPlay, 0.0, kPositionTolerance) << "Play shows the timeline's first frame before a frame runs";
        RunOneFrame(*m_TimelinePlayback, m_World);
        const std::optional<float64> xAfterOneFrame = EntityXWith<Components::Animator>(m_World);
        ASSERT_TRUE(xAfterOneFrame.has_value());
        EXPECT_NEAR(*xAfterOneFrame, 1.0, kPositionTolerance) << "one frame of Play plays the timeline";

        m_PlayMode.ExitPlayMode();
        ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
        const std::optional<float64> xAfterStop = EntityXWith<Components::Animator>(m_World);
        ASSERT_TRUE(xAfterStop.has_value());
        EXPECT_NEAR(*xAfterStop, kEditedX, kPositionTolerance) << "Stop puts the edited position back";
        EXPECT_FALSE(HasTimelinePlayState(m_World)) << "Stop removes the play state that Play made";
    }
}

// The pause stops the world clock, which holds the timeline as it holds a clip's pose.
TEST_F(PlayModeTimelineTests, PauseKeepsTheTimelineSystemOnAndResumePlaysTheTimelineOn)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    m_PlayMode.TogglePause();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Paused);
    EXPECT_TRUE(RunsNow(*m_TimelinePlayback))
        << "the pause keeps the timeline system on, as it keeps the Animation system";

    m_PlayMode.TogglePause();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    RunOneFrame(*m_TimelinePlayback, m_World);
    const std::optional<float64> xAfterResume = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(xAfterResume.has_value());
    EXPECT_NEAR(*xAfterResume, 1.0, kPositionTolerance) << "after Resume, a frame plays the timeline";
    m_PlayMode.ExitPlayMode();
}

// The Animator inspector's preview writes its clip, time and speed on the AnimatorRef itself, and the Animation
// system samples the clip: the preview does not use the timeline system.
TEST_F(PlayModeTimelineTests, AClipPreviewStartsInTheEditingWorldWithTheTimelineSystemOff)
{
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<Animation::AnimationClip>(clipGuid, s_Root / "preview.anim");
    clip->SetChannelsAndDurationForTest({}, kPreviewClipSeconds);
    const uint32 clipIndex = Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    ASSERT_NE(clipIndex, 0u);
    const ECS::EntityHandle model = m_World.CreateEntity();
    Components::Animator animator{};
    animator.clipGuid.Set(clipGuid);
    m_World.AddComponentImmediate(model, animator);
    m_World.AddComponentImmediate(model, Components::AnimatorRef{});
    m_World.AddComponentImmediate(model, Components::SkeletonRef{});
    m_World.ProcessCommands();

    ASSERT_TRUE(AnimationPreviewManager::EnablePreview(m_World, model, clipGuid));
    AnimationPreviewManager::SetSpeed(m_World, model, kPreviewSpeed);
    RunOneFrame(*m_TimelinePlayback, m_World);

    EXPECT_FALSE(RunsNow(*m_TimelinePlayback))
        << "the timeline system stays off in edit mode while a preview runs";
    EXPECT_TRUE(RunsNow(*m_Animation)) << "the Animation system samples the preview's clip";
    const auto* animatorRef = m_World.GetComponent<Components::AnimatorRef>(model);
    ASSERT_NE(animatorRef, nullptr);
    EXPECT_EQ(animatorRef->ClipIndex, clipIndex) << "the preview sets its clip";
    EXPECT_FLOAT_EQ(animatorRef->Speed, kPreviewSpeed) << "the preview keeps the speed of its slider";

    AnimationPreviewManager::DisablePreview(m_World, model);
    EXPECT_FALSE(RunsNow(*m_Animation)) << "the Animation system stops in edit mode with the preview";
}

} // namespace GameEngine::Editor
