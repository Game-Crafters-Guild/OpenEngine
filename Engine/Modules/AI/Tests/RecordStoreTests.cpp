#include "AI/RecordStore.h"
#include "Mathematics/WorldPosition.h"

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

// 17/1024 m lies between two 32-bit values 300 km out, where a 32-bit value steps by 31.25 mm.
constexpr float64 kFarFromOrigin = 300000.0;
constexpr float64 kBetweenValues = 17.0 / 1024.0;

AI::RecordStore::Sighting SeenAt(uint64 subject, const Mathematics::WorldPosition& position)
{
    AI::RecordStore::Sighting sighting;
    sighting.Subject = subject;
    sighting.Position = position;
    return sighting;
}

AI::RecordStore::Sighting At(uint64 subject, float32 x)
{
    return SeenAt(subject, Mathematics::WorldPosition{x, 0.0, 0.0});
}

} // namespace

TEST(RecordStoreTests, ObserveUpdatesTheSubjectAndKeepsFirstSeen)
{
    AI::RecordStore store;
    store.Observe(At(7, 1.0f), 3);
    store.Observe(At(7, 5.0f), 9);

    ASSERT_EQ(store.GetCount(), 1u);
    const uint32 index = store.Find(7);
    ASSERT_NE(index, AI::RecordStore::kNoRecord);
    EXPECT_EQ(store.GetFirstSeen()[index], 3u);
    EXPECT_EQ(store.GetLastSeen()[index], 9u);
    EXPECT_EQ(store.GetPositions()[index].X, 5.0);
}

// Two subjects that differ only above bit 31 keep a record each, and the record keeps all 64 bits
// of its subject and its owner.
TEST(RecordStoreTests, ObserveKeepsSixtyFourBitSubjectsAndOwners)
{
    constexpr uint64 kLow = 7;
    constexpr uint64 kHigh = (uint64{1} << 32) | kLow;
    constexpr uint64 kOwner = ~uint64{0};
    AI::RecordStore::Sighting high = At(kHigh, 1.0f);
    high.Owner = kOwner;
    AI::RecordStore store;
    store.Observe(At(kLow, 0.0f), 3);
    store.Observe(high, 3);

    ASSERT_EQ(store.GetCount(), 2u);
    const uint32 index = store.Find(kHigh);
    ASSERT_NE(index, AI::RecordStore::kNoRecord);
    EXPECT_NE(index, store.Find(kLow));
    EXPECT_EQ(store.GetSubjects()[index], kHigh);
    EXPECT_EQ(store.GetOwners()[index], kOwner);
}

// At capacity 2, subject 3 replaces the record seen longest ago; between two records seen on one
// tick, the lower subject id goes.
TEST(RecordStoreTests, FullStoreReplacesTheOldestRecord)
{
    AI::RecordStore store;
    store.Capacity = 2;
    store.Observe(At(1, 0.0f), 5);
    store.Observe(At(2, 0.0f), 4);
    store.Observe(At(3, 0.0f), 6);
    EXPECT_EQ(store.GetCount(), 2u);
    EXPECT_EQ(store.Find(2), AI::RecordStore::kNoRecord);

    AI::RecordStore tied;
    tied.Capacity = 2;
    tied.Observe(At(9, 0.0f), 1);
    tied.Observe(At(8, 0.0f), 1);
    tied.Observe(At(7, 0.0f), 2);
    EXPECT_EQ(tied.Find(8), AI::RecordStore::kNoRecord);
    EXPECT_NE(tied.Find(9), AI::RecordStore::kNoRecord);
    EXPECT_NE(tied.Find(7), AI::RecordStore::kNoRecord);
}

TEST(RecordStoreTests, ForgetRemovesRecordsOlderThanTheForgetAge)
{
    AI::RecordStore store;
    store.ForgetTicks = 10;
    store.Observe(At(1, 0.0f), 0);
    store.Observe(At(2, 0.0f), 5);
    store.Forget(10);
    EXPECT_EQ(store.GetCount(), 2u);
    store.Forget(11);
    EXPECT_EQ(store.Find(1), AI::RecordStore::kNoRecord);
    EXPECT_NE(store.Find(2), AI::RecordStore::kNoRecord);
}

// The sensor sees 10 m around the origin on tick 8 and renews subject 1 only: subject 2 inside the
// area goes, subject 3 outside it stays. With ClearOnSight off, nothing goes.
TEST(RecordStoreTests, ClearSeenAreaRemovesUnrenewedRecordsInTheArea)
{
    AI::RecordStore store;
    store.Observe(At(1, 2.0f), 4);
    store.Observe(At(2, 5.0f), 4);
    store.Observe(At(3, 20.0f), 4);
    store.Observe(At(1, 3.0f), 8);
    store.ClearSeenArea(Mathematics::WorldPosition{}, 10.0f, 8);

    EXPECT_EQ(store.GetCount(), 2u);
    EXPECT_NE(store.Find(1), AI::RecordStore::kNoRecord);
    EXPECT_EQ(store.Find(2), AI::RecordStore::kNoRecord);
    EXPECT_NE(store.Find(3), AI::RecordStore::kNoRecord);

    store.ClearOnSight = false;
    store.ClearSeenArea(Mathematics::WorldPosition{20.0, 0.0, 0.0}, 10.0f, 9);
    EXPECT_EQ(store.GetCount(), 2u);
}

// A sighting between two 32-bit values keeps its position to the bit: 300 km out, a 32-bit value
// steps by 31.25 mm.
TEST(RecordStoreTests, ASightingKeepsItsExactPositionAtTheOriginAnd300KilometersOut)
{
    for (const float64 base : {0.0, kFarFromOrigin})
    {
        const Mathematics::WorldPosition seen{base + kBetweenValues, base + 2.0 * kBetweenValues, base - kBetweenValues};
        AI::RecordStore store;
        store.Observe(SeenAt(1, seen), 1);
        ASSERT_EQ(store.GetCount(), 1u);
        EXPECT_EQ(store.GetPositions()[0], seen) << "base " << base;
    }
}

// The sensor sees 5 m around a center between two 32-bit values: the record 5.00 m from the center
// goes and the record 5.02 m from it stays, at the origin and 300 km out.
TEST(RecordStoreTests, ClearSeenAreaKeepsItsEdgeAtTheOriginAnd300KilometersOut)
{
    for (const float64 base : {0.0, kFarFromOrigin})
    {
        const Mathematics::WorldPosition center{base + kBetweenValues, base, base};
        AI::RecordStore store;
        store.Observe(SeenAt(1, center + Mathematics::Vector3(5.0f, 0.0f, 0.0f)), 4);
        store.Observe(SeenAt(2, center + Mathematics::Vector3(5.02f, 0.0f, 0.0f)), 4);
        store.ClearSeenArea(center, 5.0f, 8);
        EXPECT_EQ(store.Find(1), AI::RecordStore::kNoRecord) << "base " << base;
        EXPECT_NE(store.Find(2), AI::RecordStore::kNoRecord) << "base " << base;
    }
}
