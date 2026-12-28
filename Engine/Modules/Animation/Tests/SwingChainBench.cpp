// Steps one character with thirteen braids of five joints and twelve capsules, and counts the work and the heap
// allocations of each call after the bind. It prints counts, not times.

#include "Animation/Swing/SwingSettings.h"
#include "Animation/Swing/SwingChainSolver.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"

#include "Memory/AllocationCountScope.h"

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace GameEngine::Animation;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr uint32_t kChains = 13;
constexpr uint32_t kJointsPerChain = 5;
constexpr uint32_t kShapes = 12;
constexpr int kCalls = 600;

// Confirms that the counter sees a heap allocation on this thread, so a count of 0 means something.
bool CounterSeesAnAllocation()
{
    GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
    void* const memory = ::operator new[](64);
    const uint64_t observed = allocations.Count();
    ::operator delete[](memory);
    return observed >= 1;
}

} // namespace

int main()
{
    std::vector<Matrix4x4> bind{Matrix4x4::Identity()};
    std::vector<SwingJointRun> chains;
    for (uint32_t chain = 0; chain < kChains; ++chain)
    {
        SwingJointRun braid;
        braid.Settings = SwingSettingsForKind(SwingKind::Braid);
        braid.TipOffset = Vector3(0.0f, -0.1f, 0.0f);
        for (uint32_t depth = 0; depth < kJointsPerChain; ++depth)
        {
            braid.Joints.push_back(static_cast<uint32_t>(bind.size()));
            bind.push_back(Matrix4x4::Translation(
                Vector3(0.03f * static_cast<float>(chain), 1.6f - 0.1f * static_cast<float>(depth), -0.12f)));
        }
        chains.push_back(braid);
    }
    std::vector<BodyShape> shapes(kShapes);
    for (uint32_t index = 0; index < kShapes; ++index)
    {
        shapes[index].Joint = 0;
        shapes[index].Start = Vector3(-0.2f, 0.15f * static_cast<float>(index), 0.0f);
        shapes[index].End = Vector3(0.6f, 0.15f * static_cast<float>(index), 0.0f);
        shapes[index].RadiusMeters = 0.08f;
    }
    SwingChainSolver solver;
    solver.Bind(bind, chains, {}, shapes, 2.0f, 1.0f);

    std::vector<Matrix4x4> frames = bind;
    SwingStepInput input;
    input.Seconds = SwingChainSolver::kStepSeconds;
    input.LastCharacterFrame = Matrix4x4::Translation(Vector3(-0.02f, 0.0f, 0.0f));
    for (int call = 0; call < 4; ++call)
    {
        frames = bind;
        solver.Step(input, frames);
    }
    const bool counterWorks = CounterSeesAnAllocation();
    uint64_t allocationCount = 0;
    {
        GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
        for (int call = 0; call < kCalls; ++call)
        {
            for (size_t joint = 0; joint < bind.size(); ++joint)
                frames[joint] = bind[joint];
            solver.Step(input, frames);
        }
        allocationCount = allocations.Count();
    }

    const uint32_t particles = kChains * kJointsPerChain;
    const uint32_t substeps = SwingChainSolver::kSubsteps;
    std::printf("character: %u chains x %u joints = %u particles, %u capsules\n", kChains, kJointsPerChain, particles,
                kShapes);
    std::printf("per call at 60 Hz: 1 step of %u substeps\n", substeps);
    std::printf("per step: %u integrations, %u shape tests, %u cone and length solves, %u joint frames written\n",
                particles * substeps, particles * kShapes * substeps, particles * substeps, particles);
    std::printf("per call that takes a step: %u push limits from the animated places, one nearest point each\n",
                particles * kShapes);
    std::printf("calls: %d, heap allocations in them: %llu (counter check: %s)\n", kCalls,
                static_cast<unsigned long long>(allocationCount), counterWorks ? "sees allocations" : "BLIND");
    std::printf("time: not timed\n");
    return counterWorks && allocationCount == 0 ? 0 : 1;
}
