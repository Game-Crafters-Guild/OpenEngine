// The read rule of the slot record: World::IsValid reads only the version word of a record, and a move of
// the entity never writes that word.

#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "WorldTestAccess.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace
{
using namespace GameEngine::ECS;

struct SlotRecordFirst { int Value = 0; };
struct SlotRecordSecond { float Value = 0.0f; };

// A move to another archetype and the row swap of a removal write the location word, not the version word.
TEST(WorldSlotRecord, AMoveLeavesTheVersionWordOfTheRecordEqual)
{
    World world(nullptr);
    const EntityHandle neighbor = world.CreateHandle(SlotRecordFirst{1});
    const EntityHandle entity = world.CreateHandle(SlotRecordFirst{2});
    const EntityMetadata* record = WorldTestAccess::GetSlotRecord(world, entity.Index);
    const uint32_t versionWord = record->versionAndAlive;
    const Archetype* archetypeBefore = record->archetype;

    world.AddComponentImmediate(entity, SlotRecordSecond{3.0f});
    EXPECT_NE(record->archetype, archetypeBefore) << "the add did not move the entity";
    EXPECT_EQ(record->versionAndAlive, versionWord) << "the move to another archetype wrote the version word";

    world.AddComponentImmediate(neighbor, SlotRecordSecond{4.0f});
    world.RemoveComponentImmediate<SlotRecordFirst>(entity);
    EXPECT_EQ(record->versionAndAlive, versionWord) << "a removal wrote the version word";
    EXPECT_TRUE(world.IsValid(entity));
    EXPECT_EQ(world.GetComponent<SlotRecordSecond>(entity)->Value, 3.0f);
}

// A version with bit 31 set has the low 31 bits of a live slot's version, and still names no entity.
TEST(WorldSlotRecord, AHandleWithBit31SetInItsVersionIsNotValidForALiveSlot)
{
    World world(nullptr);
    const EntityHandle entity = world.CreateEntity();
    const EntityHandle forged(entity.Index, entity.Version | EntityMetadata::kAliveBit);

    EXPECT_TRUE(world.IsValid(entity));
    EXPECT_FALSE(world.IsValid(forged));
}
} // namespace
