// Measures the cost of drawing between steps (design "Draw between steps"): the frame path, StepPoseBlend and
// TransformHierarchyLate; TransformHierarchy, which places the moved rows before a frame's steps; each in a
// frame with steps and in a frame with none; and the step's end, the step driver's time between two steps of a
// frame, which holds the deferred commands and the step hooks. No device. Only a Release build gives numbers.
// Not a gate: run it by name with --gtest_also_run_disabled_tests; GE_RENDER_BENCH_JSON names an optional report.

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;
using Components::Parent;
using Components::Transform;

namespace
{

constexpr int kWarmFrames = 60;
constexpr int kMeasuredFrames = 300;
// 30 frames a second at 60 steps a second: two steps in each frame, so each frame has one step's end between
// its two steps.
constexpr float32 kFrameSeconds = 1.0f / 30.0f;
// 120 frames a second at 60 steps a second: one frame in two runs no step.
constexpr float32 kFrameWithoutStepSeconds = 1.0f / 120.0f;
constexpr size_t kChildrenPerMover = 3;
constexpr float64 kStepMeters = 0.038;

using Clock = std::chrono::steady_clock;

// The times of the step's edges, written by the marker systems on the step driver's thread or a worker.
struct StepMarks
{
    Clock::time_point FirstStepEnd;
    Clock::time_point SecondStepBegin;
    int StepInFrame = 0;
};

// A Simulation system at the start of each step: the begin of the frame's second step.
class StepBeginMarker : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit StepBeginMarker(StepMarks* marks) : m_Marks(marks) {}
    const char* GetName() const override { return "StepBeginMarker"; }
    void Update(ECS::World&, float32) override
    {
        if (++m_Marks->StepInFrame == 2)
            m_Marks->SecondStepBegin = Clock::now();
    }

private:
    StepMarks* m_Marks;
};

// A Simulation system at the end of each step: the end of the frame's first step.
class StepEndMarker : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit StepEndMarker(StepMarks* marks) : m_Marks(marks) {}
    const char* GetName() const override { return "StepEndMarker"; }
    void Update(ECS::World&, float32) override
    {
        if (m_Marks->StepInFrame == 1)
            m_Marks->FirstStepEnd = Clock::now();
    }

private:
    StepMarks* m_Marks;
};

// A Simulation system that moves each mover along +X at each step.
class StepMovers : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit StepMovers(const std::vector<ECS::EntityHandle>* movers) : m_Movers(movers) {}
    const char* GetName() const override { return "StepMovers"; }
    void Update(ECS::World& world, float32) override
    {
        for (const ECS::EntityHandle mover : *m_Movers)
            world.GetComponentForWrite<Transform>(mover)->Position.X += kStepMeters;
    }

private:
    const std::vector<ECS::EntityHandle>* m_Movers;
};

struct Spread
{
    double MeanUs = 0.0;
    double DeviationUs = 0.0;
};

Spread SpreadOf(const std::vector<double>& times)
{
    const double mean = std::accumulate(times.begin(), times.end(), 0.0) / static_cast<double>(times.size());
    double squares = 0.0;
    for (const double time : times)
        squares += (time - mean) * (time - mean);
    return {mean, std::sqrt(squares / static_cast<double>(times.size()))};
}

struct Row
{
    size_t Movers = 0;
    bool Children = false;
    bool DrawBetweenSteps = false;
};

// The times of one kind of frame: with steps or with none.
struct FrameTimes
{
    std::vector<double> FramePathUs;
    std::vector<double> HierarchyUs;
};

struct FrameSpread
{
    Spread FramePath;
    Spread Hierarchy;
};

struct RowResult
{
    FrameSpread StepFrames;
    FrameSpread NoStepFrames;
    Spread StepEnd;
};

// The milliseconds of the last update of the system registered as `name` (AddTransformHierarchyToSchedule).
double LastMilliseconds(const ECS::SystemManager& systems, std::string_view name)
{
    for (const auto& performance : systems.GetPerformanceData())
        if (performance.Name == name)
            return performance.LastTime;
    return 0.0;
}

void RecordFrame(const ECS::SystemManager& systems, FrameTimes& times)
{
    times.FramePathUs.push_back(1000.0 * (LastMilliseconds(systems, "StepPoseBlend") +
                                          LastMilliseconds(systems, "TransformHierarchyLate")));
    times.HierarchyUs.push_back(1000.0 * LastMilliseconds(systems, "TransformHierarchy"));
}

FrameSpread SpreadOf(const FrameTimes& times)
{
    return {SpreadOf(times.FramePathUs), SpreadOf(times.HierarchyUs)};
}

