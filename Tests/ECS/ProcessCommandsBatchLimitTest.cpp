// ProcessCommandsBatchLimitTest.cpp - pins the ProcessCommands batching
// contract: a single call executes at most World::kMaxCommandsPerBatch
// deferred commands, the remainder stays queued for subsequent calls, and no
// command is ever lost when the cap is hit. Regression for the loop that
// evaluated TryPop before the cap check and silently discarded the popped
// command -- one lost per non-empty buffer once a batch was capped.
// It also pins that a steady frame's ProcessCommands allocates nothing, and
// that one call drains every thread's buffer once, in index order.
#include <gtest/gtest.h>
#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/ECSTemplates.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"

#include <numeric>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace {

Command MakeCreate() {
    Command cmd;
    cmd.type = Command::CREATE_ENTITY;
    return cmd;
}

// The index of the thread, and so of the command buffer, that queued the add.
struct DrainedBuffer {
    uint32_t Index = 0;
};

std::vector<uint32_t> s_DrainedBuffers;

void RecordDrainedBuffer(DrainedBuffer& buffer) { s_DrainedBuffers.push_back(buffer.Index); }

} // namespace

TEST(ProcessCommandsBatchLimit, NoCommandLostAcrossCappedBatches) {
    WorldConfig cfg;
    // The ring must hold more than one full batch so commands genuinely queue
    // past the cap instead of overflowing at push time (capacity rounds up to
    // the next power of two; one slot stays reserved).
    cfg.CommandBufferSize = World::kMaxCommandsPerBatch * 2;
    JobSystem::WorkStealingThreadPool jobSystem(2);
    World world(cfg, &jobSystem);

    constexpr size_t kMainCommands = World::kMaxCommandsPerBatch + 3;
    constexpr size_t kWorkerCommands = 5;

    // Register the main thread's buffer first so it drains first, then fill a
    // second per-thread buffer from a worker: the old bug also dropped one
    // command from every subsequent buffer visited after the cap was reached.
    ASSERT_TRUE(world.TryPushCommand(MakeCreate()));
    std::thread worker([&world] {
        for (size_t i = 0; i < kWorkerCommands; ++i) {
            EXPECT_TRUE(world.TryPushCommand(MakeCreate()));
        }
    });
    worker.join();
    for (size_t i = 1; i < kMainCommands; ++i) {
        ASSERT_TRUE(world.TryPushCommand(MakeCreate()));
    }

    // First drain executes exactly one full batch; the excess stays queued.
    world.ProcessCommands();
    EXPECT_EQ(world.GetEntityCount(), World::kMaxCommandsPerBatch);

    // Second drain picks up every remaining command: zero lost at the cap.
    world.ProcessCommands();
    EXPECT_EQ(world.GetEntityCount(), kMainCommands + kWorkerCommands);

    // Steady state: nothing left to execute.
    world.ProcessCommands();
    EXPECT_EQ(world.GetEntityCount(), kMainCommands + kWorkerCommands);
}

// The drain reads the buffer pointers 32 at a time. With more buffers than two reads hold,
// one call drains every buffer once, in the order the threads registered them.
TEST(ProcessCommandsBatchLimit, DrainVisitsEveryBufferOnceInIndexOrder) {
    constexpr uint32_t kBuffers = 65;
    World world(nullptr);
    s_DrainedBuffers.clear();
    world.RegisterOnAdd<DrainedBuffer>(RecordDrainedBuffer);

    std::vector<EntityHandle> units(kBuffers);
    for (EntityHandle& unit : units)
        unit = world.CreateEntity();
    for (uint32_t bufferIndex = 0; bufferIndex < kBuffers; ++bufferIndex) {
        std::thread worker([&world, &units, bufferIndex] {
            world.AddComponent(units[bufferIndex], DrainedBuffer{bufferIndex});
        });
        worker.join();
    }

    world.ProcessCommands();

    std::vector<uint32_t> expected(kBuffers);
    std::iota(expected.begin(), expected.end(), 0u);
    EXPECT_EQ(s_DrainedBuffers, expected);
}

// The engine drains the primary world once in each frame. A thread's command
// buffer lives as long as the world, so the drain must not allocate for it.
TEST(ProcessCommandsBatchLimit, SteadyFrameDrainAllocatesNothing) {
    constexpr int kWarmUpFrames = 4;
    constexpr int kFrames = 64;
    World world(nullptr);

    uint64_t steadyAllocations = 0;
    for (int frame = 0; frame < kFrames; ++frame) {
        const EntityHandle unit = world.CreateEntity();
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        world.DestroyEntity(unit);
        world.ProcessCommands();
        world.ProcessCommands();
        if (frame >= kWarmUpFrames)
            steadyAllocations += scope.Count();
    }

    EXPECT_EQ(steadyAllocations, 0u);
    EXPECT_EQ(world.GetEntityCount(), 0u);
}
