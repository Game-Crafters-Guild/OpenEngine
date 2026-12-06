// An animation graph plays only in Play: in a scene open for editing, a graph whose clip moves its root bone does
// not move an entity with Apply Root Motion on, and a save writes the position that the scene file holds. Play
// starts the graph and its root motion moves the entity, Stop puts it back, and the pause keeps the graph system on.

#include <gtest/gtest.h>

#include "PlayModeEditingWorldFixture.h"

#include "Animation/AnimationClip.h"
#include "AssetCore/GUID.h"
#include "Components/Animation/Animator.h"
#include "Core/Engine.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "PlayMode/PlayModeManager.h"

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine::Editor
{
namespace
{

using PlayModeEditingWorldTesting::EntityXWith;
using PlayModeEditingWorldTesting::kFrameSeconds;
using PlayModeEditingWorldTesting::PlayModeEditingWorldFixture;
using PlayModeEditingWorldTesting::PropertyLine;
using PlayModeEditingWorldTesting::RunOneFrame;
using PlayModeEditingWorldTesting::RunsNow;

constexpr const char* kSourceAlias = "play-mode-animation-graph-tests";
constexpr int kLaterFrames = 4;
constexpr float64 kPositionTolerance = 1e-4;
// The walk clip moves the root bone along x at this speed for its whole length.
constexpr float32 kWalkMetersPerSecond = 1.0f;
constexpr float32 kWalkClipSeconds = 10.0f;

// A clip of one channel: the root bone walks along x from 0 m at its start.
SharedPtr<Animation::AnimationClip> MakeWalkClip(const GUID& guid, const std::filesystem::path& path)
{
    Animation::AnimKeyframe start{};
    start.rotation[3] = 1.0f;
    start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
    Animation::AnimKeyframe end = start;
    end.time = kWalkClipSeconds;
    end.translation[0] = kWalkMetersPerSecond * kWalkClipSeconds;
    Animation::AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = Animation::AnimPath::Translation;
    channel.keys = {start, end};
    auto clip = MakeShared<Animation::AnimationClip>(guid, path);
    clip->SetChannelsAndDurationForTest({channel}, kWalkClipSeconds);
    return clip;
}

// The authored entity has an active Animator with the walk graph and Apply Root Motion on, and every other field
// at its default.
class PlayModeAnimationGraphTests : public PlayModeEditingWorldFixture
{
  protected:
    static void SetUpTestSuite()
    {
        // One clip player that loops the walk clip.
        s_ClipGuid = GUID::Generate();
        const std::string graph =
            std::string(R"({"rootNode": {"type": "ClipPlayer", "clipGuid": ")") + s_ClipGuid.ToString() + R"("}})";
        AddSuiteAsset(kSourceAlias, "ge_play_mode_animation_graph", "walk.animgraph", graph);
        if (HasFatalFailure())
            return;

        Components::Animator animator{};
        animator.source = Components::AnimatorPlaybackSource::Graph;
        animator.graphGuid.Set(s_AssetGuid);
        animator.rootMotionLocal = true;
        SaveAuthoredScene(animator);
    }

    void SetUp() override
    {
        // Another suite of the process can clear the clip store, so each test registers the clip again.
        ASSERT_NE(Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(
                      s_ClipGuid, MakeWalkClip(s_ClipGuid, s_Root / "walk.anim")),
                  0u);
        PlayModeEditingWorldFixture::SetUp();
        if (HasFatalFailure())
            return;
        m_AnimationGraph = EngineCore::GetInstance()
                               .GetRenderingLoop()
                               ->GetSystemManager()
                               ->GetSystem<Engine::Renderer::AnimationGraphSystem>();
        ASSERT_NE(m_AnimationGraph, nullptr);
    }

    static GUID s_ClipGuid;

    ECS::ISystem* m_AnimationGraph = nullptr;
};

GUID PlayModeAnimationGraphTests::s_ClipGuid;

} // namespace

TEST_F(PlayModeAnimationGraphTests, AGraphWithRootMotionDoesNotMoveItsEntityInTheEditingWorld)
{
    const std::string authoredLine = PropertyLine(m_Scene, "Transform.position");
    ASSERT_FALSE(authoredLine.empty());
    const std::optional<float64> authoredX = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(authoredX.has_value());
    ASSERT_NEAR(*authoredX, 0.0, kPositionTolerance);

    RunOneFrame(*m_AnimationGraph, m_World);
    const std::optional<float64> xAfterOneFrame = EntityXWith<Components::Animator>(m_World);
    RecordProperty("WalkerXAfterOneFrame", ::testing::PrintToString(xAfterOneFrame));
    ASSERT_TRUE(xAfterOneFrame.has_value());
    EXPECT_NEAR(*xAfterOneFrame, 0.0, kPositionTolerance) << "one frame of the editing world";
    for (int frame = 0; frame < kLaterFrames; ++frame)
        RunOneFrame(*m_AnimationGraph, m_World);
    const std::optional<float64> xAfterFiveFrames = EntityXWith<Components::Animator>(m_World);
    RecordProperty("WalkerXAfterFiveFrames", ::testing::PrintToString(xAfterFiveFrames));
    ASSERT_TRUE(xAfterFiveFrames.has_value());
    EXPECT_NEAR(*xAfterFiveFrames, 0.0, kPositionTolerance) << "five frames of the editing world";

    RecordProperty("SceneMarkedChanged", m_Document.IsDirty() ? "true" : "false");
    ASSERT_TRUE(m_Document.Save());
    RecordProperty("SavedPositionLine", PropertyLine(m_Scene, "Transform.position"));
    EXPECT_EQ(PropertyLine(m_Scene, "Transform.position"), authoredLine)
        << "a save writes the position that the scene file held";
}

// Root motion needs the pose of an earlier frame, so the first frame of a graph moves nothing.
TEST_F(PlayModeAnimationGraphTests, PlayMovesTheEntityByTheGraphsRootMotionAndStopPutsItBack)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    RunOneFrame(*m_AnimationGraph, m_World);
    const std::optional<float64> xAfterFirstFrame = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(xAfterFirstFrame.has_value());
    EXPECT_NEAR(*xAfterFirstFrame, 0.0, kPositionTolerance) << "the first frame of Play starts the graph";
    RunOneFrame(*m_AnimationGraph, m_World);
    const std::optional<float64> xAfterSecondFrame = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(xAfterSecondFrame.has_value());
    EXPECT_NEAR(*xAfterSecondFrame, kWalkMetersPerSecond * kFrameSeconds, kPositionTolerance)
        << "the second frame of Play moves the entity by one frame of the walk";

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    const std::optional<float64> xAfterStop = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(xAfterStop.has_value());
    EXPECT_NEAR(*xAfterStop, 0.0, kPositionTolerance) << "Stop puts the entity back";
    RunOneFrame(*m_AnimationGraph, m_World);
    RunOneFrame(*m_AnimationGraph, m_World);
    const std::optional<float64> xAfterTwoFramesAfterStop = EntityXWith<Components::Animator>(m_World);
    RecordProperty("WalkerXAfterTwoFramesAfterStop", ::testing::PrintToString(xAfterTwoFramesAfterStop));
    ASSERT_TRUE(xAfterTwoFramesAfterStop.has_value());
    EXPECT_NEAR(*xAfterTwoFramesAfterStop, 0.0, kPositionTolerance)
        << "after Stop, the graph does not play in the editing world";
}

// The pause stops the world clock, which holds the graph's pose as it holds a clip's pose.
TEST_F(PlayModeAnimationGraphTests, PauseKeepsTheGraphSystemOnAndResumePlaysTheGraphOn)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    RunOneFrame(*m_AnimationGraph, m_World);
    m_PlayMode.TogglePause();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Paused);
    EXPECT_TRUE(RunsNow(*m_AnimationGraph))
        << "the pause keeps the graph system on, as it keeps the Animation system";

    m_PlayMode.TogglePause();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    RunOneFrame(*m_AnimationGraph, m_World);
    const std::optional<float64> xAfterResume = EntityXWith<Components::Animator>(m_World);
    ASSERT_TRUE(xAfterResume.has_value());
    EXPECT_NEAR(*xAfterResume, kWalkMetersPerSecond * kFrameSeconds, kPositionTolerance)
        << "after Resume, a frame plays the graph on";
    m_PlayMode.ExitPlayMode();
}

} // namespace GameEngine::Editor
