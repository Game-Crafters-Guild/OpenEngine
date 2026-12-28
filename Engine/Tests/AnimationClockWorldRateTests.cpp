// The animation clock (Time::GetCumulativeSeconds) advances by the time that the shown world advances: the primary
// world that EngineCore's rendering loop updates. The real clock (Time::GetCumulativeRealSeconds) does not. Each test
// drives frames in the order of Application::Tick: the frame's stamp, the application's update, the rendering loop.

#include "TemporaryWorkspaceEngineFixture.h"

#include "Components/Rendering/WindVolume.h"
#include "Core/Time.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SimulationClock.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewTemporalHistory.h"
#include "Engine/Rendering/WindField.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include "../Modules/Rendering/Tests/ScopedEnvVar.h"
#include "TestDeviceHelper.h"

#include <limits>
#include <memory>
#include <optional>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{

// Exact in binary, so the sums below have no rounding.
constexpr float32 kFrameSeconds = 1.0f / 64.0f;
constexpr float64 kMaxFrameSeconds = ECS::SimulationClock::kMaxFrameDeltaSeconds;
using PauseSource = ECS::SimulationClock::PauseSource;

void SubmitDeviceFrame(Rendering::IDevice& device)
{
    if (!device.BeginFrame())
        return;
    if (const auto commands = device.CreateCommandList(Rendering::IDevice::QueueType::Graphics))
    {
        commands->Begin();
        commands->End();
        const std::vector<Rendering::CommandList*> lists{commands.get()};
        device.ExecuteCommandLists(lists);
    }
    device.Present();
}

class AnimationClockWorldRateTests : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    void SetUp() override
    {
        Testing::TemporaryWorkspaceEngineFixture::SetUp();
        if (HasFatalFailure())
            return;
        Time::SetDeterministicStep(std::nullopt);
        EngineCore& engine = EngineCore::GetInstance();
        ASSERT_TRUE(engine.EnableRenderingLoop(&m_RenderServices));
        m_World = engine.GetPrimaryWorld();
        ASSERT_NE(m_World, nullptr);
    }

    void TearDown() override
    {
        Time::SetDeterministicStep(std::nullopt);
        EngineCore::GetInstance().SetRenderingLoopAutoDrive(true);
        // Here and not in the test, so that a failed assertion also leaves no loop or services on a dead device.
        if (m_Device)
        {
            m_Device->WaitForIdle();
            EngineCore::GetInstance().DisableRenderingLoop();
            m_RenderServices.Shutdown();
            m_Device->Shutdown();
        }
        Testing::TemporaryWorkspaceEngineFixture::TearDown();
    }

    ECS::SimulationClock& WorldClock() { return m_World->GetSimulationClock(); }

    // One frame of the application, with `applicationUpdate` where a game's own update runs. Returns the seconds that
    // the animation clock advanced.
    template <typename ApplicationUpdate>
    static float64 Frame(float32 deltaSeconds, ApplicationUpdate&& applicationUpdate)
    {
        const float64 before = Time::GetCumulativeSeconds();
        Time::Detail::SetFrameDeltaTime(deltaSeconds);
        applicationUpdate();
        EngineCore::GetInstance().Update(deltaSeconds);
        return Time::GetCumulativeSeconds() - before;
    }

    static float64 Frame(float32 deltaSeconds = kFrameSeconds)
    {
        return Frame(deltaSeconds, [] {});
    }

    // Null, but for the test that loses it.
    std::unique_ptr<Rendering::IDevice> m_Device;
    RenderServices m_RenderServices;
    ECS::World* m_World = nullptr;
};

} // namespace

TEST_F(AnimationClockWorldRateTests, AWorldAtItsOwnPaceAdvancesTheClockByTheFrame)
{
    EXPECT_DOUBLE_EQ(Frame(), kFrameSeconds);
    EXPECT_DOUBLE_EQ(Frame(), kFrameSeconds);
}

