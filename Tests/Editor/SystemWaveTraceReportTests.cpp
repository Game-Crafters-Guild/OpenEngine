// get_ecs_wave_trace's reply (BuildSystemWaveTraceReport) over hand-built frames whose every
// derived number is known: makespans, gaps, join waits, inline and helped work, and where the
// frame's publishes came from. Also the reply of a trace whose plan needs more than its ring's budget.

#include <gtest/gtest.h>

#include "DebugServer/SystemWaveTraceReport.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/ScopedAllocationRecord.h"

#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{

using GameEngine::ECS::SystemWaveTrace;
using GameEngine::Editor::BuildSystemWaveTraceReport;
using GameEngine::Editor::RunSystemWaveTraceRequest;
using GameEngine::Editor::SystemWaveTraceContext;

constexpr std::uint64_t kUs = 1000;
constexpr std::uint64_t kMs = 1000 * kUs;

// One frame starting at `start`: wave 0 forks "Fast" and "Slow" (published at +10 us, running
// 20 us and 100 us on workers 0 and 1, joined at +115 us after a 100 us wait), then after a
// 5 us gap wave 1 runs "Inline" on the caller for 50 us; 2 us after it the frame ends.
// Slow publishes 3 jobs of its own; the publish loop published 2; the pool saw 7 during the
// update and 9 from this frame's start to the next. The caller reserved room for its samples.
void AddFrame(SystemWaveTrace::FrameSet& frames, std::uint64_t index, std::uint64_t start)
{
    SystemWaveTrace::Frame& frame = frames.Frames.emplace_back();
    frame.Index = index;
    frame.BeginNs = start;
    frame.PublishedAtBegin = 100 + 9 * index;
    frame.PublishedAtEnd = frame.PublishedAtBegin + 7;
    frame.WaveForkPublishes = 2;
    frames.Waves.resize(frames.Waves.size() + 2);
    frames.Systems.resize(frames.Systems.size() + 3);
    frame.Waves = std::span(frames.Waves).last(2);
    frame.Systems = std::span(frames.Systems).last(3);

    SystemWaveTrace::WaveSample& fork = frame.Waves[0];
    fork.PlanWave = 0;
    fork.FirstSystem = 0;
    fork.SystemCount = 2;
    fork.Forks = 2;
    fork.Joins = 1;
    fork.BeginNs = start + 5 * kUs;
    fork.EndNs = start + 120 * kUs;
    fork.JoinWaitNs = 100 * kUs;

    SystemWaveTrace::SystemSample& fast = frame.Systems[0];
    fast.Slot = 0;
    fast.Wave = 0;
    fast.Worker = 0;
    fast.PublishNs = start + 10 * kUs;
    fast.BeginNs = start + 14 * kUs;
    fast.EndNs = start + 34 * kUs;

    SystemWaveTrace::SystemSample& slow = frame.Systems[1];
    slow.Slot = 1;
    slow.Wave = 0;
    slow.Worker = 1;
    slow.PublishNs = start + 10 * kUs;
    slow.BeginNs = start + 16 * kUs;
    slow.EndNs = start + 116 * kUs;
    slow.Publishes = 3;

    SystemWaveTrace::WaveSample& single = frame.Waves[1];
    single.PlanWave = 1;
    single.FirstSystem = 2;
    single.SystemCount = 1;
    single.BeginNs = start + 125 * kUs;
    single.EndNs = start + 175 * kUs;

    SystemWaveTrace::SystemSample& inlineSystem = frame.Systems[2];
    inlineSystem.Slot = 2;
    inlineSystem.Wave = 1;
    inlineSystem.BeginNs = single.BeginNs;
    inlineSystem.EndNs = single.EndNs;

    frame.EndNs = start + 177 * kUs;
}

const std::vector<std::string> kNames = {"Fast", "Slow", "Inline"};

// Frames of AddFrame, one for each {index, start} pair.
SystemWaveTrace::FrameSet MakeFrames(std::initializer_list<std::pair<std::uint64_t, std::uint64_t>> frames)
{
    SystemWaveTrace::FrameSet set;
    set.Frames.reserve(frames.size());
    set.Waves.reserve(2 * frames.size());
    set.Systems.reserve(3 * frames.size());
    for (const auto& [index, start] : frames)
        AddFrame(set, index, start);
    return set;
}

