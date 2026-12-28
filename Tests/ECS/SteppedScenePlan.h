#pragma once
// A plan shaped like a game scene's: Frame waves, then a run of Simulation waves, then more
// Frame waves that run after the steps (extraction and the like). Each wave holds three
// systems. At four steps a frame it runs 68 waves and 204 system updates.
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "Types/Types.h"

#include <atomic>
#include <cstddef>
#include <utility>

namespace GameEngine::ECS::test
{
// A Frame system that counts its updates.
class SteppedPlanFrameSystem : public ISystem
{
public:
    void Update(World&, float32) override { m_Updates.fetch_add(1, std::memory_order_relaxed); }
    const char* GetName() const override { return "SteppedPlanFrame"; }
    int32 GetUpdates() const { return m_Updates.load(std::memory_order_relaxed); }

private:
    std::atomic<int32> m_Updates{0};
};

// A Simulation system that counts its updates.
class SteppedPlanStepSystem : public SteppedPlanFrameSystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;
    const char* GetName() const override { return "SteppedPlanStep"; }
};

struct SteppedScenePlan
{
    static constexpr size_t kSystemsPerWave = 3;
    static constexpr size_t kFrameWavesBefore = 8;
    static constexpr size_t kSimulationWaves = 13;
    static constexpr size_t kFrameWavesAfter = 8;
    static constexpr size_t kFrameWaves = kFrameWavesBefore + kFrameWavesAfter;
    // A frame delta that gives the default clock more steps than its cap of four.
    static constexpr float32 kFourStepDelta = 0.1f;

    // The waves and the system updates of one frame of `steps` steps.
    static constexpr size_t WavesPerFrame(size_t steps) { return kFrameWaves + kSimulationWaves * steps; }
    static constexpr size_t SystemsPerFrame(size_t steps) { return WavesPerFrame(steps) * kSystemsPerWave; }

    // Adds the systems to `manager` in plan order and installs the plan.
    static void Install(SystemManager& manager)
    {
        SystemExecutionPlan plan;
        AddWaves<SteppedPlanFrameSystem>(manager, plan, kFrameWavesBefore, SystemCadence::Frame);
        AddWaves<SteppedPlanStepSystem>(manager, plan, kSimulationWaves, SystemCadence::Simulation);
        AddWaves<SteppedPlanFrameSystem>(manager, plan, kFrameWavesAfter, SystemCadence::Frame);
        manager.SetExecutionPlan(std::move(plan));
    }

    // True when the system in `slot` is a Simulation system.
    static constexpr bool IsStep(size_t slot)
    {
        const size_t wave = slot / kSystemsPerWave;
        return wave >= kFrameWavesBefore && wave < kFrameWavesBefore + kSimulationWaves;
    }

private:
    template <typename T>
    static void AddWaves(SystemManager& manager, SystemExecutionPlan& plan, size_t waves, SystemCadence cadence)
    {
        for (size_t wave = 0; wave < waves; ++wave)
        {
            SystemExecutionPlan::Wave entry;
            entry.Cadence = cadence;
            for (size_t system = 0; system < kSystemsPerWave; ++system)
            {
                entry.SystemIndices.push_back(manager.GetSequentialSystemCount());
                manager.AddSystem<T>();
            }
            plan.Waves.push_back(std::move(entry));
        }
    }
};
} // namespace GameEngine::ECS::test