TEST_F(AnimationClockWorldRateTests, APausedWorldHoldsTheClockUntilEveryPauseEnds)
{
    WorldClock().Pause(PauseSource::Game);
    EXPECT_DOUBLE_EQ(Frame(), 0.0);
    WorldClock().Pause(PauseSource::Editor);
    WorldClock().Resume(PauseSource::Game);
    EXPECT_DOUBLE_EQ(Frame(), 0.0) << "the editor still pauses the world";
    WorldClock().Resume(PauseSource::Editor);
    EXPECT_DOUBLE_EQ(Frame(), kFrameSeconds) << "the first frame after a pause adds its own time alone";
}

TEST_F(AnimationClockWorldRateTests, APauseThatTheGameAsksForInItsUpdateHoldsTheClockInTheSameFrame)
{
    EXPECT_DOUBLE_EQ(Frame(kFrameSeconds, [this] { WorldClock().Pause(PauseSource::Game); }), 0.0);
    EXPECT_DOUBLE_EQ(Frame(kFrameSeconds, [this] { WorldClock().Resume(PauseSource::Game); }), kFrameSeconds);
}

TEST_F(AnimationClockWorldRateTests, TheTimeScaleSetsThePaceOfTheClock)
{
    ASSERT_TRUE(WorldClock().SetTimeScale(0.5));
    EXPECT_DOUBLE_EQ(Frame(), 0.5 * kFrameSeconds);
    ASSERT_TRUE(WorldClock().SetTimeScale(8.0));
    EXPECT_DOUBLE_EQ(Frame(), 8.0 * kFrameSeconds);
    ASSERT_TRUE(WorldClock().SetTimeScale(0.0));
    EXPECT_DOUBLE_EQ(Frame(), 0.0);
}

// The frames that a game meets one after the other, a hitch among them. After each one the clock has moved by what the
// world has moved.
TEST_F(AnimationClockWorldRateTests, TheClockAdvancesByTheSecondsThatTheWorldAdvances)
{
    struct Setting
    {
        float32 DeltaSeconds;
        float64 TimeScale;
        float64 DriftDilation;
        bool Paused;
    };
    // Times a dilation of 2 it overflows, and the world drops such a frame.
    constexpr float64 kLargestScale = std::numeric_limits<float64>::max();
    const std::vector<Setting> frames = {{kFrameSeconds, 1.0, 1.0, false}, {kFrameSeconds, 0.25, 1.0, false},
                                         {5.0f, 1.0, 1.0, false},          {5.0f, 2.0, 1.0, true},
                                         {5.0f, 2.0, 1.0, false},          {kFrameSeconds, 1.0, 1.5, false},
                                         {0.0f, 1.0, 1.0, false},          {kFrameSeconds, kLargestScale, 2.0, false},
                                         {kFrameSeconds, 1.0, 1.0, false}};
    for (size_t index = 0; index < frames.size(); ++index)
    {
        SCOPED_TRACE(::testing::Message() << "frame " << index);
        const Setting& frame = frames[index];
        ASSERT_TRUE(WorldClock().SetTimeScale(frame.TimeScale));
        ASSERT_TRUE(WorldClock().SetDriftDilation(frame.DriftDilation));
        frame.Paused ? WorldClock().Pause(PauseSource::Game) : WorldClock().Resume(PauseSource::Game);
        const float64 advanced = Frame(frame.DeltaSeconds);
        EXPECT_DOUBLE_EQ(advanced, WorldClock().GetFrameSeconds());
    }
}

// A recording pins the step. The measured delta and its maximum do not count then; the world's rate does.
TEST_F(AnimationClockWorldRateTests, APinnedStepIsExactAtTheWorldsPaceAndHoldsWhileTheWorldIsPaused)
{
    constexpr float32 kLongStep = 0.5f;
    static_assert(kLongStep > kMaxFrameSeconds);
    Time::SetDeterministicStep(kLongStep);
    EXPECT_DOUBLE_EQ(Frame(), kLongStep);
    ASSERT_TRUE(WorldClock().SetTimeScale(0.5));
    EXPECT_DOUBLE_EQ(Frame(), 0.5 * kLongStep);
    WorldClock().Pause(PauseSource::Game);
    EXPECT_DOUBLE_EQ(Frame(), 0.0);
    WorldClock().Resume(PauseSource::Game);
    Time::SetDeterministicStep(0.0f);
    EXPECT_DOUBLE_EQ(Frame(), 0.0) << "a recorder that holds the clock holds it while the world runs";
}

