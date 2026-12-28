#pragma once

#include "ECS/ECS.h"
#include "ECS/World.h"
#include "ECS/Query.h"
#include "ECS/Components.h"
#include "ECS/SimulationClock.h"
#include "ECS/RateSchedule.h"
#include "ECS/SystemWaveTrace.h"
#include "Logger/Logger.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/ProcessLifetimeName.h"
#include "Memory/ScratchScope.h"
#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <span>
#include <vector>
#include <memory>
#include <chrono>

namespace GameEngine {
namespace ECS {

// Where a system runs. EditAndPlay: always. PlayOnly: only while its SystemManager runs Play-only
// systems. The editor turns them off outside Play; every other host leaves them on.
enum class SystemRunsIn : uint8 {
    EditAndPlay,
    PlayOnly,
};

// Where a system type declares it runs with `static constexpr SystemRunsIn RunsIn`;
// EditAndPlay when it declares none.
template <typename T>
constexpr SystemRunsIn RunsInOf() {
    if constexpr (requires { { T::RunsIn } -> std::convertible_to<SystemRunsIn>; })
        return T::RunsIn;
    else
        return SystemRunsIn::EditAndPlay;
}

// Base system interface
class ISystem {
public:
    virtual ~ISystem() = default;
    virtual void Update(World& world, float32 deltaTime) = 0;
    virtual const char* GetName() const = 0;
    virtual bool IsEnabled() const { return Enabled; }
    virtual void SetEnabled(bool enable) { Enabled = enable; }
    // Run on the thread calling SystemManager::Update, with no other managed
    // system executing concurrently. Dependencies still establish relative
    // ordering; this requirement also applies to AddParallelSystem.
    virtual bool RequiresExclusiveUpdate() const { return false; }
    // Ends the work that Update started and left running. SystemManager calls it after the updates of a
    // frame or a step, on their thread. SystemScheduleBuilder::EndUpdateAfter puts it after a later wave:
    // then it runs once in every frame, also when Update did not run, and as RequiresExclusiveUpdate says.
    virtual void EndUpdate(World&) {}

protected:
    bool Enabled = true;
};

// The systems of one wave can run in parallel; wave N completes before wave N+1 starts.
// A run of adjacent Simulation waves runs once per clock step; a Frame wave runs once per frame.
struct SystemExecutionPlan {
    struct Wave {
        std::vector<size_t> SystemIndices; // indices into SystemManager::systems
        SystemCadence Cadence = SystemCadence::Frame;
        // The slots whose update the manager ends when the systems of this Frame wave have run
        // (SystemScheduleBuilder::EndUpdateAfter). Every other slot's update ends directly after it.
        std::vector<size_t> UpdateEnds;
    };
    std::vector<Wave> Waves;
    bool IsValid() const { return !Waves.empty(); }

    // Adds a wave that holds only `slot`: for a Frame system after every wave,
    // for a Simulation system after the last Simulation wave.
    void AppendWave(size_t slot, SystemCadence cadence) {
        auto position = Waves.end();
        if (cadence == SystemCadence::Simulation) {
            const auto lastSimulation = std::find_if(Waves.rbegin(), Waves.rend(), [](const Wave& wave) {
                return wave.Cadence == SystemCadence::Simulation;
            });
            if (lastSimulation != Waves.rend())
                position = lastSimulation.base();
        }
        Waves.insert(position, Wave{{slot}, cadence});
    }
};

/// Runs one system update for a SystemManager (SystemManager::SetUpdateRunner), on the thread that runs the
/// system. It calls `system.Update(world, deltaTime)` once. `scopeName` is the system's name and stays valid
/// for the life of the process (Memory::ProcessLifetimeName).
using SystemUpdateRunner = void (*)(const char* scopeName, ISystem& system, World& world, float32 deltaTime);

// System manager for organizing and running systems
class SystemManager {
private:
    std::vector<std::unique_ptr<ISystem>> systems;
    std::vector<std::unique_ptr<ISystem>> parallelSystems;
    JobSystem::WorkStealingThreadPool* jobSystem = nullptr;
    bool m_ParallelWaves = true;
    // Null: each update calls ISystem::Update directly.
    SystemUpdateRunner m_UpdateRunner = nullptr;
    // The runner's scope name of each sequential and each parallel slot, read when the slot's system is installed.
    std::vector<const char*> m_SequentialScopeNames;
    std::vector<const char*> m_ParallelScopeNames;

    // Optional per-system update rate control (EveryRun, EveryNRuns, Hz).
    std::vector<SystemRate> seqRate;           // per sequential slot
    std::vector<SystemRateState> seqRateState; // per sequential slot
    std::vector<SystemRate> parRate;           // per parallel slot: EveryRun or EveryNRuns
    std::vector<SystemRateState> parRateState; // per parallel slot
    std::vector<SystemCadence> seqCadence; // per sequential slot
    std::vector<SystemTime> seqTime;       // per sequential slot
    std::vector<SystemRunsIn> seqRunsIn;   // per sequential slot
    std::vector<bool> seqEndsLater;        // per sequential slot: in the UpdateEnds of a wave of the plan
    std::vector<SystemTime> parTime;       // per parallel system

