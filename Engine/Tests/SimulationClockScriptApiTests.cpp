// The SimulationClock script API through its generated table, as a C# script calls it, on a headless
// engine's primary world: the reads answer as the clock does, a refused value returns false and changes
// nothing, and the game's pause and resume leave the editor's pause in place.
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Entity.h"
#include "ECS/SimulationClock.h"
#include "Scripting/ScriptingABI.h"
#include "Scripting/ScriptsConfig.h"
#include "scripting/SimulationClock.script.gen.h"

#include <cstdint>
#include <limits>
#include <memory>

#include <gtest/gtest.h>

using namespace GameEngine;
using PauseSource = ECS::SimulationClock::PauseSource;

namespace
{
constexpr double kStep = ECS::SimulationClock::kDefaultFixedDeltaSeconds;

class ClockScriptApplication final : public Application
{
  public:
    using Application::Application;
};

const GE_SimulationClock_Table_v1& Table()
{
    const void* table = nullptr;
    uint32_t size = 0;
    EXPECT_EQ(GE_SimulationClock_GetInterface(GE_SimulationClock_Hash, &table, &size), GE_Result_Ok);
    EXPECT_EQ(size, sizeof(GE_SimulationClock_Table_v1));
    return *static_cast<const GE_SimulationClock_Table_v1*>(table);
}

bool ScriptIsPaused()
{
    uint8_t paused = 0;
    EXPECT_EQ(Table().IsPaused(&paused), GE_Result_Ok);
    return paused != 0;
}

uint32_t ScriptStepsThisFrame()
{
    uint32_t steps = 0;
    EXPECT_EQ(Table().GetStepsThisFrame(&steps), GE_Result_Ok);
    return steps;
}

class SimulationClockScriptApiTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "SimulationClockScriptApiTest";
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.Headless = true;
        m_Application = std::make_unique<ClockScriptApplication>(config);
        ASSERT_TRUE(m_Application->Initialize());
        ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(world, nullptr);
        m_Clock = &world->GetSimulationClock();
    }

    void TearDown() override
    {
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
    }

    std::unique_ptr<ClockScriptApplication> m_Application;
    ECS::SimulationClock* m_Clock = nullptr;
};

} // namespace

TEST_F(SimulationClockScriptApiTest, ReadsAnswerAsTheClockOfThePrimaryWorld)
{
    m_Clock->SetTimeScale(0.5);
    m_Clock->Advance(kStep * 3.0);
    ASSERT_TRUE(m_Clock->BeginStep());

    uint64_t tick = 0;
    uint32_t stepInFrame = 0;
    float alpha = 0.0f;
    double fixedDelta = 0.0;
    double timeScale = 0.0;
    ASSERT_EQ(Table().GetTick(&tick), GE_Result_Ok);
    ASSERT_EQ(Table().GetStepInFrame(&stepInFrame), GE_Result_Ok);
    ASSERT_EQ(Table().GetAlpha(&alpha), GE_Result_Ok);
    ASSERT_EQ(Table().GetFixedDeltaSeconds(&fixedDelta), GE_Result_Ok);
    ASSERT_EQ(Table().GetTimeScale(&timeScale), GE_Result_Ok);
    EXPECT_EQ(tick, m_Clock->GetTick());
    EXPECT_EQ(ScriptStepsThisFrame(), 1u);
    EXPECT_EQ(stepInFrame, 1u);
    EXPECT_NEAR(alpha, 0.5f, 1.0e-6f);
    EXPECT_EQ(fixedDelta, kStep);
    EXPECT_EQ(timeScale, 0.5);
    EXPECT_FALSE(ScriptIsPaused());
}

TEST_F(SimulationClockScriptApiTest, SettersChangeTheClockAndARefusedValueReturnsFalse)
{
    uint8_t accepted = 0;
    ASSERT_EQ(Table().SetTimeScale(2.0, &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 1u);
    ASSERT_EQ(Table().SetTimeScale(-1.0, &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 0u);
    ASSERT_EQ(Table().SetTimeScale(std::numeric_limits<double>::infinity(), &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(m_Clock->GetTimeScale(), 2.0);

    ASSERT_EQ(Table().SetFixedDeltaSeconds(kStep * 2.0, &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 1u);
    ASSERT_EQ(Table().SetFixedDeltaSeconds(0.0, &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 0u);
    ASSERT_EQ(Table().SetFixedDeltaSeconds(std::numeric_limits<double>::infinity(), &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 0u);
    EXPECT_EQ(m_Clock->GetFixedDeltaSeconds(), kStep * 2.0);

    ASSERT_EQ(Table().SetMaxStepsPerFrame(1, &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 1u);
    ASSERT_EQ(Table().SetMaxStepsPerFrame(0, &accepted), GE_Result_Ok);
    EXPECT_EQ(accepted, 0u);
    uint32_t maxSteps = 0;
    ASSERT_EQ(Table().GetMaxStepsPerFrame(&maxSteps), GE_Result_Ok);
    EXPECT_EQ(maxSteps, 1u) << "the step cap the script set, not the refused 0";
    m_Clock->Advance(ECS::SimulationClock::kMaxFrameDeltaSeconds);
    EXPECT_EQ(ScriptStepsThisFrame(), 1u) << "the step cap the script set";
}

// The script's Pause is the game's pause: the editor's Resume keeps it. A game's Resume removes only the
// game's pause: the editor's pause stays until the editor removes it.
TEST_F(SimulationClockScriptApiTest, GamePauseKeepsTheTimeScaleAndGameResumeKeepsTheEditorsPause)
{
    m_Clock->SetTimeScale(2.0);
    ASSERT_EQ(Table().Pause(), GE_Result_Ok);
    EXPECT_TRUE(ScriptIsPaused());
    EXPECT_EQ(m_Clock->GetTimeScale(), 2.0);
    m_Clock->Advance(kStep);
    EXPECT_EQ(ScriptStepsThisFrame(), 0u);
    m_Clock->Resume(PauseSource::Editor);
    EXPECT_TRUE(ScriptIsPaused()) << "the editor's Resume keeps the game's pause";

    m_Clock->Pause(PauseSource::Editor);
    ASSERT_EQ(Table().Resume(), GE_Result_Ok);
    EXPECT_TRUE(ScriptIsPaused()) << "the editor's pause stays";
    m_Clock->Advance(kStep);
    EXPECT_EQ(ScriptStepsThisFrame(), 0u);

    m_Clock->Resume(PauseSource::Editor);
    EXPECT_FALSE(ScriptIsPaused());
    m_Clock->Advance(kStep);
    EXPECT_EQ(ScriptStepsThisFrame(), 2u);
}
