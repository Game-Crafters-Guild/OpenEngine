// GPUScene::RemoveInstances (batched removal) — HLOD prerequisite P1.
//
// The batched path must be observationally identical to N single-index
// RemoveInstance calls: same instance rows, same 40 B scatter-hot mirror, same
// free-slot set, same BatchRegistry counts, same live count. It must also fold
// duplicate indices, skip out-of-range / already-free indices, run the trailing
// trim exactly once, and evict a large cluster in linear time.

#include <gtest/gtest.h>

#include "Rendering/Core/BatchRegistry.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"

#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <numeric>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

GPUInstance MakeInstance(uint32_t materialIndex, uint32_t meshIndex, bool mirrored = false)
{
    GPUInstance instance{};
    instance.materialIndex = materialIndex;
    instance.meshIndex = meshIndex;
    instance.boundingRadius = 1.0f;
    if (mirrored)
        instance.flags |= kInstanceFlagMirrored;
    return instance;
}

// Every slot under the scan bound is live or free.
uint32_t FreeSlotCount(const std::unique_ptr<GPUScene>& scene)
{
    return scene->GetInstanceCount() - scene->GetLiveInstanceCount();
}

class GPUSceneRemoveInstancesTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        if (m_Device)
            m_Device->Shutdown();
    }

    std::unique_ptr<GPUScene> MakeScene(uint32_t maxInstances = 4096u)
    {
        auto scene = std::make_unique<GPUScene>(m_Device.get());
        EXPECT_TRUE(scene->Initialize(maxInstances, 256u));
        return scene;
    }

    // Deterministic filler: material/mesh cycle over a few batches so the
    // BatchRegistry has real multi-batch structure to keep in lockstep.
    static GPUInstance FillerInstance(uint32_t i)
    {
        return MakeInstance(1u + (i % 4u), 10u + (i % 3u), (i % 5u) == 0u);
    }

    // Assert two scenes are in an identical observable state.
    // Adds rows to both scenes last: call it at the end of a test.
    static void ExpectStateEqual(GPUScene& a, GPUScene& b)
    {
        ASSERT_EQ(a.GetInstanceCount(), b.GetInstanceCount()) << "allocated slot count (array size)";
        EXPECT_EQ(a.GetLiveInstanceCount(), b.GetLiveInstanceCount()) << "live count";

        const auto& ia = a.GetInstances();
        const auto& ib = b.GetInstances();
        ASSERT_EQ(ia.size(), ib.size());
        for (size_t i = 0; i < ia.size(); ++i)
            EXPECT_EQ(std::memcmp(&ia[i], &ib[i], sizeof(GPUInstance)), 0)
                << "instance row " << i << " differs";

        // Scatter-hot mirror: size-locked and byte-identical.
        const auto& sa = a.GetScatterHot();
        const auto& sb = b.GetScatterHot();
        ASSERT_EQ(sa.size(), sb.size());
        for (size_t i = 0; i < sa.size(); ++i)
            EXPECT_EQ(std::memcmp(&sa[i], &sb[i], sizeof(GPUInstanceScatterHot)), 0)
                << "scatter-hot row " << i << " differs";
        // Mirror stays a pure function of the instance rows.
        if (a.IsScatterHotEnabled())
        {
            ASSERT_EQ(sa.size(), ia.size());
            for (size_t i = 0; i < ia.size(); ++i)
            {
                const GPUInstanceScatterHot expected = MakeScatterHot(ia[i]);
                EXPECT_EQ(std::memcmp(&sa[i], &expected, sizeof(GPUInstanceScatterHot)), 0)
                    << "scatter-hot row " << i << " diverged from its instance";
            }
        }

        // BatchRegistry counts.
        EXPECT_EQ(a.GetBatchRegistry().Counts(), b.GetBatchRegistry().Counts())
            << "batch registry counts differ";

        // The same free set: as many adds as the scan bound take the same slots in both.
        const uint32_t adds = a.GetInstanceCount();
        for (uint32_t add = 0; add < adds; ++add)
            EXPECT_EQ(a.AddInstance(FillerInstance(add)), b.AddInstance(FillerInstance(add)))
                << "add " << add << " took a different slot";
    }

    std::unique_ptr<IDevice> m_Device;
};

