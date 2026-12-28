#include <gtest/gtest.h>

#include "ECSModules/Rendering/Systems/KeyedWorldSubmissions.h"

#include <algorithm>
#include <random>
#include <tuple>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{

WorldSubmissionRecord MakeRecord(uint32 instance, uint32 view)
{
    WorldSubmissionRecord record{};
    record.instanceIndex = instance;
    record.viewId = Rendering::ViewId{view};
    record.renderLayerMask = GameEngine::Rendering::RenderLayerMask{instance * 7u + view};
    return record;
}

using Key = std::tuple<uint32, uint64, uint32>;

// The records' identities in the order the set holds them.
std::vector<Key> InOrder(std::span<const WorldSubmissionRecord> records)
{
    std::vector<Key> keys;
    for (const auto& record : records)
        keys.emplace_back(record.instanceIndex, static_cast<uint64>(record.viewId), record.renderLayerMask.Bits);
    return keys;
}

} // namespace

// Erasing instances removes exactly their records, whatever positions they held,
// and keeps every other record in the order it was appended: a random sequence of
// appends and batched erases matches a plain ordered reference at every step.
TEST(KeyedWorldSubmissions, RandomAppendsAndErasesKeepTheSurvivorsOrder)
{
    KeyedWorldSubmissions set;
    std::vector<WorldSubmissionRecord> reference;
    std::mt19937 rng(1234u);
    std::uniform_int_distribution<uint32> instanceOf(0u, 63u);
    std::uniform_int_distribution<uint32> viewsOf(1u, 4u);
    std::uniform_int_distribution<int> opOf(0, 2);

    for (int step = 0; step < 4000; ++step)
    {
        if (opOf(rng) == 0)
        {
            const std::vector<uint32> erased = {instanceOf(rng), instanceOf(rng), instanceOf(rng)};
            set.Erase(erased);
            std::erase_if(reference, [&](const WorldSubmissionRecord& record)
                          { return std::find(erased.begin(), erased.end(), record.instanceIndex) != erased.end(); });
        }
        else
        {
            const uint32 instance = instanceOf(rng);
            const uint32 views = viewsOf(rng);
            for (uint32 view = 0; view < views; ++view)
            {
                set.Append(MakeRecord(instance, view));
                reference.push_back(MakeRecord(instance, view));
            }
        }
        ASSERT_EQ(InOrder(set.Records()), InOrder(reference)) << "diverged at step " << step;
    }
}

TEST(KeyedWorldSubmissions, ClearForgetsEveryInstance)
{
    KeyedWorldSubmissions set;
    set.Append(MakeRecord(3, 0));
    set.Append(MakeRecord(3, 1));
    set.Append(MakeRecord(9, 0));
    set.Clear();
    EXPECT_EQ(set.Size(), 0u);
    const uint32 three[] = {3u};
    set.Erase(three);
    set.Append(MakeRecord(9, 2));
    ASSERT_EQ(set.Size(), 1u);
    EXPECT_EQ(set.Records()[0].instanceIndex, 9u);
}

// The revision names the records as they are: it holds while nothing edits the set,
// moves on every edit that changes a record, and no two sets share one.
TEST(KeyedWorldSubmissions, PublishMovesTheRevisionOnEveryEditAndOnlyThen)
{
    KeyedWorldSubmissions set;
    set.Append(MakeRecord(3, 0));
    const uint64 first = set.Publish();
    EXPECT_NE(first, 0u);
    EXPECT_EQ(set.Publish(), first) << "no edit, same revision";

    const uint32 absent[] = {42u};
    set.Erase(absent);
    EXPECT_EQ(set.Publish(), first) << "an erase that removes nothing is not an edit";

    set.Append(MakeRecord(5, 0));
    const uint64 afterAppend = set.Publish();
    EXPECT_NE(afterAppend, first);

    const uint32 five[] = {5u};
    set.Erase(five);
    const uint64 afterErase = set.Publish();
    EXPECT_NE(afterErase, afterAppend);
    EXPECT_NE(afterErase, first) << "the same records after two edits still get a new revision";

    set.Clear();
    EXPECT_NE(set.Publish(), afterErase);

    KeyedWorldSubmissions other;
    other.Append(MakeRecord(3, 0));
    EXPECT_NE(other.Publish(), set.Publish()) << "two sets never share a revision";
}

