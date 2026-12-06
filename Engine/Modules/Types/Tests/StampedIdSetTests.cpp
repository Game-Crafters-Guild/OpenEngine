#include "Types/StampedIdSet.h"

#include <gtest/gtest.h>

using GameEngine::StampedIdSet;
using GameEngine::uint32;

// An inserted id stays in the set until the next Clear, and an id never inserted is not in it.
TEST(StampedIdSetTest, ClearEndsEveryInsert)
{
    StampedIdSet ids;
    ids.Insert(3);
    ids.Insert(7);
    EXPECT_TRUE(ids.Contains(3));
    EXPECT_TRUE(ids.Contains(7));
    EXPECT_FALSE(ids.Contains(5));
    EXPECT_FALSE(ids.Contains(1000)) << "an id above the entries is not in the set";

    ids.Clear();
    EXPECT_FALSE(ids.Contains(3)) << "an Insert must not outlive the Clear after it";
    EXPECT_FALSE(ids.Contains(7));

    ids.Insert(5);
    EXPECT_TRUE(ids.Contains(5));
    EXPECT_FALSE(ids.Contains(3));
}

// The entries that a new highest id adds hold no stamp, so the growth adds no id below it.
TEST(StampedIdSetTest, ANewHighestIdAddsNoIdBelowIt)
{
    StampedIdSet ids;
    ids.Insert(2);
    ids.Clear();
    ids.Insert(64);
    EXPECT_TRUE(ids.Contains(64));
    for (uint32 id = 0; id < 64; ++id)
        EXPECT_FALSE(ids.Contains(id)) << "id " << id;
}