// The core equivalence: RemoveInstances(span) == N single RemoveInstance calls.
TEST_F(GPUSceneRemoveInstancesTest, BatchEqualsNSingleRemoves)
{
    constexpr uint32_t kCount = 64u;
    // Remove a scattered mid-array subset (leaves live tails so the trim is a
    // no-op on some and cascades on others across the two paths identically).
    const std::vector<uint32_t> doomed = {3u, 5u, 6u, 20u, 21u, 22u, 40u, 63u, 62u, 61u};

    auto single = MakeScene();
    auto batch = MakeScene();
    for (uint32_t i = 0; i < kCount; ++i)
    {
        single->AddInstance(FillerInstance(i));
        batch->AddInstance(FillerInstance(i));
    }

    for (uint32_t idx : doomed)
        single->RemoveInstance(idx);
    batch->RemoveInstances(doomed);

    EXPECT_EQ(batch->GetLiveInstanceCount(), kCount - static_cast<uint32_t>(doomed.size()));
    ExpectStateEqual(*single, *batch);
}

// Span order must not matter: reversed span produces the same state.
TEST_F(GPUSceneRemoveInstancesTest, SpanOrderIndependent)
{
    constexpr uint32_t kCount = 32u;
    std::vector<uint32_t> a = {2u, 7u, 8u, 9u, 30u, 31u};
    std::vector<uint32_t> b(a.rbegin(), a.rend());

    auto s1 = MakeScene();
    auto s2 = MakeScene();
    for (uint32_t i = 0; i < kCount; ++i)
    {
        s1->AddInstance(FillerInstance(i));
        s2->AddInstance(FillerInstance(i));
    }
    s1->RemoveInstances(a);
    s2->RemoveInstances(b);
    ExpectStateEqual(*s1, *s2);
}

// Interleaved add / removeBatch / add: reused slots come from the free set and
// the state still matches the single-remove twin.
TEST_F(GPUSceneRemoveInstancesTest, InterleavedAddRemoveBatchAddReuse)
{
    auto single = MakeScene();
    auto batch = MakeScene();
    for (uint32_t i = 0; i < 16u; ++i)
    {
        single->AddInstance(FillerInstance(i));
        batch->AddInstance(FillerInstance(i));
    }

    const std::vector<uint32_t> doomed = {2u, 4u, 8u, 10u}; // mid-array → no trim
    for (uint32_t idx : doomed)
        single->RemoveInstance(idx);
    batch->RemoveInstances(doomed);

    // Re-add: both should recycle freed slots (array does not grow).
    const uint32_t sizeAfterRemove = batch->GetInstanceCount();
    for (uint32_t i = 0; i < doomed.size(); ++i)
    {
        single->AddInstance(FillerInstance(100u + i));
        batch->AddInstance(FillerInstance(100u + i));
    }
    EXPECT_EQ(batch->GetInstanceCount(), sizeAfterRemove) << "re-adds must recycle, not grow";
    EXPECT_EQ(FreeSlotCount(batch), 0u) << "all freed slots reused";
    ExpectStateEqual(*single, *batch);
}

// A slot listed twice in the span is removed exactly once.
TEST_F(GPUSceneRemoveInstancesTest, DuplicateIndexInSpanRemovedOnce)
{
    auto scene = MakeScene();
    const uint32_t a = scene->AddInstance(MakeInstance(6u, 60u));
    scene->AddInstance(MakeInstance(6u, 60u));
    const uint32_t liveBefore = scene->GetLiveInstanceCount();

    scene->RemoveInstances(std::vector<uint32_t>{a, a, a});

    EXPECT_EQ(scene->GetLiveInstanceCount(), liveBefore - 1u);
    EXPECT_EQ(scene->GetBatchRegistry().Counts().at(BatchRegistry::MakeKey(6u, 60u)).Total(), 1u)
        << "duplicate index must decrement the batch exactly once";
}