SystemWaveTrace::FrameSet ThreeFrames()
{
    return MakeFrames({{0, 1 * kMs}, {1, 17 * kMs}, {2, 33 * kMs}});
}

SystemWaveTraceContext Context(std::size_t detail = 0)
{
    SystemWaveTraceContext context;
    context.Enabled = true;
    context.FramesRecorded = 3;
    context.SystemNames = kNames;
    context.DetailFrames = detail;
    return context;
}

// A Simulation system with an empty body.
class StepSystem : public GameEngine::ECS::ISystem
{
  public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;
    void Update(GameEngine::ECS::World&, float) override {}
    const char* GetName() const override { return "Step"; }
};

} // namespace

TEST(SystemWaveTraceReportTest, SummarisesTheFramesWithTheirDerivedTimes)
{
    // The newest frame's ECS time runs 3 us longer: 177, 177 and 180 us, whose
    // nearest-rank p95 is the third value (rank 0.95 * 2 = 1.9 rounds to 2).
    SystemWaveTrace::FrameSet frames = ThreeFrames();
    frames.Frames[2].EndNs += 3 * kUs;
    const nlohmann::json report = BuildSystemWaveTraceReport(frames.Frames, Context());

    EXPECT_EQ(report["enabled"], true);
    EXPECT_EQ(report["framesRecorded"], 3);
    EXPECT_EQ(report["frameCapacity"], SystemWaveTrace::kFrameCapacity);
    const nlohmann::json& summary = report["summary"];
    EXPECT_EQ(summary["frames"], 3);
    EXPECT_DOUBLE_EQ(summary["ecsMs"]["median"].get<double>(), 0.177);
    EXPECT_DOUBLE_EQ(summary["ecsMs"]["p95"].get<double>(), 0.180);
    EXPECT_DOUBLE_EQ(summary["ecsMs"]["max"].get<double>(), 0.180);
    EXPECT_DOUBLE_EQ(summary["framePeriodMs"]["median"].get<double>(), 16.0);
    EXPECT_DOUBLE_EQ(summary["joinWaitMs"]["median"].get<double>(), 0.1);
    EXPECT_DOUBLE_EQ(summary["inlineMs"]["median"].get<double>(), 0.05);
    EXPECT_DOUBLE_EQ(summary["helpMs"]["median"].get<double>(), 0.0);
    // 177 us of ECS time minus 115 + 50 us inside waves.
    EXPECT_DOUBLE_EQ(summary["gapsMs"]["median"].get<double>(), 0.012);
    EXPECT_EQ(summary["forkedWaves"]["median"], 1.0);
    EXPECT_EQ(summary["forks"]["median"], 2.0);
    EXPECT_EQ(summary["joins"]["median"], 1.0);
    const nlohmann::json& publishes = summary["publishes"];
    EXPECT_EQ(publishes["waveForks"]["median"], 2.0);
    EXPECT_EQ(publishes["inSystems"]["median"], 3.0);
    EXPECT_EQ(publishes["duringUpdate"]["median"], 7.0);
    EXPECT_EQ(publishes["perFrame"]["median"], 9.0);
    // 9 per frame, 2 + 3 of them attributed.
    EXPECT_EQ(publishes["outsideSystems"]["median"], 4.0);
    EXPECT_EQ(summary["dropped"]["waves"], 0);
}

TEST(SystemWaveTraceReportTest, DescribesEachPlanWave)
{
    const SystemWaveTrace::FrameSet frames = ThreeFrames();
    const nlohmann::json waves = BuildSystemWaveTraceReport(frames.Frames, Context())["waves"];
    ASSERT_EQ(waves.size(), 2u);

    const nlohmann::json& fork = waves[0];
    EXPECT_EQ(fork["planWave"], 0);
    EXPECT_EQ(fork["systems"], (nlohmann::json{"Fast", "Slow"}));
    EXPECT_EQ(fork["frames"], 3);
    EXPECT_DOUBLE_EQ(fork["makespanMs"]["median"].get<double>(), 0.115);
    EXPECT_DOUBLE_EQ(fork["gapBeforeMs"]["median"].get<double>(), 0.005);
    EXPECT_DOUBLE_EQ(fork["joinWaitMs"]["median"].get<double>(), 0.1);
    EXPECT_DOUBLE_EQ(fork["criticalPathMs"]["median"].get<double>(), 0.1);
    // Dispatch delays are 4 us (Fast) and 6 us (Slow) in every frame.
    EXPECT_DOUBLE_EQ(fork["dispatchMs"]["max"].get<double>(), 0.006);

    const nlohmann::json& single = waves[1];
    EXPECT_EQ(single["systems"], (nlohmann::json{"Inline"}));
    EXPECT_DOUBLE_EQ(single["gapBeforeMs"]["median"].get<double>(), 0.005);
    EXPECT_TRUE(single["joinWaitMs"].is_null());
    EXPECT_TRUE(single["dispatchMs"].is_null());
}

