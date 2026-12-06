// A value curve plays only in Play: in a scene open for editing, a curve with the defaults of a new component does
// not write its target or its Playing flag, and a save writes the values that the scene file holds. Play drives the
// target to the curve's end, Stop puts the authored values back, and the pause keeps the curve system on.

#include <gtest/gtest.h>

#include "PlayModeEditingWorldFixture.h"

#include "Components/Animation/ValueCurve.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/Systems/ValueCurveSystem.h"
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

// Two frames of 1 s take a curve of the default duration of 1 s past its end.
constexpr int kFramesPastTheEnd = 2;
constexpr float64 kPositionTolerance = 1e-4;
// The entity's x in the scene file, outside the curve's default output range of 0 to 1.
constexpr float32 kAuthoredX = 5.0f;

// The Playing flag of the value curve, or no value when the world has no value curve.
std::optional<bool> CurvePlaying(ECS::World& world)
{
    std::optional<bool> playing;
    world.Query<ECS::Read<Components::ValueCurve>>().Each(
        [&playing](const Components::ValueCurve& curve) { playing = curve.Playing; });
    return playing;
}

// The authored entity is at x = 5 and has a value curve with the defaults of a new component, put on its x position.
class PlayModeValueCurveTests : public PlayModeEditingWorldFixture
{
  protected:
    static void SetUpTestSuite()
    {
        StartEngine("ge_play_mode_value_curve");
        if (HasFatalFailure())
            return;

        Components::Transform transform{};
        transform.Translate(kAuthoredX, 0.0f, 0.0f);
        Components::ValueCurve curve{};
        curve.ApplyToTarget = true;
        curve.Target = Components::ValueCurveTarget::TransformPositionX;
        SaveAuthoredScene(curve, transform);
    }

    void SetUp() override
    {
        PlayModeEditingWorldFixture::SetUp();
        if (HasFatalFailure())
            return;
        m_ValueCurve = EngineCore::GetInstance()
                           .GetRenderingLoop()
                           ->GetSystemManager()
                           ->GetSystem<Engine::Renderer::ValueCurveSystem>();
        ASSERT_NE(m_ValueCurve, nullptr);
    }

    ECS::ISystem* m_ValueCurve = nullptr;
};

} // namespace

TEST_F(PlayModeValueCurveTests, AValueCurveDoesNotChangeItsTargetOrItsPlayingFlagInTheEditingWorld)
{
    const std::string authoredPosition = PropertyLine(m_Scene, "Transform.position");
    ASSERT_FALSE(authoredPosition.empty());
    const std::string authoredPlaying = PropertyLine(m_Scene, "ValueCurve.playing");
    ASSERT_EQ(authoredPlaying, "ValueCurve.playing = true");
    const std::optional<float64> authoredX = EntityXWith<Components::ValueCurve>(m_World);
    ASSERT_TRUE(authoredX.has_value());
    ASSERT_NEAR(*authoredX, kAuthoredX, kPositionTolerance);

    for (int frame = 0; frame < kFramesPastTheEnd; ++frame)
        RunOneFrame(*m_ValueCurve, m_World);
    const std::optional<float64> xAfterFrames = EntityXWith<Components::ValueCurve>(m_World);
    const std::optional<bool> playingAfterFrames = CurvePlaying(m_World);
    RecordProperty("CurveEntityXAfterFrames", ::testing::PrintToString(xAfterFrames));
    RecordProperty("PlayingAfterFrames", ::testing::PrintToString(playingAfterFrames));
    ASSERT_TRUE(xAfterFrames.has_value());
    EXPECT_NEAR(*xAfterFrames, kAuthoredX, kPositionTolerance) << "frames of the editing world past the curve's end";
    EXPECT_EQ(playingAfterFrames, std::optional<bool>(true))
        << "the editing world keeps the Playing flag that the scene file holds";

    RecordProperty("SceneMarkedChanged", m_Document.IsDirty() ? "true" : "false");
    ASSERT_TRUE(m_Document.Save());
    RecordProperty("SavedPositionLine", PropertyLine(m_Scene, "Transform.position"));
    RecordProperty("SavedPlayingLine", PropertyLine(m_Scene, "ValueCurve.playing"));
    EXPECT_EQ(PropertyLine(m_Scene, "Transform.position"), authoredPosition)
        << "a save writes the position that the scene file held";
    EXPECT_EQ(PropertyLine(m_Scene, "ValueCurve.playing"), authoredPlaying)
        << "a save writes the Playing flag that the scene file held";
}

// One frame of 1 s takes a curve of the default duration to its end.
TEST_F(PlayModeValueCurveTests, PlayDrivesTheTargetToTheCurvesEndAndStopPutsTheAuthoredValuesBack)
{
    const float32 endValue = Components::ValueCurve{}.EndValue;
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    RunOneFrame(*m_ValueCurve, m_World);
    const std::optional<float64> xInPlay = EntityXWith<Components::ValueCurve>(m_World);
    ASSERT_TRUE(xInPlay.has_value());
    EXPECT_NEAR(*xInPlay, endValue, kPositionTolerance) << "Play drives x to the curve's end value";
    EXPECT_EQ(CurvePlaying(m_World), std::optional<bool>(false))
        << "in Play, a curve that does not loop stops at its end";

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    const std::optional<float64> xAfterStop = EntityXWith<Components::ValueCurve>(m_World);
    ASSERT_TRUE(xAfterStop.has_value());
    EXPECT_NEAR(*xAfterStop, kAuthoredX, kPositionTolerance) << "Stop puts the authored x back";
    EXPECT_EQ(CurvePlaying(m_World), std::optional<bool>(true)) << "Stop puts the authored Playing flag back";
    RunOneFrame(*m_ValueCurve, m_World);
    const std::optional<float64> xAfterAFrameAfterStop = EntityXWith<Components::ValueCurve>(m_World);
    RecordProperty("CurveEntityXAfterAFrameAfterStop", ::testing::PrintToString(xAfterAFrameAfterStop));
    ASSERT_TRUE(xAfterAFrameAfterStop.has_value());
    EXPECT_NEAR(*xAfterAFrameAfterStop, kAuthoredX, kPositionTolerance)
        << "after Stop, the curve does not play in the editing world";
}

// The pause stops the world clock, which holds the curve's time as it holds a clip's time.
TEST_F(PlayModeValueCurveTests, PauseKeepsTheCurveSystemOnAndResumePlaysTheCurveOn)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    m_PlayMode.TogglePause();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Paused);
    EXPECT_TRUE(RunsNow(*m_ValueCurve))
        << "the pause keeps the curve system on, as it keeps the Animation system";

    m_PlayMode.TogglePause();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    RunOneFrame(*m_ValueCurve, m_World);
    const std::optional<float64> xAfterResume = EntityXWith<Components::ValueCurve>(m_World);
    ASSERT_TRUE(xAfterResume.has_value());
    EXPECT_NEAR(*xAfterResume, Components::ValueCurve{}.EndValue, kPositionTolerance)
        << "after Resume, a frame plays the curve on";
    m_PlayMode.ExitPlayMode();
}

} // namespace GameEngine::Editor