    // False while the host is outside Play: the update then skips each PlayOnly system,
    // except the slots in m_EditModeSlots.
    bool m_RunPlayOnlySystems = true;
    // The PlayOnly slots that SetAllowedInEditMode lets run while m_RunPlayOnlySystems is false.
    std::vector<size_t> m_EditModeSlots;

    // Wave-based execution plan (set by SystemScheduleBuilder::BuildAndRegisterWithWaves)
    SystemExecutionPlan m_ExecutionPlan;

    // Indices of systems added with AddSystem after an execution plan was already
    // installed. Such a system is placed in its own wave at the end of the plan.
    // SetExecutionPlan replaces the whole wave list, so without this record a
    // later plan would drop these systems and they would stop updating with no
    // error. SetExecutionPlan re-appends them. A packaged game hits this path:
    // it installs the ECS plan first and registers ManagedSystemBridge afterwards.
    std::vector<size_t> m_LateAddedSystems;

    // Performance tracking
    struct SystemPerformance {
        std::string Name;
        float32 AverageTime = 0.0f;
        float32 MaxTime = 0.0f;
        float32 LastTime = 0.0f;
        uint32 UpdateCount = 0;
    };

    std::vector<SystemPerformance> performanceData;
    bool trackPerformance = false;

    // Off until a reader enables it (the editor's get_ecs_wave_trace).
    SystemWaveTrace m_WaveTrace;

public:
    explicit SystemManager(JobSystem::WorkStealingThreadPool* js = nullptr) : jobSystem(js) {}

    /// Pin every wave to the thread that calls Update, instead of dispatching
    /// its systems across the job pool.
    ///
    /// Systems in a wave create GPU objects lazily inside their update (feature
    /// initialisation, pipeline warm-up). A backend whose GPU objects belong to
    /// the thread that made them therefore cannot have those systems dispatched
    /// anywhere else, and the owner of the device is what knows that.
    void SetParallelWavesEnabled(bool enable) { m_ParallelWaves = enable; }

    /// Runs every system update through `runner`, on the thread that runs the system; null runs ISystem::Update
    /// directly. The engine sets Profiling::RunSystemInCpuProfileScope, so each system has a CPU profiler row.
    void SetUpdateRunner(SystemUpdateRunner runner) { m_UpdateRunner = runner; }

    /// Whether the update runs the systems that declare SystemRunsIn::PlayOnly. On by default, so a
    /// host that never sets it runs every system. The editor turns it off outside Play. It is not
    /// ISystem::SetEnabled: a system's own enabled flag keeps its meaning.
    void SetRunPlayOnlySystems(bool run) { m_RunPlayOnlySystems = run; }

    /// Sets whether the PlayOnly sequential system of type T runs while Play-only systems do not run
    /// (an edit-mode preview). Returns false when no sequential system has type T.
    template <typename T>
    bool SetAllowedInEditMode(bool allowed) {
        for (size_t index = 0; index < systems.size(); ++index) {
            if (!dynamic_cast<T*>(systems[index].get()))
                continue;
            const auto entry = std::find(m_EditModeSlots.begin(), m_EditModeSlots.end(), index);
            if (allowed && entry == m_EditModeSlots.end())
                m_EditModeSlots.push_back(index);
            else if (!allowed && entry != m_EditModeSlots.end())
                m_EditModeSlots.erase(entry);
            return true;
        }
        return false;
    }

    // Set/get execution plan for wave-based parallel updates.
    // An incoming plan replaces Waves wholesale, so systems that were added
    // after a previous plan was built (trailing waves) are re-appended unless
    // the new plan itself schedules them — whatever the caller or timing, a
    // registered system must never silently stop ticking. Deliberate removal
    // goes through Clear() or SetEnabled(false), not plan omission.
    void SetExecutionPlan(SystemExecutionPlan plan) {
        m_ExecutionPlan = std::move(plan);
        m_WaveTrace.Clear();
        seqEndsLater.assign(systems.size(), false);
        for (const auto& wave : m_ExecutionPlan.Waves)
            for (size_t slot : wave.UpdateEnds)
                if (slot < seqEndsLater.size())
                    seqEndsLater[slot] = true;
        if (!m_ExecutionPlan.IsValid())
            return; // invalid plan → flat sequential path runs every system anyway
        for (size_t lateIdx : m_LateAddedSystems) {
            if (lateIdx >= systems.size() || !systems[lateIdx])
                continue; // out of range or retired

            bool covered = false;
            for (const auto& wave : m_ExecutionPlan.Waves) {
                for (size_t idx : wave.SystemIndices) {
                    if (idx == lateIdx) { covered = true; break; }
                }
                if (covered) break;
            }
            if (covered)
                continue;
            m_ExecutionPlan.AppendWave(lateIdx, seqCadence[lateIdx]);
            Logger::Log::Info("[ECS] Execution plan replaced without system '{}' — "
                              "re-appended as a trailing wave",
                              systems[lateIdx] ? systems[lateIdx]->GetName() : "<null>");
        }
    }
    const SystemExecutionPlan& GetExecutionPlan() const { return m_ExecutionPlan; }

