// The editor writes one log line for a Play start and one for a Stop. Each line holds the time of each stage once,
// from the start of the transition to the end of the first whole frame after it.

#include <gtest/gtest.h>

#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "PlayMode/PlayModeManager.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

struct SlowToRelease
{
    int32 Value = 0;
};

constexpr auto kReleaseTime = std::chrono::milliseconds(20);
constexpr float64 kReleaseMs = std::chrono::duration<float64, std::milli>(kReleaseTime).count();

struct StageLine
{
    float64 TotalMs = 0.0;
    std::vector<std::string> Names;
    std::vector<float64> Ms;
};

// Reads "<text> took <total> ms: <stage> <ms>, <stage> <ms>".
StageLine ReadStageLine(const std::string& line)
{
    StageLine result;
    const std::size_t took = line.find(" took ");
    result.TotalMs = std::stod(line.substr(took + 6));
    std::size_t begin = line.find(": ", took) + 2;
    while (begin < line.size())
    {
        const std::size_t end = std::min(line.find(", ", begin), line.size());
        const std::string item = line.substr(begin, end - begin);
        const std::size_t space = item.rfind(' ');
        result.Names.push_back(item.substr(0, space));
        result.Ms.push_back(std::stod(item.substr(space + 1)));
        begin = end + 2;
    }
    return result;
}

class PlayModeStageLogTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        m_World.RegisterOnRemove<SlowToRelease>([](SlowToRelease&) { std::this_thread::sleep_for(kReleaseTime); });
        m_World.AddComponentImmediate(m_World.CreateEntity(), SlowToRelease{});
        m_PlayMode.SetWorld(&m_World);
    }

    // The lines of `transition` in the log so far.
    std::vector<StageLine> StageLines(std::string_view transition)
    {
        Logger::Log::Flush();
        std::vector<StageLine> found;
        for (const std::string& line : m_Lines)
            if (line.find("PlayMode: " + std::string(transition) + " took ") != std::string::npos)
                found.push_back(ReadStageLine(line));
        return found;
    }

    // The frame count that a transition gets when it starts now.
    static uint64 FrameCountNow()
    {
        const Application* application = Application::Get();
        return application ? application->GetFrameCount() : 0;
    }

    ECS::World m_World;
    PlayModeManager m_PlayMode;
    std::vector<std::string> m_Lines;
    TestLog::ScopedEngineLogCapture m_Capture{&m_Lines};
};

// The parts add up to the total: no stage is counted twice and no time between two stages is lost.
void ExpectStagesAddUp(const StageLine& line)
{
    float64 sum = 0.0;
    for (const float64 ms : line.Ms)
        sum += ms;
    constexpr float64 kRoundingMs = 0.05;
    EXPECT_NEAR(sum, line.TotalMs, kRoundingMs * static_cast<float64>(line.Ms.size() + 1));
}

TEST_F(PlayModeStageLogTests, APlayStartWritesOneLineWithEachStageOnce)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    const uint64 frame = FrameCountNow();
    m_PlayMode.GetStageLog().NotifyFrameStarted(frame + 1);
    EXPECT_TRUE(StageLines("Play start").empty()) << "the line came before the end of the first whole frame";

    // No Hierarchy panel is here, so no refresh runs: the line does not wait for one.
    m_PlayMode.GetStageLog().NotifyFrameStarted(frame + 2);
    m_PlayMode.GetStageLog().NotifyFrameStarted(frame + 3);
    const std::vector<StageLine> lines = StageLines("Play start");
    ASSERT_EQ(lines.size(), 1u);
    const std::vector<std::string> stages{"entry callbacks",
                                          "undo history",
                                          "zone and note copies",
                                          "world snapshot",
                                          "entity set",
                                          "previews and system switches",
                                          "animators",
                                          "named prefabs",
                                          "user systems",
                                          "script enter",
                                          "panel notice",
                                          "play callbacks",
                                          "rest of its frame",
                                          "next frame"};
    EXPECT_EQ(lines[0].Names, stages);
    ExpectStagesAddUp(lines[0]);
}

TEST_F(PlayModeStageLogTests, AStopWritesOneLineWithEachStageOnceAndTheClearApartFromTheRestore)
{
    m_PlayMode.EnterPlayMode();
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    PlayModeStageLog& log = m_PlayMode.GetStageLog();
    log.BeginPostedRefresh();
    log.EndPostedRefresh();
    const uint64 frame = FrameCountNow();
    log.NotifyFrameStarted(frame + 1);
    EXPECT_TRUE(StageLines("Stop").empty()) << "the line came before the end of the first whole frame";

    log.NotifyFrameStarted(frame + 2);
    log.NotifyFrameStarted(frame + 3);
    const std::vector<StageLine> lines = StageLines("Stop");
    ASSERT_EQ(lines.size(), 1u);
    const std::vector<std::string> stages{"exit callbacks",
                                          "script exit",
                                          "player settings",
                                          "terrain zones",
                                          "user systems",
                                          "scene loads and game UI",
                                          "physics",
                                          "audio",
                                          "clear",
                                          "restore",
                                          "render state",
                                          "notes and freed copies",
                                          "prefabs and native scripts",
                                          "panel notice",
                                          "undo history",
                                          "end callbacks",
                                          "Hierarchy refresh",
                                          "rest of its frame",
                                          "next frame"};
    ASSERT_EQ(lines[0].Names, stages);
    ExpectStagesAddUp(lines[0]);

    // The release hook of the one component runs in the clear.
    EXPECT_GE(lines[0].Ms[8], kReleaseMs) << "the clear's time is not in its stage";
}

// A click and the Stop shortcut start the transition in the event pump, before the update of the same frame. That
// update ends nothing, so the work of the frame is in the stage of its frame.
TEST_F(PlayModeStageLogTests, AnUpdateOfTheFrameThatStartedTheTransitionEndsNoFrame)
{
    PlayModeStageLog log;
    log.Begin("Stop", 5);
    log.NotifyFrameStarted(5);
    std::this_thread::sleep_for(kReleaseTime);
    log.NotifyFrameStarted(6);
    EXPECT_TRUE(StageLines("Stop").empty()) << "the line came before the end of the first whole frame";

    log.NotifyFrameStarted(7);
    const std::vector<StageLine> lines = StageLines("Stop");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].Names, (std::vector<std::string>{"rest of its frame", "next frame"}));
    EXPECT_GE(lines[0].Ms[0], kReleaseMs) << "the work of the frame is not in the stage of its frame";
}

TEST_F(PlayModeStageLogTests, AFrameThatEndsInsideTheRefreshIsNotCountedTwice)
{
    PlayModeStageLog log;
    log.Begin("Stop", 5);
    log.BeginPostedRefresh();
    std::this_thread::sleep_for(kReleaseTime);
    log.NotifyFrameStarted(6);
    log.EndPostedRefresh();
    log.NotifyFrameStarted(7);
    const std::vector<StageLine> lines = StageLines("Stop");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].Names, (std::vector<std::string>{"rest of its frame", "Hierarchy refresh", "next frame"}));
    ExpectStagesAddUp(lines[0]);
}

} // namespace
} // namespace GameEngine::Editor