// When the HDR output changes, the editor updates the world once more, by no time, before the frame's own update.
TEST_F(AnimationClockWorldRateTests, ASecondUpdateOfTheWorldInAFrameAddsNothing)
{
    const float64 before = Time::GetCumulativeSeconds();
    Frame();
    EngineCore::GetInstance().StepRenderingLoop(0.0f);
    EXPECT_DOUBLE_EQ(Time::GetCumulativeSeconds() - before, kFrameSeconds) << "after the frame's own update";

    const auto updateByNoTime = [] { EngineCore::GetInstance().StepRenderingLoop(0.0f); };
    EXPECT_DOUBLE_EQ(Frame(kFrameSeconds, updateByNoTime), kFrameSeconds) << "before the frame's own update";
    WorldClock().Pause(PauseSource::Editor);
    EXPECT_DOUBLE_EQ(Frame(kFrameSeconds, updateByNoTime), 0.0) << "a paused world";
}

// A host that stops the rendering loop (the editor behind its project picker) stops the world and the clock.
TEST_F(AnimationClockWorldRateTests, AFrameThatDoesNotUpdateTheWorldAddsNothingThenOrLater)
{
    EngineCore& engine = EngineCore::GetInstance();
    engine.SetRenderingLoopAutoDrive(false);
    EXPECT_DOUBLE_EQ(Frame(), 0.0);
    EXPECT_DOUBLE_EQ(Frame(5.0f), 0.0);
    engine.SetRenderingLoopAutoDrive(true);
    EXPECT_DOUBLE_EQ(Frame(), kFrameSeconds);
    EXPECT_DOUBLE_EQ(WorldClock().GetFrameSeconds(), kFrameSeconds);
}

// The rendering loop skips the world while the device is lost. The clock waits with it, and does not catch up after.
TEST_F(AnimationClockWorldRateTests, ALostDeviceHoldsTheClockAsItHoldsTheWorld)
{
    using Rendering::DeviceHealth;
    const Rendering::Tests::ScopedEnvVar loseTheSecondSubmit("GE_VK_FORCE_DEVICE_LOST", "2");
    m_Device = CreateVulkanDeviceFast();
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(m_RenderServices.Initialize(m_Device.get()));

    for (int frame = 0; frame < 16 && m_Device->GetDeviceHealth() == DeviceHealth::Healthy; ++frame)
        SubmitDeviceFrame(*m_Device);
    ASSERT_EQ(m_Device->GetDeviceHealth(), DeviceHealth::Lost);
    EXPECT_DOUBLE_EQ(Frame(), 0.0);
    EXPECT_DOUBLE_EQ(Frame(5.0f), 0.0);

    m_Device->TickDeviceRecovery();
    ASSERT_EQ(m_Device->GetDeviceHealth(), DeviceHealth::Healthy);
    ASSERT_TRUE(m_Device->BeginFrame());
    EXPECT_DOUBLE_EQ(Frame(), kFrameSeconds);
    EXPECT_DOUBLE_EQ(WorldClock().GetFrameSeconds(), kFrameSeconds);
}

TEST_F(AnimationClockWorldRateTests, AnotherWorldWithItsOwnRateDoesNotMoveTheClock)
{
    ECS::World preview;
    ECS::SystemManager previewSystems;
    ASSERT_TRUE(preview.GetSimulationClock().SetTimeScale(4.0));
    const auto updatePreview = [&] { previewSystems.Update(preview, kFrameSeconds); };

    EXPECT_DOUBLE_EQ(Frame(kFrameSeconds, updatePreview), kFrameSeconds) << "a faster preview";
    WorldClock().Pause(PauseSource::Game);
    EXPECT_DOUBLE_EQ(Frame(kFrameSeconds, updatePreview), 0.0) << "a preview that runs while the shown world is paused";
    WorldClock().Resume(PauseSource::Game);
    preview.GetSimulationClock().Pause(PauseSource::Game);
    EXPECT_DOUBLE_EQ(Frame(kFrameSeconds, updatePreview), kFrameSeconds) << "a paused preview";
}