    /// The record of how the waves ran (see SystemWaveTrace). Frames name
    /// systems by slot and waves by plan index, so every change to the system
    /// set or the plan clears it, and its next frame sizes it for the plan. A raised
    /// step cap also clears it and sizes it again, within SystemWaveTrace::kRingByteBudget.
    /// Only the wave-based path is traced; without an execution plan nothing is recorded.
    SystemWaveTrace& GetWaveTrace() { return m_WaveTrace; }
    size_t GetSequentialSystemCount() const { return systems.size(); }
    /// True when the update runs the sequential system at `slot` now: the slot holds a system, it is
    /// enabled, and no Play-only state skips it. False when `slot` is out of range.
    bool RunsNow(size_t slot) const {
        return slot < systems.size() && systems[slot] && systems[slot]->IsEnabled() && !SkipsPlayOnly(slot);
    }
    // Name of the sequential system a plan wave index refers to (null when out
    // of range) — lets tests assert wave placement without running the plan.
    const char* GetSequentialSystemName(size_t index) const
    {
        return index < systems.size() && systems[index] ? systems[index]->GetName() : nullptr;
    }

    // Sentinel for InstallSystem: append a new slot instead of replacing one.
    static constexpr size_t kAppendSystem = ~size_t{0};

    // Install a sequential system: append a new slot (replaceIndex ==
    // kAppendSystem) or swap the object at an existing slot in place.
    //
    // Replace-in-place is the C12 module-reload seam: the schedule model keys
    // waves by slot index, so swapping the object (instead of appending a
    // duplicate) keeps every wave reference valid while the NEW code takes
    // over ticking. The old object is destroyed here — its destructor runs
    // while its module image is still mapped. Enabled state carries over (a
    // system a user disabled stays disabled across its module's reload);
    // frequency counters are slot-keyed and persist naturally. Returns the
    // slot index.
    size_t InstallSystem(std::unique_ptr<ISystem> system, size_t replaceIndex, SystemCadence cadence,
                         SystemTime time, SystemRate rate = SystemRate::EveryRun(),
                         SystemRunsIn runsIn = SystemRunsIn::EditAndPlay) {
        if (!system)
            return kAppendSystem;

        if (const char* fault = RateFault(rate, cadence)) {
            Logger::Log::Error("[ECS] InstallSystem('{}'): invalid SystemRate (kind={}, hz={}, divisor={}, "
                               "maxCatchUp={}); falling back to EveryRun — {}",
                               system->GetName(), static_cast<uint32>(rate.Kind), rate.RateHz, rate.Divisor,
                               rate.MaxCatchUp, fault);
            rate = SystemRate::EveryRun();
        }

        if (replaceIndex != kAppendSystem) {
            if (replaceIndex >= systems.size()) {
                Logger::Log::Error("[ECS] InstallSystem: replace index {} out of range ({} systems)",
                                   (uint32)replaceIndex, (uint32)systems.size());
                return kAppendSystem;
            }
            const bool wasEnabled = !systems[replaceIndex] || systems[replaceIndex]->IsEnabled();
            const char* name = system->GetName();
            systems[replaceIndex] = std::move(system);
            systems[replaceIndex]->SetEnabled(wasEnabled);
            const bool cadenceOrTimeChanged =
                (seqCadence[replaceIndex] != cadence) || (seqTime[replaceIndex] != time);
            seqCadence[replaceIndex] = cadence;
            seqTime[replaceIndex] = time;
            if (seqRate[replaceIndex] != rate || cadenceOrTimeChanged) {
                seqRate[replaceIndex] = rate;
                seqRateState[replaceIndex].Reset();
            }
            seqRunsIn[replaceIndex] = runsIn;
            m_SequentialScopeNames[replaceIndex] = Memory::ProcessLifetimeName(systems[replaceIndex]->GetName());
            m_WaveTrace.Clear();
            if (replaceIndex < performanceData.size())
                performanceData[replaceIndex].Name = name;
            Logger::Log::Info("[ECS] System '{}' replaced in place (slot {}) — new module code takes over",
                              name, (uint32)replaceIndex);
            return replaceIndex;
        }

        ISystem* installed = system.get();
        systems.push_back(std::move(system));
        m_WaveTrace.Clear();
        seqRate.push_back(rate);
        seqRateState.push_back({});
        seqCadence.push_back(cadence);
        seqTime.push_back(time);
        seqRunsIn.push_back(runsIn);
        seqEndsLater.push_back(false);
        m_SequentialScopeNames.push_back(Memory::ProcessLifetimeName(installed->GetName()));

        if (trackPerformance) {
            SystemPerformance perf;
            perf.Name = installed->GetName();
            performanceData.push_back(perf);
        }

        // A plan runs only its waves: a system added after the plan was built gets
        // a wave of its own after the planned waves of its cadence, so it still runs.
        if (m_ExecutionPlan.IsValid())
        {
            m_ExecutionPlan.AppendWave(systems.size() - 1, cadence);
            m_LateAddedSystems.push_back(systems.size() - 1);
            Logger::Log::Info("[ECS] System '{}' added after the execution plan was built — "
                              "appended as a trailing wave",
                              installed->GetName());
        }

        Logger::Log::Debug("[ECS] Added system: {}", installed->GetName());
        return systems.size() - 1;
    }

    // Retire a sequential system slot: destroy the object and null the slot.
    // Wave execution, lookups and the flat fallback all skip null slots, and
    // slot indices held by execution plans stay stable — retirement never
    // shifts other systems. Used when a reloaded module stops declaring a
    // system, and by the load-abort purge. Returns false if out of range or
    // already retired.
    bool RetireSystem(size_t index) {
        if (index >= systems.size() || !systems[index])
            return false;
        Logger::Log::Info("[ECS] System '{}' retired (slot {})", systems[index]->GetName(), (uint32)index);
        systems[index].reset();
        m_WaveTrace.Clear();
        return true;
    }

