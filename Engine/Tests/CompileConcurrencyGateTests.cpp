// CompileConcurrencyGate: at most `cap` tasks run at once, every submitted task drains (Normal
// before Background, a waiting shader compile before a waiting pipeline build up to a bound), no
// work runs inline on the submitter, a throwing dispatch leaks or strands nothing, Close destroys
// the queued work unrun, and a warm burst allocates nothing in the gate.

#include "Engine/Rendering/CompileConcurrencyGate.h"

#include "JobSystem/TaskTypes.h"
#include "Memory/AllocationCountScope.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using GameEngine::Engine::Renderer::CompileConcurrencyGate;
using GameEngine::Engine::Renderer::CompileGateWork;
using GameEngine::Engine::Renderer::ComputeShaderCompileConcurrencyCap;
using JobSystem::JobPriority;

namespace
{
// A shared_ptr whose deleter bumps `counter` once, mirroring the production
// prewarm-counter guard: captured into a submitted closure, it fires exactly
// once when the last copy of that closure is destroyed — run, gate-dropped, or
// pool-dropped. Asserting `counter == submitted` proves no accounting leak.
std::shared_ptr<void> MakeDestroyGuard(std::atomic<int>& counter)
{
    return std::shared_ptr<void>(nullptr, [&counter](void*) { counter.fetch_add(1); });
}

// Real worker pool with more workers than any gate cap under test, so the gate
// (not the pool) is the binding constraint. Pump-spawned tasks re-enter Dispatch
// and drain like any other.
class PoolExecutor
{
  public:
    explicit PoolExecutor(int workerCount)
    {
        for (int i = 0; i < workerCount; ++i)
            m_Workers.emplace_back([this] { WorkerLoop(); });
    }

    ~PoolExecutor()
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_Stop = true;
        }
        m_Cv.notify_all();
        for (auto& t : m_Workers)
            if (t.joinable())
                t.join();
    }

    void Dispatch(std::function<void()> work, JobPriority)
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_Queue.push_back(std::move(work));
        }
        m_Cv.notify_one();
    }

    bool WaitForCompleted(int expected, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_DoneCv.wait_until(lock, deadline,
                                   [this, expected] { return m_Completed >= expected; });
    }

  private:
    void WorkerLoop()
    {
        for (;;)
        {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(m_Mutex);
                m_Cv.wait(lock, [this] { return m_Stop || !m_Queue.empty(); });
                if (m_Stop && m_Queue.empty())
                    return;
                job = std::move(m_Queue.front());
                m_Queue.pop_front();
            }
            job();
            {
                std::lock_guard<std::mutex> lock(m_Mutex);
                ++m_Completed;
            }
            m_DoneCv.notify_all();
        }
    }

    std::mutex m_Mutex;
    std::condition_variable m_Cv;
    std::condition_variable m_DoneCv;
    std::deque<std::function<void()>> m_Queue;
    std::vector<std::thread> m_Workers;
    int m_Completed = 0;
    bool m_Stop = false;
};

// Single-threaded, deterministic executor: Dispatch enqueues, RunAll runs FIFO
// on the test thread. Running a task may enqueue more (via the gate's pump), so
// RunAll keeps going until the queue is empty. Optionally throws on the Nth
// Dispatch to model an allocation failure at a chosen point.
class ManualExecutor
{
  public:
    void ThrowOnDispatch(int nthCall) { m_ThrowOnCall = nthCall; }

    void Dispatch(std::function<void()> work, JobPriority)
    {
        if (++m_DispatchCalls == m_ThrowOnCall)
            throw std::runtime_error("dispatch failed");
        m_Queue.push_back(std::move(work));
    }

    void RunAll()
    {
        while (!m_Queue.empty())
        {
            auto job = std::move(m_Queue.front());
            m_Queue.pop_front();
            job();
        }
    }

  private:
    std::deque<std::function<void()>> m_Queue;
    int m_DispatchCalls = 0;
    int m_ThrowOnCall = -1;
};

constexpr auto kDrainTimeout = std::chrono::seconds(60);

// A task's kind and submit index, logged when the task runs. With ManualExecutor the run order is
// the admission order.
struct RunRecord
{
    CompileGateWork Kind;
    int Index;
};

// Submits a Normal task of `kind` that logs {kind, index} when it runs.
void SubmitLogged(CompileConcurrencyGate& gate, std::vector<RunRecord>& log, CompileGateWork kind, int index)
{
    gate.Submit([&log, kind, index]() { log.push_back({kind, index}); }, JobPriority::Normal, kind);
}