TEST_F(AnimationClockWorldRateTests, TheRealClockKeepsThePaceOfTheFramesWhateverTheWorldDoes)
{
    const float64 before = Time::GetCumulativeRealSeconds();
    WorldClock().Pause(PauseSource::Game);
    Frame();
    ASSERT_TRUE(WorldClock().SetTimeScale(8.0));
    WorldClock().Resume(PauseSource::Game);
    Frame();
    EngineCore::GetInstance().SetRenderingLoopAutoDrive(false);
    Frame();
    EXPECT_DOUBLE_EQ(Time::GetCumulativeRealSeconds() - before, 3.0 * kFrameSeconds);
    Frame(5.0f);
    EXPECT_DOUBLE_EQ(Time::GetCumulativeRealSeconds() - before, 3.0 * kFrameSeconds + kMaxFrameSeconds);
}

// Motion vectors of what the clock deforms come from the difference of a view's two samples.
TEST_F(AnimationClockWorldRateTests, AViewHasNoClockMotionFromTheFirstPausedFrameOn)
{
    constexpr Rendering::ViewId kView = static_cast<Rendering::ViewId>(7);
    ViewTemporalHistory history;
    uint64 frameIndex = 0;
    const auto clockMotion = [&] {
        Frame();
        const ViewDeformationClock clock = history.ResolveDeformationClock(Time::GetCumulativeSeconds());
        ViewTemporalSample current{};
        current.DeformationTimeSeconds = clock.TimeSeconds;
        current.DeformationScrollSeconds = m_RenderServices.GetScrollAnimationTimeSeconds();
        current.DeformationOrigin = clock.Origin;
        ++frameIndex;
        const ViewTemporalSample* previous = history.Advance(kView, frameIndex, current, frameIndex - 1);
        return Mathematics::Vector2(current.DeformationTimeSeconds - previous->DeformationTimeSeconds,
                                    current.DeformationScrollSeconds - previous->DeformationScrollSeconds);
    };
    clockMotion();
    EXPECT_GT(clockMotion().x, 0.0f) << "the clock does not move, so the test shows nothing";
    WorldClock().Pause(PauseSource::Game);
    EXPECT_EQ(clockMotion(), Mathematics::Vector2(0.0f, 0.0f));
    EXPECT_EQ(clockMotion(), Mathematics::Vector2(0.0f, 0.0f));
}

// The wind system runs in the loop that advances the clock, so a gust travels in the frame that gives it time.
TEST_F(AnimationClockWorldRateTests, TheGustsTravelWithTheWorldAndStandWhileItIsPaused)
{
    constexpr float32 kWindMetersPerSecond = 8.0f;
    Components::WindVolume wind{};
    wind.IsGlobal = true;
    wind.DirectionX = 1.0f;
    wind.DirectionZ = 0.0f;
    wind.Speed = kWindMetersPerSecond;
    m_World->AddComponentImmediate(m_World->CreateEntity(), wind);
    const auto traveledMeters = [this] {
        const auto field = WindField::Read(*m_World);
        return field.Profile().GustTravel().x * field.Profile().Settings().GustSizeMeters;
    };
    Frame();
    const float32 start = traveledMeters();
    Frame();
    EXPECT_NEAR(traveledMeters() - start, kWindMetersPerSecond * kFrameSeconds, 1.0e-4f);

    WorldClock().Pause(PauseSource::Game);
    const float32 atPause = traveledMeters();
    for (int frame = 0; frame < 10; ++frame)
        Frame();
    EXPECT_FLOAT_EQ(traveledMeters(), atPause);
    WorldClock().Resume(PauseSource::Game);
    Frame();
    EXPECT_NEAR(traveledMeters() - atPause, kWindMetersPerSecond * kFrameSeconds, 1.0e-4f);
}