    // Add a system to run sequentially
    template<typename T, typename... Args>
    T* AddSystem(Args&&... args) {
        auto system = std::make_unique<T>(std::forward<Args>(args)...);
        T* ptr = system.get();
        InstallSystem(std::move(system), kAppendSystem, CadenceOf<T>(), TimeOf<T>(), RateOf<T>(), RunsInOf<T>());
        return ptr;
    }

    // Add a system to run in parallel, once per frame, in edit mode and in Play.
    template<typename T, typename... Args>
    T* AddParallelSystem(Args&&... args) {
        static_assert(CadenceOf<T>() == SystemCadence::Frame,
                      "AddParallelSystem runs once per frame; add a Simulation system with AddSystem");
        static_assert(RunsInOf<T>() == SystemRunsIn::EditAndPlay,
                      "AddParallelSystem runs in edit mode and in Play; add a PlayOnly system with AddSystem");
        auto system = std::make_unique<T>(std::forward<Args>(args)...);
        T* added = system.get();
        parallelSystems.push_back(std::move(system));
        parRate.push_back(SystemRate::EveryRun());
        parRateState.push_back({});
        parTime.push_back(TimeOf<T>());
        m_ParallelScopeNames.push_back(Memory::ProcessLifetimeName(added->GetName()));

        Logger::Log::Debug("[ECS] Added parallel system: {}", added->GetName());
        return added;
    }

    // Advances the world's SimulationClock, runs the Simulation systems once per step with the fixed delta and the
    // Frame systems once with their SystemTime delta; deferred commands apply after each step. The world's step
    // hooks (World::StepHooks) run around each run and each step. With no plan, Simulation runs before Frame.
    void Update(World& world, float32 deltaTime) {
        SimulationClock& clock = world.GetSimulationClock();
        clock.Advance(deltaTime);
        if (m_ExecutionPlan.IsValid())
        {
            UpdateWaveBased(world, deltaTime);
            return;
        }

        const float32 fixedDelta = static_cast<float32>(clock.GetFixedDeltaSeconds());
        const World::StepHooks& stepHooks = world.GetStepHooks();
        if (clock.GetStepsThisFrame() > 0)
            stepHooks.Call(stepHooks.BeginRun, world);
        while (clock.BeginStep())
        {
            stepHooks.Call(stepHooks.BeginStep, world);
            UpdateFlatSequential(world, fixedDelta, SystemCadence::Simulation);
            // Every pending deferred command of the world applies here, so the next step sees it.
            world.ProcessCommands();
            stepHooks.Call(stepHooks.EndStep, world);
        }
        UpdateFlatSequential(world, deltaTime, SystemCadence::Frame);

        // The parallel systems (AddParallelSystem): forked on the job pool and joined on one JobCounter.
        if (!parallelSystems.empty() && jobSystem) {
            JobSystem::JobCounter waveCounter;
            for (size_t slot = 0; slot < parallelSystems.size(); ++slot) {
                auto& system = parallelSystems[slot];
                if (!system->IsEnabled()) continue;
                const SystemRateStep step = PlanParallelRun(slot, world, deltaTime);
                if (step.Steps == 0u) continue;
                const float32 systemDelta = step.StepDelta;
                if (system->RequiresExclusiveUpdate()) {
                    jobSystem->Wait(waveCounter);
                    RunParallelSlot(slot, world, systemDelta);
                } else {
                    jobSystem->Run([this, slot, &world, systemDelta]() {
                        RunParallelSlot(slot, world, systemDelta);
                    }, waveCounter);
                }
            }
            jobSystem->Wait(waveCounter);
        } else {
            for (size_t slot = 0; slot < parallelSystems.size(); ++slot) {
                auto& system = parallelSystems[slot];
                if (!system || !system->IsEnabled()) continue;
                const SystemRateStep step = PlanParallelRun(slot, world, deltaTime);
                if (step.Steps != 0u)
                    RunParallelSlot(slot, world, step.StepDelta);
            }
        }
    }

private:
    // The one place where a system update runs: through the update runner when one is set.
    void RunUpdate(ISystem& system, const char* scopeName, World& world, float32 deltaTime) {
        if (m_UpdateRunner)
            m_UpdateRunner(scopeName, system, world, deltaTime);
        else
            system.Update(world, deltaTime);
    }

    // One update of a parallel slot and its end.
    void RunParallelSlot(size_t slot, World& world, float32 deltaTime) {
        RunUpdate(*parallelSystems[slot], m_ParallelScopeNames[slot], world, deltaTime);
        parallelSystems[slot]->EndUpdate(world);
    }

    // The delta a Frame system of `time` gets from the frame delta. Read after the clock advanced.
    static float32 FrameDelta(SystemTime time, World& world, float32 frameDelta) {
        if (time == SystemTime::Real)
            return frameDelta;
        return static_cast<float32>(world.GetSimulationClock().m_FrameSeconds);
    }