RowResult RunRow(const Row& row)
{
    JobSystem::WorkStealingThreadPool pool(std::max(2u, std::thread::hardware_concurrency()) - 1u);
    ECS::World world(&pool);
    ECS::SystemManager systems(&pool);
    StepMarks marks;
    std::vector<ECS::EntityHandle> movers;
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    builder.Add<StepBeginMarker>("StepBeginMarker", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &marks);
    builder.Add<StepMovers>("StepMovers", ECS::SystemPhase::Early, 0, {"StepBeginMarker"}, &movers);
    builder.Add<StepEndMarker>("StepEndMarker", ECS::SystemPhase::Early, 0, {"StepMovers"}, &marks);
    builder.BuildAndRegisterWithWaves(systems);
    systems.SetPerformanceTracking(true);

    for (size_t index = 0; index < row.Movers; ++index)
    {
        ECS::Entity mover = world.Create();
        Transform transform;
        transform.Position.Z = static_cast<float64>(index);
        mover.Set(transform);
        movers.push_back(mover.GetHandle());
        for (size_t child = 0; row.Children && child < kChildrenPerMover; ++child)
        {
            ECS::Entity attached = world.Create();
            Transform offset;
            offset.Position.Y = static_cast<float64>(child + 1);
            attached.Set(offset);
            attached.Set(Parent{mover.GetHandle()});
        }
    }
    world.ProcessCommands();
    world.GetSimulationClock().SetDrawBetweenSteps(row.DrawBetweenSteps);

    FrameTimes stepFrames;
    std::vector<double> stepEndUs;
    for (int frame = 0; frame < kWarmFrames + kMeasuredFrames; ++frame)
    {
        marks.StepInFrame = 0;
        systems.Update(world, kFrameSeconds);
        if (frame < kWarmFrames || marks.StepInFrame != 2)
            continue;
        RecordFrame(systems, stepFrames);
        stepEndUs.push_back(std::chrono::duration<double, std::micro>(marks.SecondStepBegin - marks.FirstStepEnd).count());
    }
    EXPECT_GE(stepEndUs.size(), static_cast<size_t>(kMeasuredFrames * 9 / 10)) << "too few frames ran two steps";

    FrameTimes noStepFrames;
    for (int frame = 0; frame < kWarmFrames + 2 * kMeasuredFrames; ++frame)
    {
        systems.Update(world, kFrameWithoutStepSeconds);
        if (frame >= kWarmFrames && world.GetSimulationClock().GetStepsThisFrame() == 0)
            RecordFrame(systems, noStepFrames);
    }
    EXPECT_GE(noStepFrames.FramePathUs.size(), static_cast<size_t>(kMeasuredFrames * 9 / 10))
        << "too few frames ran no step";
    return {SpreadOf(stepFrames), SpreadOf(noStepFrames), SpreadOf(stepEndUs)};
}

nlohmann::json ToJson(const Spread& spread)
{
    return {{"meanUs", spread.MeanUs}, {"deviationUs", spread.DeviationUs}};
}

nlohmann::json ToJson(const FrameSpread& frames)
{
    return {{"framePath", ToJson(frames.FramePath)}, {"hierarchy", ToJson(frames.Hierarchy)}};
}

} // namespace

// Manual measurement only; run it by name with --gtest_also_run_disabled_tests. Each row prints the mean and
// the standard deviation of the frame path and of TransformHierarchy in frames with steps and in frames with
// none, and of the step's end, over at least kMeasuredFrames frames after kWarmFrames frames.
TEST(StepPoseMicrobenchmark, DISABLED_FramePathAndStepEndMicrosecondsPerFrame)
{
    nlohmann::json report = nlohmann::json::array();
    for (const size_t movers : {size_t{0}, size_t{10000}})
        for (const bool children : {false, true})
            for (const bool drawBetweenSteps : {false, true})
            {
                const RowResult result = RunRow({movers, children, drawBetweenSteps});
                const char* shape = children ? "parent+3" : "flat";
                const char* dial = drawBetweenSteps ? "on" : "off";
                for (const bool steps : {true, false})
                {
                    const FrameSpread& frames = steps ? result.StepFrames : result.NoStepFrames;
                    std::printf("movers=%zu shape=%s dial=%s frame=%s frame_path_us mean=%.2f sd=%.2f "
                                "hierarchy_us mean=%.2f sd=%.2f\n",
                                movers, shape, dial, steps ? "steps" : "none", frames.FramePath.MeanUs,
                                frames.FramePath.DeviationUs, frames.Hierarchy.MeanUs, frames.Hierarchy.DeviationUs);
                }
                std::printf("movers=%zu shape=%s dial=%s step_end_us mean=%.2f sd=%.2f\n", movers, shape, dial,
                            result.StepEnd.MeanUs, result.StepEnd.DeviationUs);
                report.push_back({{"movers", movers},
                                  {"shape", shape},
                                  {"drawBetweenSteps", drawBetweenSteps},
                                  {"stepFrames", ToJson(result.StepFrames)},
                                  {"noStepFrames", ToJson(result.NoStepFrames)},
                                  {"stepEnd", ToJson(result.StepEnd)}});
            }
    const char* output = std::getenv("GE_RENDER_BENCH_JSON");
    if (!output || !*output)
        return;
    std::ofstream file(output);
    ASSERT_TRUE(file.is_open()) << output;
    file << report.dump(2) << '\n';
    ASSERT_TRUE(file.good()) << output;
}