// The 1-based admission slots of the logged tasks of `kind`, in order.
std::vector<size_t> SlotsOf(const std::vector<RunRecord>& log, CompileGateWork kind)
{
    std::vector<size_t> slots;
    for (size_t position = 0; position < log.size(); ++position)
        if (log[position].Kind == kind)
            slots.push_back(position + 1);
    return slots;
}

// Submits every task of `tasks`: every third on the Background lane, every second as a pipeline build.
void SubmitMixedBurst(CompileConcurrencyGate& gate, std::vector<std::function<void()>>& tasks)
{
    for (size_t i = 0; i < tasks.size(); ++i)
        gate.Submit(std::move(tasks[i]), i % 3 == 0 ? JobPriority::Background : JobPriority::Normal,
                    i % 2 == 0 ? CompileGateWork::PipelineBuild : CompileGateWork::ShaderCompile);
}

// The submit indices of the logged tasks of `kind`, in run order.
std::vector<int> IndicesOf(const std::vector<RunRecord>& log, CompileGateWork kind)
{
    std::vector<int> indices;
    for (const RunRecord& record : log)
        if (record.Kind == kind)
            indices.push_back(record.Index);
    return indices;
}
} // namespace

TEST(CompileConcurrencyGate, DispatchIsNeverInline)
{
    PoolExecutor executor(4);
    CompileConcurrencyGate gate(1, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    const std::thread::id submittingThread = std::this_thread::get_id();
    std::atomic<bool> ranInline{false};

    gate.Submit(
        [&]()
        {
            if (std::this_thread::get_id() == submittingThread)
                ranInline.store(true);
        },
        JobPriority::Normal, CompileGateWork::ShaderCompile);

    ASSERT_TRUE(executor.WaitForCompleted(1, kDrainTimeout));
    EXPECT_FALSE(ranInline.load()) << "work must never run on the submitting thread";
}

// A dispatch that throws while PUMPING (not on the initial admit) must drop the
// promoted job — its closure destroyed (guard fires, no counter leak) — release
// the slot, and continue draining the rest. cap=1 is the sharp case.
TEST(CompileConcurrencyGate, ThrowingPumpDropsJobWithoutLeakOrStrand)
{
    ManualExecutor executor;
    executor.ThrowOnDispatch(2); // admit succeeds; the first pump dispatch throws
    CompileConcurrencyGate gate(1, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::atomic<int> destroyed{0};
    std::atomic<int> ran{0};
    for (int i = 0; i < 3; ++i)
        gate.Submit([&ran, guard = MakeDestroyGuard(destroyed)]() { ran.fetch_add(1); },
                    JobPriority::Normal, CompileGateWork::ShaderCompile);

    executor.RunAll();

    EXPECT_EQ(destroyed.load(), 3) << "every closure must be destroyed exactly once (no leak)";
    EXPECT_EQ(ran.load(), 2) << "one job was dropped by the throwing pump dispatch";
    EXPECT_EQ(gate.Running(), 0u) << "the dropped job's slot must be released";
    EXPECT_EQ(gate.PendingCount(), 0u) << "no job left stranded";
}

// R1-F2: a job pushed to a lane in the window between Submit's unlock and its
// dispatch throwing must not be stranded. Reproduced deterministically by having
// the throwing dispatch re-enter Submit (simulating a concurrent submitter) just
// before it throws; the admit-failure path must pump that stranded job.
TEST(CompileConcurrencyGate, AdmitFailurePumpsConcurrentlyStrandedJob)
{
    struct RaceExecutor
    {
        CompileConcurrencyGate* Gate = nullptr;
        std::function<void()> ExtraJob;
        bool Fired = false;
        std::deque<std::function<void()>> Queue;

        void Dispatch(std::function<void()> work, JobPriority)
        {
            if (!Fired)
            {
                Fired = true;
                // Land a second submit in the unlock->throw window: cap is full,
                // so it goes to a pending lane, then this admit dispatch throws.
                Gate->Submit(std::move(ExtraJob), JobPriority::Normal, CompileGateWork::ShaderCompile);
                throw std::runtime_error("dispatch failed mid-window");
            }
            Queue.push_back(std::move(work));
        }
        void RunAll()
        {
            while (!Queue.empty())
            {
                auto job = std::move(Queue.front());
                Queue.pop_front();
                job();
            }
        }
    } executor;

    CompileConcurrencyGate gate(1, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });
    executor.Gate = &gate;

    std::atomic<int> destroyed{0};
    std::atomic<int> ran{0};
    executor.ExtraJob = [&ran, guard = MakeDestroyGuard(destroyed)]() { ran.fetch_add(1); };

    bool threw = false;
    try
    {
        gate.Submit([&ran, guard = MakeDestroyGuard(destroyed)]() { ran.fetch_add(1); },
                    JobPriority::Normal, CompileGateWork::ShaderCompile);
    }
    catch (const std::exception&)
    {
        threw = true; // the allocation-failure exception propagates to the submitter
    }
    ASSERT_TRUE(threw);

    executor.RunAll();

    EXPECT_EQ(gate.PendingCount(), 0u) << "the concurrently stranded job was not pumped";
    EXPECT_EQ(gate.Running(), 0u);
    EXPECT_EQ(ran.load(), 1) << "the stranded job ran; the throwing one did not";
    EXPECT_EQ(destroyed.load(), 2) << "both closures destroyed (no leak)";
}

// Destroying the gate while jobs are still pending (executor paused, never runs
// them) must not crash or hang. Held wrappers capture the gate but are never
// invoked, so they touch no freed state.
TEST(CompileConcurrencyGate, DestroyWithPendingDoesNotCrash)
{
    struct PausedExecutor
    {
        std::vector<std::function<void()>> Held;
        void Dispatch(std::function<void()> work, JobPriority) { Held.push_back(std::move(work)); }
    };

    std::atomic<int> destroyed{0};
    {
        PausedExecutor executor;
        {
            CompileConcurrencyGate gate(
                2, [&executor](std::function<void()> work, JobPriority priority)
                { executor.Dispatch(std::move(work), priority); });

            for (int i = 0; i < 10; ++i)
                gate.Submit([guard = MakeDestroyGuard(destroyed)]() {}, JobPriority::Normal, CompileGateWork::ShaderCompile);

            EXPECT_EQ(gate.Running(), 2u);
            EXPECT_EQ(gate.PendingCount(), 8u);
        } // gate destroyed here with 8 pending closures -> 8 guards fire.
    } // executor destroyed -> 2 held (un-invoked) wrappers destroyed -> 2 guards fire.

    EXPECT_EQ(destroyed.load(), 10) << "every closure destroyed exactly once, none leaked/crashed";
}

// Shutdown: Close destroys every queued task unrun (its guard fires), so a drain
// waits only for the running ones. cap 2, 10 submitted: 2 running, 8 canceled.
TEST(CompileConcurrencyGate, CloseCancelsQueuedTasksUnrun)
{
    ManualExecutor executor;
    CompileConcurrencyGate gate(2, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::atomic<int> destroyed{0};
    std::atomic<int> ran{0};
    for (int i = 0; i < 10; ++i)
        gate.Submit([&ran, guard = MakeDestroyGuard(destroyed)]() { ran.fetch_add(1); },
                    i % 2 == 0 ? JobPriority::Normal : JobPriority::Background, CompileGateWork::ShaderCompile);

    EXPECT_EQ(gate.Close(), 8u);
    EXPECT_EQ(destroyed.load(), 8) << "every queued closure is destroyed by Close";
    EXPECT_EQ(ran.load(), 0) << "no queued task runs";
    EXPECT_EQ(gate.PendingCount(), 0u);
    EXPECT_EQ(gate.Running(), 2u) << "the admitted tasks are still running";
}

// A Submit after Close destroys its work unrun and dispatches nothing.
TEST(CompileConcurrencyGate, SubmitAfterCloseDestroysWorkUnrun)
{
    ManualExecutor executor;
    CompileConcurrencyGate gate(2, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });
    EXPECT_EQ(gate.Close(), 0u);

    std::atomic<int> destroyed{0};
    std::atomic<int> ran{0};
    gate.Submit([&ran, guard = MakeDestroyGuard(destroyed)]() { ran.fetch_add(1); }, JobPriority::Background, CompileGateWork::ShaderCompile);
    executor.RunAll();

    EXPECT_EQ(destroyed.load(), 1) << "the refused closure is destroyed once";
    EXPECT_EQ(ran.load(), 0) << "a task submitted after Close never runs";
    EXPECT_EQ(gate.Running(), 0u);
    EXPECT_EQ(gate.PendingCount(), 0u);
}

// The tasks running at Close finish exactly once and promote nothing.
TEST(CompileConcurrencyGate, RunningTasksFinishOnceAfterClose)
{
    ManualExecutor executor;
    CompileConcurrencyGate gate(2, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::atomic<int> destroyed{0};
    std::atomic<int> ran{0};
    for (int i = 0; i < 10; ++i)
        gate.Submit([&ran, guard = MakeDestroyGuard(destroyed)]() { ran.fetch_add(1); }, JobPriority::Normal, CompileGateWork::ShaderCompile);

    gate.Close();
    executor.RunAll();

    EXPECT_EQ(ran.load(), 2) << "only the two admitted tasks run";
    EXPECT_EQ(destroyed.load(), 10) << "every closure destroyed exactly once";
    EXPECT_EQ(gate.Running(), 0u) << "the running tasks release their slots";
    EXPECT_EQ(gate.PendingCount(), 0u);
}

// The gate admits in the pool's order: Normal before Background, each on its own lane. A slot given to
// Background work while Normal work waits can sit behind a Normal flood in the pool and admit nothing.
TEST(CompileConcurrencyGate, NormalLaneDrainsBeforeBackground)
{
    ManualExecutor executor;
    std::vector<JobPriority> lanes;
    CompileConcurrencyGate gate(1, [&executor, &lanes](std::function<void()> work, JobPriority priority)
                                {
                                    lanes.push_back(priority);
                                    executor.Dispatch(std::move(work), priority);
                                });

    std::vector<std::string> order;
    gate.Submit([&order]() { order.push_back("A_normal"); }, JobPriority::Normal, CompileGateWork::ShaderCompile);         // admitted
    gate.Submit([&order]() { order.push_back("X_background"); }, JobPriority::Background, CompileGateWork::ShaderCompile); // pending
    gate.Submit([&order]() { order.push_back("B_normal"); }, JobPriority::Normal, CompileGateWork::ShaderCompile);         // pending
    gate.Submit([&order]() { order.push_back("C_normal"); }, JobPriority::Normal, CompileGateWork::ShaderCompile);         // pending

    executor.RunAll();

    ASSERT_EQ(order.size(), 4u);
    EXPECT_EQ(order[0], "A_normal"); // already running when the rest queued
    EXPECT_EQ(order[1], "B_normal"); // the Normal backlog goes first, as in the pool
    EXPECT_EQ(order[2], "C_normal");
    EXPECT_EQ(order[3], "X_background");
    const std::vector<JobPriority> expectedLanes{JobPriority::Normal, JobPriority::Normal, JobPriority::Normal,
                                                 JobPriority::Background};
    EXPECT_EQ(lanes, expectedLanes);
    EXPECT_EQ(gate.Running(), 0u);
    EXPECT_EQ(gate.PendingCount(), 0u);
}

// Awaited work goes to the executor at once on the Awaited lane, while every
// slot is taken and work waits in the other lanes, and it takes no slot.
TEST(CompileConcurrencyGate, AwaitedWorkIsAdmittedAtOnce)
{
    ManualExecutor executor;
    std::vector<JobPriority> dispatched;
    CompileConcurrencyGate gate(1,
                                [&executor, &dispatched](std::function<void()> work, JobPriority priority)
                                {
                                    dispatched.push_back(priority);
                                    executor.Dispatch(std::move(work), priority);
                                });

    std::vector<std::string> order;
    gate.Submit([&order]() { order.push_back("A_normal"); }, JobPriority::Normal, CompileGateWork::ShaderCompile);         // admitted
    gate.Submit([&order]() { order.push_back("X_background"); }, JobPriority::Background, CompileGateWork::ShaderCompile); // pending
    gate.Submit([&order]() { order.push_back("W_awaited"); }, JobPriority::Awaited, CompileGateWork::PipelineBuild);       // dispatched
    ASSERT_EQ(dispatched.size(), 2u);
    EXPECT_EQ(dispatched[1], JobPriority::Awaited);
    EXPECT_EQ(gate.PendingCount(), 1u);
    EXPECT_EQ(gate.Running(), 1u);

    executor.RunAll();

    EXPECT_EQ(order, (std::vector<std::string>{"A_normal", "W_awaited", "X_background"}));
    EXPECT_EQ(gate.Running(), 0u);
    EXPECT_EQ(gate.HighWater(), 1u);
}

// The cold start of an exported game: pipeline builds of about 2 s each fill the six slots, 23 more
// wait, then 35 variant compiles queue. Each compile is cheap and comes before the build of its own
// pipeline, so the first freed slot goes to a compile, not to the build backlog.
TEST(CompileConcurrencyGate, AWaitingShaderCompileTakesTheFirstFreedSlot)
{
    constexpr uint32_t kCap = 6;
    constexpr int kBuilds = 29;
    constexpr int kCompiles = 35;
    ManualExecutor executor;
    CompileConcurrencyGate gate(kCap, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::vector<RunRecord> log;
    for (int i = 0; i < kBuilds; ++i)
        SubmitLogged(gate, log, CompileGateWork::PipelineBuild, i);
    for (int i = 0; i < kCompiles; ++i)
        SubmitLogged(gate, log, CompileGateWork::ShaderCompile, i);
    executor.RunAll();

    const std::vector<size_t> compileSlots = SlotsOf(log, CompileGateWork::ShaderCompile);
    const std::vector<size_t> buildSlots = SlotsOf(log, CompileGateWork::PipelineBuild);
    ASSERT_EQ(compileSlots.size(), static_cast<size_t>(kCompiles));
    ASSERT_EQ(buildSlots.size(), static_cast<size_t>(kBuilds));
    RecordProperty("FirstCompileSlot", static_cast<int>(compileSlots.front()));
    RecordProperty("LastCompileSlot", static_cast<int>(compileSlots.back()));
    RecordProperty("LastBuildSlot", static_cast<int>(buildSlots.back()));
    EXPECT_EQ(compileSlots.front(), kCap + 1) << "the first freed slot goes to a waiting compile";
    // One build goes after each kMaxBuildPassOvers compiles while builds wait.
    EXPECT_EQ(compileSlots.back(), kCap + kCompiles + (kCompiles - 1) / CompileConcurrencyGate::kMaxBuildPassOvers);
    EXPECT_EQ(gate.HighWater(), kCap);
    EXPECT_EQ(gate.Running(), 0u);
    EXPECT_EQ(gate.PendingCount(), 0u);
}

// A steady stream of compiles does not starve a waiting build: it goes after kMaxBuildPassOvers compiles.
TEST(CompileConcurrencyGate, AWaitingPipelineBuildIsPassedOverAtMostTheLimit)
{
    constexpr int kCompiles = static_cast<int>(CompileConcurrencyGate::kMaxBuildPassOvers) + 3;
    ManualExecutor executor;
    CompileConcurrencyGate gate(1, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::vector<RunRecord> log;
    SubmitLogged(gate, log, CompileGateWork::ShaderCompile, 0); // admitted
    SubmitLogged(gate, log, CompileGateWork::PipelineBuild, 0); // waits
    for (int i = 1; i < kCompiles; ++i)
        SubmitLogged(gate, log, CompileGateWork::ShaderCompile, i);
    executor.RunAll();

    const std::vector<size_t> buildSlots = SlotsOf(log, CompileGateWork::PipelineBuild);
    ASSERT_EQ(buildSlots.size(), 1u);
    EXPECT_EQ(buildSlots.front(), 2u + CompileConcurrencyGate::kMaxBuildPassOvers)
        << "the build goes right after the running compile and kMaxBuildPassOvers waiting compiles";
    EXPECT_EQ(log.size(), static_cast<size_t>(kCompiles) + 1u);
}

// A waiting Normal pipeline build goes before Background work that waits longer, so the project
// warm-up does not take the slot of a build that a frame waits for.
TEST(CompileConcurrencyGate, AWaitingPipelineBuildGoesBeforeBackgroundWork)
{
    ManualExecutor executor;
    CompileConcurrencyGate gate(1, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::vector<std::string> order;
    gate.Submit([&order]() { order.push_back("compile"); }, JobPriority::Normal, CompileGateWork::ShaderCompile);       // admitted
    gate.Submit([&order]() { order.push_back("background"); }, JobPriority::Background, CompileGateWork::ShaderCompile); // waits
    gate.Submit([&order]() { order.push_back("build"); }, JobPriority::Normal, CompileGateWork::PipelineBuild);         // waits
    executor.RunAll();

    EXPECT_EQ(order, (std::vector<std::string>{"compile", "build", "background"}));
    EXPECT_EQ(gate.PendingCount(), 0u);
}

// Background work leaves one slot free, so Normal work that comes while it runs starts at once. A gate of one slot
// still runs Background work.
TEST(CompileConcurrencyGate, NormalWorkThatComesLaterStartsWhileBackgroundWorkRuns)
{
    ManualExecutor executor;
    std::vector<JobPriority> admitted;
    const auto dispatch = [&executor, &admitted](std::function<void()> work, JobPriority priority)
    {
        admitted.push_back(priority);
        executor.Dispatch(std::move(work), priority);
    };
    CompileConcurrencyGate gate(2, dispatch);
    int ran = 0;
    const auto count = [&ran]() { ++ran; };
    gate.Submit(count, JobPriority::Background, CompileGateWork::PipelineBuild);
    gate.Submit(count, JobPriority::Background, CompileGateWork::PipelineBuild);
    gate.Submit(count, JobPriority::Normal, CompileGateWork::ShaderCompile);
    EXPECT_EQ(admitted, (std::vector{JobPriority::Background, JobPriority::Normal}))
        << "Background work holds each slot, and the load's own work waits for it";
    executor.RunAll();
    EXPECT_EQ(ran, 3) << "the Background work that waited is lost";
    EXPECT_EQ(gate.PendingCount(), 0u);
    EXPECT_EQ(gate.Running(), 0u);

    CompileConcurrencyGate oneSlot(1, dispatch);
    oneSlot.Submit(count, JobPriority::Background, CompileGateWork::PipelineBuild);
    EXPECT_EQ(oneSlot.Running(), 1u) << "a gate of one slot runs no Background work";
    executor.RunAll();
}

// Inside each kind the gate admits in submit order.
TEST(CompileConcurrencyGate, EachKindIsAdmittedInSubmitOrder)
{
    ManualExecutor executor;
    CompileConcurrencyGate gate(1, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::vector<RunRecord> log;
    SubmitLogged(gate, log, CompileGateWork::ShaderCompile, 0); // admitted
    SubmitLogged(gate, log, CompileGateWork::PipelineBuild, 0);
    SubmitLogged(gate, log, CompileGateWork::ShaderCompile, 1);
    SubmitLogged(gate, log, CompileGateWork::PipelineBuild, 1);
    SubmitLogged(gate, log, CompileGateWork::ShaderCompile, 2);
    SubmitLogged(gate, log, CompileGateWork::ShaderCompile, 3);
    SubmitLogged(gate, log, CompileGateWork::PipelineBuild, 2);
    executor.RunAll();

    EXPECT_EQ(IndicesOf(log, CompileGateWork::ShaderCompile), (std::vector<int>{0, 1, 2, 3}));
    EXPECT_EQ(IndicesOf(log, CompileGateWork::PipelineBuild), (std::vector<int>{0, 1, 2}));
}

// The gate keeps its queue and slot storage: after a warm burst, a burst of the same size over
// every lane and kind allocates nothing in the gate.
TEST(CompileConcurrencyGate, AWarmBurstAllocatesNothing)
{
    constexpr uint32_t kCap = 2;
    constexpr size_t kBurst = 48;
    // FIFO on the test thread, in storage reserved up front.
    struct ReservedExecutor
    {
        std::vector<std::function<void()>> Queue;
        size_t Head = 0;

        void RunAll()
        {
            while (Head < Queue.size())
            {
                std::function<void()> job = std::move(Queue[Head]);
                ++Head;
                job();
            }
            Queue.clear();
            Head = 0;
        }
    } executor;
    executor.Queue.reserve(kBurst + kCap);
    CompileConcurrencyGate gate(kCap, [&executor](std::function<void()> work, JobPriority)
                                { executor.Queue.push_back(std::move(work)); });

    int ran = 0;
    std::vector<std::function<void()>> warm;
    std::vector<std::function<void()>> measured;
    for (size_t i = 0; i < kBurst; ++i)
    {
        warm.emplace_back([&ran]() { ++ran; });
        measured.emplace_back([&ran]() { ++ran; });
    }

    SubmitMixedBurst(gate, warm);
    executor.RunAll();
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        SubmitMixedBurst(gate, measured);
        executor.RunAll();
        EXPECT_EQ(scope.Count(), 0u) << "the gate allocated in a warm burst";
    }
    EXPECT_EQ(ran, static_cast<int>(2 * kBurst));
    EXPECT_EQ(gate.Running(), 0u);
    EXPECT_EQ(gate.PendingCount(), 0u);
}

// The real main-thread + BeginFrame shape: many concurrent submitters, mixed
// lanes and kinds. Concurrency must never exceed cap and everything must drain, the
// Background lane and the passed-over pipeline builds included.
TEST(CompileConcurrencyGate, ConcurrentMultiSubmitterStress)
{
    constexpr uint32_t kCap = 6;
    constexpr int kThreads = 8;
    constexpr int kPerThread = 500;
    constexpr int kTotal = kThreads * kPerThread;

    PoolExecutor executor(16);
    CompileConcurrencyGate gate(kCap, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });

    std::atomic<int> concurrent{0};
    std::atomic<int> observedPeak{0};
    std::atomic<int> completed{0};

    std::vector<std::thread> submitters;
    for (int t = 0; t < kThreads; ++t)
    {
        submitters.emplace_back(
            [&]()
            {
                for (int j = 0; j < kPerThread; ++j)
                {
                    const JobPriority prio =
                        (j % 3 == 0) ? JobPriority::Background : JobPriority::Normal;
                    const CompileGateWork kind =
                        (j % 3 == 2) ? CompileGateWork::PipelineBuild : CompileGateWork::ShaderCompile;
                    gate.Submit(
                        [&concurrent, &observedPeak, &completed]()
                        {
                            const int now = concurrent.fetch_add(1, std::memory_order_acq_rel) + 1;
                            int peak = observedPeak.load(std::memory_order_relaxed);
                            while (now > peak
                                   && !observedPeak.compare_exchange_weak(
                                       peak, now, std::memory_order_relaxed))
                            {
                            }
                            std::this_thread::sleep_for(std::chrono::microseconds(20));
                            concurrent.fetch_sub(1, std::memory_order_acq_rel);
                            completed.fetch_add(1, std::memory_order_acq_rel);
                        },
                        prio, kind);
                }
            });
    }
    for (auto& s : submitters)
        s.join();

    ASSERT_TRUE(executor.WaitForCompleted(kTotal, kDrainTimeout)) << "gate lost work";
    EXPECT_EQ(completed.load(), kTotal) << "every submitted task must run exactly once";
    EXPECT_LE(observedPeak.load(), static_cast<int>(kCap)) << "concurrency exceeded cap";
    EXPECT_LE(gate.HighWater(), kCap) << "gate's own high-water exceeded cap";
    EXPECT_EQ(gate.Running(), 0u) << "gate leaked a running slot";
    EXPECT_EQ(gate.PendingCount(), 0u) << "gate leaked a pending job";
}

// The cap leaves two pool workers to the frame's own jobs: over an 8-worker pool the gate
// admits at most 6 compiles at once, whatever the core count or the env override.
TEST(CompileConcurrencyGate, CapOverAnEightWorkerPoolAdmitsAtMostSix)
{
    constexpr size_t kPoolWorkers = 8;
    constexpr uint32_t kFrameWorkers = 2;
    constexpr int kSubmitted = 16;
    const uint32_t cap = ComputeShaderCompileConcurrencyCap(kPoolWorkers);
    ManualExecutor executor;
    CompileConcurrencyGate gate(cap, [&executor](std::function<void()> work, JobPriority priority)
                                { executor.Dispatch(std::move(work), priority); });
    for (int i = 0; i < kSubmitted; ++i)
        gate.Submit([] {}, JobPriority::Background, CompileGateWork::ShaderCompile);
    EXPECT_GE(gate.HighWater(), 1u);
    EXPECT_LE(gate.HighWater(), kPoolWorkers - kFrameWorkers) << "the gate admitted compiles into the frame's workers";
    executor.RunAll();
    EXPECT_EQ(gate.Running(), 0u);
    EXPECT_EQ(gate.PendingCount(), 0u);
    EXPECT_EQ(ComputeShaderCompileConcurrencyCap(2), 1u) << "a pool of two workers still admits one compile";
}

TEST(CompileConcurrencyGate, ComputedCapIsSane)
{
    const uint32_t cap = ComputeShaderCompileConcurrencyCap(0);
    EXPECT_GE(cap, 2u) << "cap must leave at least a minimum of parallelism";
    if (std::getenv("GE_SHADER_COMPILE_CAP") == nullptr)
    {
        EXPECT_LE(cap, std::max(2u, std::thread::hardware_concurrency()))
            << "derived cap must not exceed the logical core count";
    }
}