    // True for a PlayOnly sequential system while Play-only systems do not run, unless
    // SetAllowedInEditMode lets it run. The state is read first, so a host in Play pays one compare.
    bool SkipsPlayOnly(size_t slot) const {
        return !m_RunPlayOnlySystems && seqRunsIn[slot] == SystemRunsIn::PlayOnly &&
               std::find(m_EditModeSlots.begin(), m_EditModeSlots.end(), slot) == m_EditModeSlots.end();
    }

    struct ScheduledSlotRun {
        size_t Slot = 0;
        uint32 Steps = 0;
        float32 StepDelta = 0.0f;
    };

    // Resolves how many times sequential slot `idx` runs this outer invocation and with what delta: a Simulation
    // slot from the clock's tick, a Frame slot from its own rate state, which changes here, on the calling thread
    // before any wave fork.
    ScheduledSlotRun PlanSlotRun(size_t idx, World& world, float32 deltaTime) {
        ScheduledSlotRun run{idx, 0u, 0.0f};
        const SystemRate rate = (idx < seqRate.size()) ? seqRate[idx] : SystemRate::EveryRun();
        const SimulationClock& clock = world.GetSimulationClock();
        if (seqCadence[idx] == SystemCadence::Simulation) {
            const SystemRateStep step = SimulationRateStep(rate, clock.GetTick(), clock.GetFixedDeltaSeconds());
            run.Steps = step.Steps;
            run.StepDelta = step.StepDelta;
            if (step.LosesTime && !seqRateState[idx].LostTimeLogged)
                LogLostTime(idx, clock);
            return run;
        }
        const float32 directDelta = FrameDelta(seqTime[idx], world, deltaTime);
        SystemTime time = seqTime[idx];
        float64 inputDt = 0.0;
        if (rate.Kind == SystemRateKind::Hz) {
            if (rate.UseExplicitTime)
                time = rate.Time;
            if (time == SystemTime::Real) {
                inputDt = (std::isfinite(deltaTime) && deltaTime > 0.0f)
                              ? std::min(static_cast<float64>(deltaTime), SimulationClock::kMaxFrameDeltaSeconds)
                              : 0.0;
            } else {
                inputDt = clock.m_FrameSeconds;
            }
        }
        const SystemRateStep step = seqRateState[idx].Advance(rate, time, inputDt, directDelta);
        run.Steps = step.Steps;
        run.StepDelta = step.StepDelta;
        return run;
    }

    // Whether parallel slot `slot` runs in this frame and with what delta. Changes the slot's rate state, on the calling
    // thread before the fork.
    SystemRateStep PlanParallelRun(size_t slot, World& world, float32 deltaTime) {
        return parRateState[slot].Advance(parRate[slot], parTime[slot], 0.0, FrameDelta(parTime[slot], world, deltaTime));
    }

    void LogLostTime(size_t slot, const SimulationClock& clock) {
        seqRateState[slot].LostTimeLogged = true;
        Logger::Log::Warning("[ECS] system '{}' at {} Hz has more than {} runs in a fixed step of {} s, and the runs over "
                             "that number are lost; lower the rate, or raise maxCatchUp",
                             systems[slot]->GetName(), seqRate[slot].RateHz, seqRate[slot].MaxCatchUp,
                             clock.GetFixedDeltaSeconds());
    }

    // Runs the planned updates of one slot, one after another, and ends them when no later wave does.
    void RunSteps(const ScheduledSlotRun& run, World& world) {
        for (uint32 step = 0; step < run.Steps; ++step)
            RunUpdate(*systems[run.Slot], m_SequentialScopeNames[run.Slot], world, run.StepDelta);
        if (!seqEndsLater[run.Slot])
            systems[run.Slot]->EndUpdate(world);
    }

    // The flat sequential path (no execution plan): the systems of one cadence in slot order.
    void UpdateFlatSequential(World& world, float32 deltaTime, SystemCadence cadence) {
        for (size_t slot = 0; slot < systems.size(); ++slot) {
            auto& system = systems[slot];
            if (!system || !system->IsEnabled() || SkipsPlayOnly(slot)) continue; // null = retired slot
            if (seqCadence[slot] != cadence) continue;

            const ScheduledSlotRun planned = PlanSlotRun(slot, world, deltaTime);
            if (planned.Steps == 0u)
                continue;
            const auto start = std::chrono::high_resolution_clock::now();
            RunSteps(planned, world);
            const auto end = std::chrono::high_resolution_clock::now();

            if (trackPerformance && slot < performanceData.size()) {
                const auto duration = std::chrono::duration<float32, std::milli>(end - start).count();
                UpdatePerformanceData(slot, duration);
            }
        }
    }

    // Runs one planned slot on the calling thread. With a traced sample it stamps
    // the body into `sample` (written only here, by this thread) and counts
    // the jobs the body publishes.
    void UpdateSequentialSystem(const ScheduledSlotRun& run, World& world,
                                SystemWaveTrace::SystemSample* sample = nullptr) {
        if (sample) {
            UpdateTracedSystem(run, world, *sample);
            return;
        }
        if (!trackPerformance || run.Slot >= performanceData.size()) {
            RunSteps(run, world);
            return;
        }
        const auto start = std::chrono::high_resolution_clock::now();
        RunSteps(run, world);
        const auto duration = std::chrono::duration<float32, std::milli>(
            std::chrono::high_resolution_clock::now() - start).count();
        UpdatePerformanceData(run.Slot, duration);
    }