TEST(SystemWaveTraceReportTest, DescribesEachSystemSlowestFirst)
{
    const SystemWaveTrace::FrameSet frames = ThreeFrames();
    const nlohmann::json systems = BuildSystemWaveTraceReport(frames.Frames, Context())["systems"];
    ASSERT_EQ(systems.size(), 3u);
    EXPECT_EQ(systems[0]["name"], "Slow");
    EXPECT_EQ(systems[1]["name"], "Inline");
    EXPECT_EQ(systems[2]["name"], "Fast");

    EXPECT_EQ(systems[0]["updates"], 3);
    EXPECT_EQ(systems[0]["forked"], 3);
    EXPECT_EQ(systems[0]["onWorker"], 3);
    EXPECT_EQ(systems[0]["onCaller"], 0);
    EXPECT_DOUBLE_EQ(systems[0]["publishesPerUpdate"].get<double>(), 3.0);
    EXPECT_DOUBLE_EQ(systems[0]["ms"]["median"].get<double>(), 0.1);

    EXPECT_EQ(systems[1]["planWave"], 1);
    EXPECT_EQ(systems[1]["forked"], 0);
    EXPECT_EQ(systems[1]["onCaller"], 3);
}

#if GE_DEBUG_INSTRUMENTATION
TEST(SystemWaveTraceReportTest, DescribesTheChangeMarksOfEachSystem)
{
    // Slow marks 4 chunk columns in each frame, 4, 0 and 3 of them falsely.
    SystemWaveTrace::FrameSet frames = ThreeFrames();
    const std::uint32_t falseStamps[] = {4, 0, 3};
    for (std::size_t f = 0; f < frames.Frames.size(); ++f)
    {
        frames.Frames[f].Systems[1].StampedChunks = 4;
        frames.Frames[f].Systems[1].FalseStamps = falseStamps[f];
    }
    const nlohmann::json systems = BuildSystemWaveTraceReport(frames.Frames, Context())["systems"];
    ASSERT_EQ(systems[0]["name"], "Slow");
    ASSERT_TRUE(systems[0].contains("stampedChunks") && systems[0].contains("falseStamps")) << systems[0].dump();
    ASSERT_TRUE(systems[2].contains("falseStamps")) << systems[2].dump();
    EXPECT_EQ(systems[0]["stampedChunks"]["median"], 4.0);
    EXPECT_EQ(systems[0]["falseStamps"]["median"], 3.0);
    EXPECT_EQ(systems[0]["falseStamps"]["max"], 4.0);
    EXPECT_EQ(systems[2]["name"], "Fast");
    EXPECT_EQ(systems[2]["falseStamps"]["max"], 0.0);
}

// A system in a dropped wave has no sample, so the audit of the window is partial, and the reply says so.
TEST(SystemWaveTraceReportTest, SaysThatTheChangeMarkAuditIsPartialWhenWavesAreDropped)
{
    SystemWaveTrace::FrameSet frames = ThreeFrames();
    const nlohmann::json complete = BuildSystemWaveTraceReport(frames.Frames, Context());
    ASSERT_TRUE(complete.contains("stampAudit")) << complete.dump();
    EXPECT_EQ(complete["stampAudit"]["partial"], false);

    frames.Frames[1].DroppedWaves = 2;
    const nlohmann::json audit = BuildSystemWaveTraceReport(frames.Frames, Context())["stampAudit"];
    EXPECT_EQ(audit["partial"], true);
    const std::string note = audit.value("note", "");
    EXPECT_NE(note.find("2 dropped waves"), std::string::npos) << note;
    EXPECT_NE(note.find("not audited"), std::string::npos) << note;
}
#endif