// Out-of-range and already-free indices are skipped; the one live index drops.
TEST_F(GPUSceneRemoveInstancesTest, OutOfRangeAndAlreadyFreeSkipped)
{
    auto scene = MakeScene();
    const uint32_t keep = scene->AddInstance(MakeInstance(1u, 10u));
    const uint32_t freed = scene->AddInstance(MakeInstance(2u, 20u));
    const uint32_t live = scene->AddInstance(MakeInstance(3u, 30u));
    // A trailing keeper so removing `live` tombstones it IN PLACE instead of the
    // trailing-trim collapsing its slot (freed is already-free and adjacent, so
    // without this the whole tail [freed,live] would trim away and reading
    // GetInstances()[live] below would be out of range).
    const uint32_t tail = scene->AddInstance(MakeInstance(4u, 40u));
    scene->RemoveInstance(freed); // now free (mid-array, not trimmed)
    const uint32_t liveBefore = scene->GetLiveInstanceCount();

    const std::vector<uint32_t> mixed = {0xFFFFFFFFu, live, freed, 999999u};
    scene->RemoveInstances(mixed);

    EXPECT_EQ(scene->GetLiveInstanceCount(), liveBefore - 1u) << "only `live` should drop";
    // `keep` and the trailing keeper untouched.
    EXPECT_EQ(scene->GetInstances()[keep].meshIndex, 10u);
    EXPECT_EQ(scene->GetInstances()[tail].meshIndex, 40u);
    // `live` tombstoned in place (kept mid-array by `tail`).
    EXPECT_EQ(scene->GetInstances()[live].meshIndex, 0xFFFFFFFFu);
}

// Removing the whole trailing run trims the array back; matches single twin.
TEST_F(GPUSceneRemoveInstancesTest, TrailingRunTrimsArray)
{
    constexpr uint32_t kCount = 24u;
    auto single = MakeScene();
    auto batch = MakeScene();
    for (uint32_t i = 0; i < kCount; ++i)
    {
        single->AddInstance(FillerInstance(i));
        batch->AddInstance(FillerInstance(i));
    }

    // Remove the entire tail [8, 24) — the array should shrink to 8.
    std::vector<uint32_t> tail(kCount - 8u);
    std::iota(tail.begin(), tail.end(), 8u);

    for (uint32_t idx : tail)
        single->RemoveInstance(idx);
    batch->RemoveInstances(tail);

    EXPECT_EQ(batch->GetInstanceCount(), 8u) << "trailing free suffix must be trimmed away";
    EXPECT_EQ(FreeSlotCount(batch), 0u) << "trimmed slots leave the free set";
    ExpectStateEqual(*single, *batch);
}

// A pre-existing free slot sitting just below the batch's trailing run must be
// absorbed by the single trailing-trim: free 6 first (mid-array, no trim), then
// batch-remove {5,7} — with 5,6,7 all free the trim strips the whole 5..7
// suffix, converging to size 5 and an empty free set, identical to the singles.
TEST_F(GPUSceneRemoveInstancesTest, TrailingTrimAbsorbsPreExistingFreeSlot)
{
    constexpr uint32_t kCount = 8u;
    auto single = MakeScene();
    auto batch = MakeScene();
    for (uint32_t i = 0; i < kCount; ++i)
    {
        single->AddInstance(FillerInstance(i));
        batch->AddInstance(FillerInstance(i));
    }

    // Pre-existing free slot 6 (mid-array: slot 7 still live → no trim yet).
    single->RemoveInstance(6u);
    batch->RemoveInstance(6u);
    ASSERT_EQ(batch->GetInstanceCount(), kCount);
    ASSERT_EQ(FreeSlotCount(batch), 1u);

    single->RemoveInstance(5u);
    single->RemoveInstance(7u);
    batch->RemoveInstances(std::vector<uint32_t>{5u, 7u});

    EXPECT_EQ(batch->GetInstanceCount(), 5u) << "trim strips the 5..7 suffix incl. pre-free 6";
    EXPECT_EQ(FreeSlotCount(batch), 0u);
    ExpectStateEqual(*single, *batch);
}