    void UpdateTracedSystem(const ScheduledSlotRun& run, World& world, SystemWaveTrace::SystemSample& sample) {
        const size_t worker = jobSystem ? jobSystem->GetCurrentWorkerId() : SIZE_MAX;
        sample.Worker = worker < SystemWaveTrace::kCallerThread ? static_cast<uint16>(worker)
                                                                : SystemWaveTrace::kCallerThread;
        ISystem& system = *systems[run.Slot];
        SystemWaveTrace::BodyInterval interval(system.GetName());
        JobSystem::WorkStealingThreadPool::PublishCountScope publishes(sample.Publishes);
#if GE_DEBUG_INSTRUMENTATION
        StampAuditLog* auditLog = m_WaveTrace.GetStampAuditLog(sample.Slot);
        const StampAuditLog::Binding auditBinding(auditLog);
        if (auditLog)
            auditLog->BeginUpdate(world.GetGlobalSystemVersion() + 1);
#endif
        sample.BeginNs = SystemWaveTrace::NowNs();
        RunSteps(run, world);
        sample.EndNs = SystemWaveTrace::NowNs();
#if GE_DEBUG_INSTRUMENTATION
        if (auditLog) {
            const StampAuditLog::UpdateCounts counts = auditLog->Finish(system.GetName());
            sample.StampedChunks = counts.StampedChunks;
            sample.FalseStamps = counts.FalseStamps;
        }
#endif
        if (trackPerformance && run.Slot < performanceData.size()) {
            UpdatePerformanceData(run.Slot, static_cast<float32>(sample.EndNs - sample.BeginNs) * 1.0e-6f);
        }
    }

    // A traced system's sample in `frame`, or null when untraced. A dropped wave
    // (a null `wave`) counted its systems when BeginWave dropped it.
    SystemWaveTrace::SystemSample* AddTracedSystem(SystemWaveTrace::Frame* frame, SystemWaveTrace::WaveSample* wave,
                                                   size_t idx) {
        if (!frame || !wave)
            return nullptr;
        return m_WaveTrace.AddSystem(*frame, *wave, static_cast<uint32>(idx));
    }

    // The most waves and system updates one frame of the plan runs at `maxStepsPerFrame`:
    // a Frame wave runs once, a Simulation wave once a step. In 64 bits, because the cap has no limit.
    SystemWaveTrace::FrameCapacity WaveTraceCapacity(uint32 maxStepsPerFrame) const {
        SystemWaveTrace::FrameCapacity capacity;
        for (const SystemExecutionPlan::Wave& wave : m_ExecutionPlan.Waves) {
            const uint64 runs = wave.Cadence == SystemCadence::Simulation ? maxStepsPerFrame : 1u;
            capacity.Waves += runs;
            capacity.Systems += runs * wave.SystemIndices.size();
        }
        return capacity;
    }

    void UpdateWaveRange(std::span<const ScheduledSlotRun> enabled, size_t begin, size_t end,
                         World& world,
                         SystemWaveTrace::Frame* frame, SystemWaveTrace::WaveSample* wave) {
        if (begin == end) return;
        if (end - begin == 1 || !jobSystem || !m_ParallelWaves) {
            for (size_t i = begin; i < end; ++i)
                UpdateSequentialSystem(enabled[i], world, AddTracedSystem(frame, wave, enabled[i].Slot));
            return;
        }
        if (frame && wave) {
            UpdateTracedFork(enabled, begin, end, world, *frame, *wave);
            return;
        }
        JobSystem::JobCounter waveCounter;
        for (size_t i = begin; i < end; ++i) {
            const ScheduledSlotRun run = enabled[i];
            jobSystem->Run([this, run, &world]() {
                UpdateSequentialSystem(run, world);
            }, waveCounter);
        }
        jobSystem->Wait(waveCounter);
    }

    // The forked range of a traced wave: a publish stamp per system, the
    // publish loop's jobs counted, the join timed.
    void UpdateTracedFork(std::span<const ScheduledSlotRun> enabled, size_t begin, size_t end,
                          World& world,
                          SystemWaveTrace::Frame& frame, SystemWaveTrace::WaveSample& wave) {
        JobSystem::JobCounter waveCounter;
        {
            JobSystem::WorkStealingThreadPool::PublishCountScope publishes(frame.WaveForkPublishes);
            for (size_t i = begin; i < end; ++i) {
                const ScheduledSlotRun run = enabled[i];
                SystemWaveTrace::SystemSample* sample = m_WaveTrace.AddSystem(frame, wave, static_cast<uint32>(run.Slot));
                if (sample)
                    sample->PublishNs = SystemWaveTrace::NowNs();
                ++wave.Forks;
                jobSystem->Run([this, run, &world, sample]() {
                    UpdateSequentialSystem(run, world, sample);
                }, waveCounter);
            }
        }
        SystemWaveTrace::JoinInterval interval(wave.PlanWave, static_cast<uint32>(end - begin));
        const uint64 joinBegin = SystemWaveTrace::NowNs();
        jobSystem->Wait(waveCounter);
        wave.JoinWaitNs += SystemWaveTrace::NowNs() - joinBegin;
        ++wave.Joins;
    }

