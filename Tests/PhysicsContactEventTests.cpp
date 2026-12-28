#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Physics/PhysicsWorld.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Physics;

// More contacts in a step than the 1,024 events that the event queue holds from the start.
constexpr int kBoxes = 1500;
constexpr int kBoxesInARow = 40;

// One thread, so each throw takes the same steps.
PhysicsWorldSettings ManyBoxesSettings()
{
    PhysicsWorldSettings settings{};
    settings.gravity = Vector3(0.0f, -9.81f, 0.0f);
    settings.numThreads = 1;
    settings.maxBodies = 2048;
    settings.maxBodyPairs = 8192;
    settings.maxContactConstraints = 8192;
    settings.tempAllocatorBytes = 32u * 1024u * 1024u;
    return settings;
}

// A floor, and boxes that stand on it beside each other.
std::vector<BodyHandle> BuildBoxesOnAFloor(PhysicsWorld& world)
{
    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.halfExtent = 200.0f;
    BodySettings floor{};
    floor.shape = world.CreateShape(plane);
    floor.motionType = MotionType::Static;
    floor.layer = Layers::Static;
    world.CreateBody(floor);

    BodySettings box{};
    box.shape = world.CreateShape(BoxShapeDef{});
    box.motionType = MotionType::Dynamic;
    box.layer = Layers::Dynamic;
    box.mass = 1.0f;
    box.startAwake = true;
    std::vector<BodyHandle> boxes;
    for (int i = 0; i < kBoxes; ++i)
    {
        box.position = WorldPosition::FromVector3(Vector3(static_cast<float32>(i % kBoxesInARow) * 2.0f, 0.5f,
                                                          static_cast<float32>(i / kBoxesInARow) * 2.0f));
        boxes.push_back(world.CreateBody(box));
    }
    return boxes;
}

// The boxes go up 5 cm and land after 12 steps.
void ThrowUpAndLand(PhysicsWorld& world, const std::vector<BodyHandle>& boxes)
{
    for (const BodyHandle box : boxes)
        world.SetLinearVelocity(box, Vector3(0.0f, 1.0f, 0.0f));
    for (int step = 0; step < 20; ++step)
        world.Step(1.0f / 60.0f);
}
} // namespace

TEST(PhysicsContactEvents, BoxesThatLandAgainAskForNoMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    PhysicsWorld world(ManyBoxesSettings(), nullptr);
    const std::vector<BodyHandle> boxes = BuildBoxesOnAFloor(world);
    uint64 begun = 0u;
    uint64 ended = 0u;
    world.AddContactListener(
        [&begun, &ended](const ContactEvent& contact)
        {
            begun += contact.state == ContactState::Begin ? 1u : 0u;
            ended += contact.state == ContactState::End ? 1u : 0u;
        });
    for (int i = 0; i < 3; ++i)
        ThrowUpAndLand(world, boxes);

    begun = 0u;
    ended = 0u;
    uint64 allocations = 0u;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        ThrowUpAndLand(world, boxes);
        allocations = probe.Count();
    }
    EXPECT_GE(begun, static_cast<uint64>(kBoxes)) << "each box must land in the counted steps";
    EXPECT_GE(ended, static_cast<uint64>(kBoxes)) << "each box must leave the floor in the counted steps";
    EXPECT_EQ(allocations, 0u);
}

TEST(PhysicsContactEvents, TheCounterSeesTheEventQueueTakeMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    PhysicsWorld world(ManyBoxesSettings(), nullptr);
    BuildBoxesOnAFloor(world);
    for (int step = 0; step < 3; ++step)
        world.Step(1.0f / 60.0f);

    // Each collision step gives an event for each contact, and no contact is new. So only the event queue grows.
    const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
    world.Step(1.0f / 60.0f, 4);
    EXPECT_GT(probe.Count(), 0u);
}
