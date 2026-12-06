// The slot table keeps a record at one address for the life of the world: a growth adds a block and copies no
// record. ReserveEntities allocates the blocks of its count, so the creates up to that count allocate nothing.

#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Memory/AllocationCountScope.h"
#include "WorldTestAccess.h"

#include <gtest/gtest.h>

#include <cstddef>

namespace
{
using namespace GameEngine;
using namespace GameEngine::ECS;

struct SlotTablePayload { int Value = 0; };

WorldConfig SmallReserveConfig()
{
    WorldConfig config;
    config.ExpectedEntityCount = 16;
    return config;
}

// A create past the reserved slots leaves the first record where it was.
TEST(WorldSlotTable, ARecordKeepsItsAddressWhenTheTableGrows)
{
    World world(SmallReserveConfig());
    const EntityHandle first = world.CreateEntity();
    const EntityMetadata* record = WorldTestAccess::GetSlotRecord(world, first.Index);
    ASSERT_NE(record, nullptr);

    for (int i = 0; i < 100'000; ++i)
        ASSERT_TRUE(world.CreateEntity().IsValid());

    EXPECT_EQ(WorldTestAccess::GetSlotRecord(world, first.Index), record);
    EXPECT_TRUE(world.IsValid(first));
}

// ReserveEntities allocates the slots of its count; the creates up to that count allocate nothing.
TEST(WorldSlotTable, TheCreatesAfterReserveEntitiesAllocateNothing)
{
    constexpr std::size_t kCount = 100'000;
    World world(SmallReserveConfig());
    world.ReserveEntities(kCount);

    std::size_t allocations = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (std::size_t i = 0; i < kCount; ++i)
            world.CreateEntity();
        allocations = scope.Count();
    }
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(world.GetEntityCount(), kCount);
}

// The component of the first and of the last of 65,537 entities reads back, across many blocks of the table.
TEST(WorldSlotTable, TheFirstAndTheLastOf65537EntitiesReadTheirComponent)
{
    constexpr int kCount = 65'537;
    World world(SmallReserveConfig());
    EntityHandle first;
    EntityHandle last;
    for (int i = 0; i < kCount; ++i)
    {
        last = world.CreateHandle(SlotTablePayload{i});
        if (i == 0)
            first = last;
    }

    ASSERT_NE(world.GetComponent<SlotTablePayload>(first), nullptr);
    ASSERT_NE(world.GetComponent<SlotTablePayload>(last), nullptr);
    EXPECT_EQ(world.GetComponent<SlotTablePayload>(first)->Value, 0);
    EXPECT_EQ(world.GetComponent<SlotTablePayload>(last)->Value, kCount - 1);
    EXPECT_EQ(last.Index, static_cast<EntityIndex>(kCount - 1));
}

// The entity at index 1,048,576, one past the last index that a 20-bit handle holds, reads its component.
TEST(WorldSlotTable, TheEntityAtIndex1048576ReadsItsComponent)
{
    constexpr std::size_t kEntitiesBefore = 1'048'576;
    constexpr int kValue = 42;
    World world(SmallReserveConfig());
    ASSERT_EQ(world.CreateBatchHandle(kEntitiesBefore).size(), kEntitiesBefore)
        << "the world refused an entity under its limit";

    const EntityHandle entity = world.CreateHandle(SlotTablePayload{kValue});

    ASSERT_TRUE(world.IsValid(entity));
    ASSERT_NE(world.GetComponent<SlotTablePayload>(entity), nullptr);
    EXPECT_EQ(world.GetComponent<SlotTablePayload>(entity)->Value, kValue);
    EXPECT_EQ(world.GetEntityCount(), kEntitiesBefore + 1u);
}
} // namespace