    // Each Frame wave once with the frame delta. Each run of adjacent Simulation waves once per
    // clock step with the fixed delta; every run of the frame steps the same ticks.
    void UpdateWaveBased(World& world, float32 deltaTime) {
        SimulationClock& clock = world.GetSimulationClock();
        SystemWaveTrace::Frame* frame = nullptr;
        if (m_WaveTrace.IsEnabled())
            frame = &m_WaveTrace.BeginFrame(jobSystem ? jobSystem->GetPublishedJobCount() : 0,
                                            WaveTraceCapacity(clock.GetMaxStepsPerFrame()));
#if GE_DEBUG_INSTRUMENTATION
        world.SetStampAuditArmed(frame != nullptr);
#endif
        const float32 fixedDelta = static_cast<float32>(clock.GetFixedDeltaSeconds());
        const std::vector<SystemExecutionPlan::Wave>& waves = m_ExecutionPlan.Waves;
        size_t runBegin = 0;
        while (runBegin < waves.size()) {
            const SystemCadence cadence = waves[runBegin].Cadence;
            size_t runEnd = runBegin + 1;
            while (runEnd < waves.size() && waves[runEnd].Cadence == cadence)
                ++runEnd;
            if (cadence == SystemCadence::Frame) {
                UpdateWaves(world, deltaTime, runBegin, runEnd, frame);
            } else {
                const World::StepHooks& stepHooks = world.GetStepHooks();
                if (clock.GetStepsThisFrame() > 0)
                    stepHooks.Call(stepHooks.BeginRun, world);
                clock.RestartSteps();
                while (clock.BeginStep())
                {
                    stepHooks.Call(stepHooks.BeginStep, world);
                    UpdateWaves(world, fixedDelta, runBegin, runEnd, frame);
                    // Every pending deferred command of the world applies here, after the waves
                    // of the step have joined, so the next step sees it.
                    world.ProcessCommands();
                    stepHooks.Call(stepHooks.EndStep, world);
                }
            }
            runBegin = runEnd;
        }
        if (frame)
            m_WaveTrace.EndFrame(*frame, jobSystem ? jobSystem->GetPublishedJobCount() : 0);
    }

    // Runs the plan waves in [firstWave, endWave).
    void UpdateWaves(World& world, float32 deltaTime, size_t firstWave, size_t endWave,
                     SystemWaveTrace::Frame* frame) {
        for (size_t planWave = firstWave; planWave < endWave; ++planWave) {
            const auto& wave = m_ExecutionPlan.Waves[planWave];
            // Collect enabled systems and resolve their per-slot rate plan on the calling thread.
            // The list lives in the calling thread's scratch until the wave has joined.
            Memory::ScratchScope scratch;
            std::span<ScheduledSlotRun> enabledSlots =
                scratch.AllocateArrayForOverwrite<ScheduledSlotRun>(wave.SystemIndices.size());
            size_t enabledCount = 0;
            for (size_t idx : wave.SystemIndices) {
                if (idx >= systems.size()) continue;
                auto& sys = systems[idx];
                if (!sys || !sys->IsEnabled() || SkipsPlayOnly(idx)) continue;

                const ScheduledSlotRun planned = PlanSlotRun(idx, world, deltaTime);
                if (planned.Steps == 0u) continue;
                enabledSlots[enabledCount++] = planned;
            }

            // A copy: a system that is added from inside an update moves the waves of the plan.
            const std::span<const size_t> updateEnds = scratch.CopyArray(std::span<const size_t>(wave.UpdateEnds));
            if (enabledCount + updateEnds.size() == 0) continue;
            const std::span<const ScheduledSlotRun> enabled = enabledSlots.first(enabledCount);

            SystemWaveTrace::WaveSample* waveSample =
                frame ? m_WaveTrace.BeginWave(*frame, static_cast<uint32>(planWave), static_cast<uint32>(enabled.size()))
                      : nullptr;

            // Each exclusive system splits this wave into joined ranges. It
            // never leaves the caller thread or overlaps a neighboring range.
            // No extra vector or task registry is needed for the split.
            size_t begin = 0;
            for (size_t i = 0; i < enabled.size(); ++i) {
                if (!systems[enabled[i].Slot]->RequiresExclusiveUpdate()) continue;
                UpdateWaveRange(enabled, begin, i, world, frame, waveSample);
                UpdateSequentialSystem(enabled[i], world, AddTracedSystem(frame, waveSample, enabled[i].Slot));
                begin = i + 1;
            }
            UpdateWaveRange(enabled, begin, enabled.size(), world, frame, waveSample);

            for (const size_t slot : updateEnds) {
                if (slot < systems.size() && systems[slot])
                    systems[slot]->EndUpdate(world);
            }

            if (waveSample)
                m_WaveTrace.EndWave(*frame, *waveSample);
        }
    }

public:

    // Enable/disable performance tracking
    void SetPerformanceTracking(bool enable) {
        trackPerformance = enable;
        if (enable && performanceData.size() != systems.size()) {
            performanceData.clear();
            for (const auto& system : systems) {
                SystemPerformance perf;
                perf.Name = system ? system->GetName() : "<retired>";
                performanceData.push_back(perf);
            }
        }
    }

    // Get performance data
    const std::vector<SystemPerformance>& GetPerformanceData() const {
        return performanceData;
    }

    // Clear every system's MaxTime, so the next read reports the slowest single
    // update since this call rather than since tracking began.
    void ResetPerformanceMaxima() {
        for (auto& perf : performanceData) {
            perf.MaxTime = 0.0f;
        }
    }