namespace
{
// `previous` with each erased record taken out (the first equal one) and the appended records added.
std::vector<Key> ApplyDelta(std::vector<Key> previous, const KeyedWorldSubmissions::Delta& delta)
{
    for (const Key& erased : InOrder(delta.Erased))
    {
        const auto it = std::find(previous.begin(), previous.end(), erased);
        if (it == previous.end())
            return {};
        previous.erase(it);
    }
    for (const Key& appended : InOrder(delta.Appended))
        previous.push_back(appended);
    return previous;
}
} // namespace

// Each publish names the edits since the one before: the records of the base revision,
// less the erased records and with the appended records after them, are the records
// of the new revision, in order, for random rounds of erases followed by appends.
TEST(KeyedWorldSubmissions, PublishedDeltaRebuildsTheSetFromItsBase)
{
    KeyedWorldSubmissions set;
    std::mt19937 rng(77u);
    std::uniform_int_distribution<uint32> instanceOf(0u, 63u);
    std::uniform_int_distribution<uint32> countOf(0u, 4u);

    for (uint32 instance = 0; instance < 48u; ++instance)
        set.Append(MakeRecord(instance, instance % 3u));
    uint64 revision = set.Publish();
    EXPECT_EQ(set.Published().BaseRevision, 0u) << "the first publish names no base";
    std::vector<Key> held = InOrder(set.Records());

    for (int round = 0; round < 500; ++round)
    {
        std::vector<uint32> erased;
        for (uint32 i = countOf(rng); i > 0; --i)
            erased.push_back(instanceOf(rng));
        set.Erase(erased);
        for (uint32 i = countOf(rng); i > 0; --i)
        {
            const uint32 instance = instanceOf(rng);
            set.Append(MakeRecord(instance, instance % 3u));
        }

        const uint64 next = set.Publish();
        const KeyedWorldSubmissions::Delta delta = set.Published();
        EXPECT_EQ(delta.Revision, next);
        if (next == revision)
        {
            EXPECT_EQ(delta.BaseRevision, revision) << "a round with no edit is an empty delta, round " << round;
            EXPECT_TRUE(delta.Erased.empty());
            EXPECT_TRUE(delta.Appended.empty());
        }
        else
        {
            ASSERT_EQ(delta.BaseRevision, revision) << "round " << round;
            ASSERT_EQ(ApplyDelta(held, delta), InOrder(set.Records())) << "round " << round;
        }
        revision = next;
        held = InOrder(set.Records());
    }
}

// A Clear, and an erase that follows an append in one round, leave no journal: the
// next publish names no base, and the one after it names a base again.
TEST(KeyedWorldSubmissions, AClearOrAnEraseAfterAnAppendPublishesNoBase)
{
    KeyedWorldSubmissions set;
    set.Append(MakeRecord(1, 0));
    set.Append(MakeRecord(2, 0));
    set.Publish();

    set.Clear();
    set.Append(MakeRecord(3, 0));
    set.Publish();
    EXPECT_EQ(set.Published().BaseRevision, 0u) << "a Clear";
    EXPECT_TRUE(set.Published().Erased.empty());
    EXPECT_TRUE(set.Published().Appended.empty());

    set.Append(MakeRecord(4, 0));
    const uint32 three[] = {3u};
    set.Erase(three);
    set.Publish();
    EXPECT_EQ(set.Published().BaseRevision, 0u) << "an erase after an append";

    const uint64 base = set.Publish();
    set.Erase(std::span<const uint32>(three));
    const uint32 four[] = {4u};
    set.Erase(four);
    set.Append(MakeRecord(5, 1));
    set.Publish();
    EXPECT_EQ(set.Published().BaseRevision, base) << "erases then appends keep the journal";
    EXPECT_EQ(set.Published().Erased.size(), 1u);
    EXPECT_EQ(set.Published().Appended.size(), 1u);
}