TEST(SystemWaveTraceReportTest, AForkedBodyRunOnTheCallerCountsAsHelp)
{
    SystemWaveTrace::FrameSet frames = ThreeFrames();
    for (SystemWaveTrace::Frame& frame : frames.Frames)
        frame.Systems[0].Worker = SystemWaveTrace::kCallerThread;
    const nlohmann::json report = BuildSystemWaveTraceReport(frames.Frames, Context());
    EXPECT_DOUBLE_EQ(report["summary"]["helpMs"]["median"].get<double>(), 0.02);
    EXPECT_DOUBLE_EQ(report["summary"]["inlineMs"]["median"].get<double>(), 0.05);
}

TEST(SystemWaveTraceReportTest, DescribesTheNewestFramesOneByOne)
{
    const SystemWaveTrace::FrameSet frames = ThreeFrames();
    const nlohmann::json detail = BuildSystemWaveTraceReport(frames.Frames, Context(1))["frames"];
    ASSERT_EQ(detail.size(), 1u);
    EXPECT_EQ(detail[0]["index"], 2);
    EXPECT_EQ(detail[0]["publishedDuringUpdate"], 7);
    const nlohmann::json& fork = detail[0]["waves"][0];
    EXPECT_DOUBLE_EQ(fork["beginMs"].get<double>(), 0.005);
    ASSERT_EQ(fork["systems"].size(), 2u);
    EXPECT_EQ(fork["systems"][1]["name"], "Slow");
    EXPECT_EQ(fork["systems"][1]["thread"], "Job Worker #1");
    EXPECT_DOUBLE_EQ(fork["systems"][1]["dispatchMs"].get<double>(), 0.006);
    const nlohmann::json& inlineSystem = detail[0]["waves"][1]["systems"][0];
    EXPECT_EQ(inlineSystem["thread"], "caller");
    EXPECT_FALSE(inlineSystem.contains("dispatchMs"));
}

TEST(SystemWaveTraceReportTest, NonConsecutiveFramesGiveNoPeriod)
{
    const SystemWaveTrace::FrameSet frames = MakeFrames({{0, 1 * kMs}, {5, 81 * kMs}});
    const nlohmann::json summary = BuildSystemWaveTraceReport(frames.Frames, Context())["summary"];
    EXPECT_TRUE(summary["framePeriodMs"].is_null());
    EXPECT_TRUE(summary["publishes"]["perFrame"].is_null());
    EXPECT_EQ(summary["frames"], 2);
}

TEST(SystemWaveTraceReportTest, AnEmptyTraceReportsNoDistributions)
{
    SystemWaveTraceContext context = Context();
    context.Enabled = false;
    context.FramesRecorded = 0;
    const nlohmann::json report = BuildSystemWaveTraceReport({}, context);
    EXPECT_EQ(report["enabled"], false);
    EXPECT_EQ(report["summary"]["frames"], 0);
    EXPECT_TRUE(report["summary"]["ecsMs"].is_null());
    EXPECT_TRUE(report["waves"].empty());
    EXPECT_TRUE(report["systems"].empty());
}

// The tool says that enabled: true clears the ring. The frames of a trace that is armed already
// must not survive it, and the next frame starts a fresh count.
TEST(SystemWaveTraceReportTest, ArmingAnArmedTraceClearsItsFrames)
{
    constexpr std::uint64_t kRecordedFrames = 3;
    SystemWaveTrace trace;
    trace.SetEnabled(true);
    for (std::uint64_t frame = 0; frame < kRecordedFrames; ++frame)
        trace.EndFrame(trace.BeginFrame(0, {}), 0);
    ASSERT_EQ(trace.GetFramesRecorded(), kRecordedFrames);

    const std::vector<std::string> names;
    const nlohmann::json report = RunSystemWaveTraceRequest(trace, nlohmann::json{{"enabled", true}}, names);

    EXPECT_EQ(report["enabled"], true);
    EXPECT_EQ(report["framesRecorded"], 0);
    EXPECT_EQ(report["summary"]["frames"], 0);
    trace.EndFrame(trace.BeginFrame(0, {}), 0);
    EXPECT_EQ(trace.GetFramesRecorded(), 1u);
}