    // Get system by type
    template<typename T>
    T* GetSystem() {
        for (auto& system : systems) {
            if (auto* ptr = dynamic_cast<T*>(system.get())) {
                return ptr;
            }
        }
        for (auto& system : parallelSystems) {
            if (auto* ptr = dynamic_cast<T*>(system.get())) {
                return ptr;
            }
        }
        return nullptr;
    }

    // Enable/disable a system by name. Returns true if a system was matched.
    bool SetSystemEnabledByName(const std::string& systemName, bool enable)
    {
        bool matched = false;
        for (auto& s : systems)
        {
            if (s && s->GetName() && systemName == s->GetName())
            {
                s->SetEnabled(enable);
                matched = true;
            }
        }
        for (auto& s : parallelSystems)
        {
            if (s && s->GetName() && systemName == s->GetName())
            {
                s->SetEnabled(enable);
                matched = true;
            }
        }
        return matched;
    }

    // Configure update rate for a sequential system by name. Returns true if valid and matched; a system keeps its
    // rate when the new one is not valid for it. The count of the frames and the time that waits for a run stay, so
    // the rate can be set in each frame.
    bool SetSystemRateByName(const std::string& systemName, SystemRate rate) {
        for (size_t i = 0; i < systems.size(); ++i) {
            auto& s = systems[i];
            if (s && s->GetName() && systemName == s->GetName())
                return ApplySlotRate(i, rate);
        }
        return false;
    }

    template<typename T>
    bool SetRate(SystemRate rate) {
        for (size_t i = 0; i < systems.size(); ++i) {
            if (dynamic_cast<T*>(systems[i].get()))
                return ApplySlotRate(i, rate);
        }
        return false;
    }

    // Configure update frequency (every N frames). Returns true if a system was matched.
    bool SetSystemEveryNFramesByName(const std::string& systemName, uint32 n) {
        if (SetSystemRateByName(systemName, SystemRate::EveryNRuns(std::max(n, 1u))))
            return true;
        // Parallel systems
        for (size_t i = 0; i < parallelSystems.size(); ++i) {
            auto& s = parallelSystems[i];
            if (s && s->GetName() && systemName == s->GetName()) {
                parRate[i] = SystemRate::EveryNRuns(std::max(n, 1u));
                return true;
            }
        }
        return false;
    }

    template<typename T>
    bool SetEveryNFrames(uint32 n) {
        if (SetRate<T>(SystemRate::EveryNRuns(std::max(n, 1u))))
            return true;
        // Parallel
        for (size_t i = 0; i < parallelSystems.size(); ++i) {
            if (dynamic_cast<T*>(parallelSystems[i].get())) {
                parRate[i] = SystemRate::EveryNRuns(std::max(n, 1u));
                return true;
            }
        }
        return false;
    }

    // Remove all systems. The execution plan and per-index bookkeeping refer to
    // the cleared vector — they must die with it or stale indices leak into the
    // next registration round.
    void Clear() {
        systems.clear();
        parallelSystems.clear();
        performanceData.clear();
        m_ExecutionPlan = {};
        m_LateAddedSystems.clear();
        m_WaveTrace.Clear();
        seqRate.clear();
        seqRateState.clear();
        parRate.clear();
        parRateState.clear();
        seqCadence.clear();
        seqTime.clear();
        seqRunsIn.clear();
        seqEndsLater.clear();
        m_EditModeSlots.clear();
        parTime.clear();
        m_SequentialScopeNames.clear();
        m_ParallelScopeNames.clear();
        Logger::Log::Debug("[ECS] All systems cleared");
    }

private:
    // Gives sequential slot `i` the rate. Returns false, with a message, and keeps the slot's rate when the system
    // cannot have the new one.
    bool ApplySlotRate(size_t i, SystemRate rate) {
        if (const char* fault = RateFault(rate, seqCadence[i])) {
            Logger::Log::Error("[ECS] system '{}': invalid rate (kind={}, hz={}, divisor={}, maxCatchUp={}); it keeps "
                               "its rate — {}",
                               systems[i]->GetName(), static_cast<uint32>(rate.Kind), rate.RateHz, rate.Divisor,
                               rate.MaxCatchUp, fault);
            return false;
        }
        seqRate[i] = rate;
        return true;
    }
    void UpdatePerformanceData(size_t index, float32 frameTime) {
        auto& perf = performanceData[index];
        perf.UpdateCount++;
        perf.LastTime = frameTime;

        // Update average (exponential moving average)
        const float32 alpha = 0.1f;
        perf.AverageTime = perf.AverageTime * (1.0f - alpha) + frameTime * alpha;

        // Update max
        if (frameTime > perf.MaxTime) {
            perf.MaxTime = frameTime;
        }
    }
};

// ============================================================================
// EXAMPLE SYSTEMS (MOVED TO TESTS/EXAMPLES)
// ============================================================================
//
// The ECS core no longer contains hardcoded system implementations.
// Systems should be defined in the libraries/applications that use them.
//
// For examples of how to implement systems, see:
// - Tests/ECS/TestSystems.h
// - Engine/Include/Systems/ (for engine-specific systems)
//
// This maintains the modular architecture where ECS core remains minimal
// and doesn't hardcode knowledge of specific component types.
// ============================================================================



} // namespace ECS
} // namespace GameEngine