// Removing every instance in one batch empties the array and all mirrors.
TEST_F(GPUSceneRemoveInstancesTest, RemoveAllEmptiesEverything)
{
    constexpr uint32_t kCount = 40u;
    auto scene = MakeScene();
    std::vector<uint32_t> all(kCount);
    for (uint32_t i = 0; i < kCount; ++i)
        all[i] = scene->AddInstance(FillerInstance(i));

    scene->RemoveInstances(all);

    EXPECT_EQ(scene->GetInstanceCount(), 0u);
    EXPECT_EQ(scene->GetLiveInstanceCount(), 0u);
    EXPECT_EQ(FreeSlotCount(scene), 0u);
    EXPECT_TRUE(scene->GetScatterHot().empty());
    EXPECT_EQ(scene->GetBatchRegistry().BatchCount(), 0u);
}

// Perf smoke: a large single-call cluster eviction stays linear; a quadratic path
// runs many seconds at this scale. The bound is a regression tripwire, not a
// micro-benchmark.
TEST_F(GPUSceneRemoveInstancesTest, LargeBatchRemoveIsNotQuadratic)
{
    constexpr uint32_t kCount = 40000u;
    auto scene = MakeScene(kCount);
    std::vector<uint32_t> all(kCount);
    for (uint32_t i = 0; i < kCount; ++i)
        all[i] = scene->AddInstance(FillerInstance(i));

    const auto t0 = std::chrono::steady_clock::now();
    scene->RemoveInstances(all);
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();

    EXPECT_EQ(scene->GetInstanceCount(), 0u);
    EXPECT_EQ(scene->GetLiveInstanceCount(), 0u);
    EXPECT_LT(elapsedMs, 2000) << "batched removal of " << kCount
                               << " instances took " << elapsedMs
                               << " ms — smells like the O(M^2) std::find path";
}

// The release ring keeps the rows of the last 1,024 releases, oldest first, as they were before the
// tombstone. A cursor older than that, or older than a Shutdown(), reads false and visits nothing.
TEST_F(GPUSceneRemoveInstancesTest, ReleasedRowsOfTheLast1024ReleasesAreReadOldestFirst)
{
    constexpr uint32_t kRetainedReleases = 1024u;
    auto scene = MakeScene();
    const uint64_t firstCursor = scene->GetReleasedSlotCount();
    std::vector<GPUInstance> released;
    for (uint32_t i = 0; i <= kRetainedReleases; ++i)
    {
        GPUInstance row = MakeInstance(1u, 10u);
        row.flags = kInstanceFlagCastsShadows | (i << 16u);
        row.boundingRadius = 1.0f + static_cast<float>(i);
        row.boundingCenter = Vector3(static_cast<float>(i), 2.0f, 3.0f);
        row.materialIndex = 2u + i;
        row.skinPaletteOffset = 64u * i;
        const uint32_t slot = scene->AddInstance(row);
        released.push_back(scene->GetInstances()[slot]);
        scene->RemoveInstance(slot);
    }
    uint32_t visits = 0;
    const auto countVisit = [&visits](const GPUInstance&) { ++visits; };
    EXPECT_FALSE(scene->ForEachReleasedInstanceSince(firstCursor, countVisit));
    EXPECT_EQ(visits, 0u);

    const uint64_t end = scene->GetReleasedSlotCount();
    std::vector<GPUInstance> seen;
    EXPECT_TRUE(scene->ForEachReleasedInstanceSince(end - kRetainedReleases,
                                                    [&seen](const GPUInstance& row) { seen.push_back(row); }));
    ASSERT_EQ(seen.size(), kRetainedReleases);
    uint32_t mismatched = 0;
    for (uint32_t i = 0; i < kRetainedReleases; ++i)
    {
        // Release 0 is out of the ring. A released row keeps every field, its skin and its material too.
        if (std::memcmp(&seen[i], &released[i + 1u], sizeof(GPUInstance)) != 0)
            ++mismatched;
    }
    EXPECT_EQ(mismatched, 0u);

    visits = 0;
    scene->Shutdown();
    EXPECT_FALSE(scene->ForEachReleasedInstanceSince(end, countVisit));
    EXPECT_EQ(visits, 0u);
}

} // namespace