// A step cap whose plan needs more than the ring's byte budget: the ring stays within the budget,
// a frame keeps what fits and counts the rest, and the reply says that the budget dropped them.
TEST(SystemWaveTraceReportTest, AStepCapPastTheRingBudgetKeepsTheBudgetAndTheReplySaysWhy)
{
    using GameEngine::ECS::SimulationClock;
    constexpr std::uint32_t kSteps = 4096;
    GameEngine::ECS::World world(nullptr);
    GameEngine::ECS::SystemManager manager;
    manager.AddSystem<StepSystem>();
    GameEngine::ECS::SystemExecutionPlan plan;
    plan.Waves.push_back({{0}, GameEngine::ECS::SystemCadence::Simulation});
    manager.SetExecutionPlan(std::move(plan));
    SimulationClock& clock = world.GetSimulationClock();
    ASSERT_TRUE(clock.SetMaxStepsPerFrame(kSteps));
    ASSERT_TRUE(clock.SetFixedDeltaSeconds(SimulationClock::kMaxFrameDeltaSeconds / kSteps));
    SystemWaveTrace& trace = manager.GetWaveTrace();
    trace.SetEnabled(true);

    std::uint64_t allocations = 0;
    GameEngine::Memory::Testing::ScopedAllocationRecord record;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::Process);
        manager.Update(world, static_cast<float>(SimulationClock::kMaxFrameDeltaSeconds));
        allocations = scope.Count();
    }
    ASSERT_EQ(clock.GetStepsThisFrame(), kSteps);

    // The ring's two sample blocks fit the budget together, and no allocation of the frame is larger.
    const SystemWaveTrace::FrameCapacity capacity = trace.GetFrameCapacity();
    const std::uint64_t waveBytes = SystemWaveTrace::kFrameCapacity * capacity.Waves * sizeof(SystemWaveTrace::WaveSample);
    const std::uint64_t systemBytes =
        SystemWaveTrace::kFrameCapacity * capacity.Systems * sizeof(SystemWaveTrace::SystemSample);
    EXPECT_LE(waveBytes + systemBytes, SystemWaveTrace::kRingByteBudget);
    ASSERT_LE(allocations, GameEngine::Memory::Testing::ScopedAllocationRecord::kCapacity);
    // The standard library adds a few bytes of alignment bookkeeping to a large block.
    constexpr std::uint64_t kBlockOverhead = 64;
    const auto isBlockOf = [](std::uint64_t bytes, std::uint64_t samples)
    { return bytes >= samples && bytes - samples <= kBlockOverhead; };
    bool sawWaves = false;
    bool sawSystems = false;
    for (std::uint32_t i = 0; i < record.RecordedCount(); ++i)
    {
        const std::size_t bytes = record.At(i).Bytes;
        EXPECT_LE(bytes, SystemWaveTrace::kRingByteBudget);
        sawWaves = sawWaves || isBlockOf(bytes, waveBytes);
        sawSystems = sawSystems || isBlockOf(bytes, systemBytes);
    }
    EXPECT_TRUE(sawWaves && sawSystems) << allocations << " allocations";

    // The frame keeps a wave and a system update for each step that fits, and counts the rest.
    SystemWaveTrace::FrameSet copied;
    trace.CopyFrames(copied, 1);
    ASSERT_EQ(copied.Frames.size(), 1u);
    const SystemWaveTrace::Frame& frame = copied.Frames[0];
    EXPECT_EQ(frame.Waves.size(), capacity.Waves);
    EXPECT_GT(frame.DroppedWaves, 0u);
    EXPECT_EQ(frame.Waves.size() + frame.DroppedWaves, kSteps);
    EXPECT_EQ(frame.Systems.size() + frame.DroppedSystems, kSteps);

    const std::vector<std::string> names = {"Step"};
    const nlohmann::json report = RunSystemWaveTraceRequest(trace, nlohmann::json::object(), names);
    EXPECT_EQ(report["summary"]["dropped"]["waves"], frame.DroppedWaves);
    ASSERT_TRUE(report.contains("ringBudget")) << report.dump();
    const nlohmann::json& budget = report["ringBudget"];
    EXPECT_EQ(budget["bytes"], SystemWaveTrace::kRingByteBudget);
    EXPECT_EQ(budget["wavesPerFrame"], capacity.Waves);
    EXPECT_EQ(budget["systemsPerFrame"], capacity.Systems);
    const std::string note = budget.value("note", "");
    EXPECT_NE(note.find("budget of 32 MiB"), std::string::npos) << note;
}
