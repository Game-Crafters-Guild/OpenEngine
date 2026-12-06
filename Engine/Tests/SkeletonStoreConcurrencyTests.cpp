// SkeletonStore lookups beside concurrent creates. A scene load creates skeletons on job workers while
// other workers look up skeletons and runtimes that already exist.

#include <gtest/gtest.h>

#include "ECSModules/Rendering/SkeletonStore.h"

#include <atomic>
#include <cstdint>
#include <latch>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine::Engine::Renderer;

namespace
{
constexpr int kCreatorThreads = 4;
constexpr int kReaderThreads = 4;
constexpr uint32_t kCreatesPerThread = 256;
constexpr uint32_t kExistingCount = 64;
constexpr uint32_t kPreReclaimedCount = 32;
constexpr uint32_t kInitialPerCreator = 16;
constexpr uint32_t kReleaseTestJointCount = 4;
constexpr size_t kReleaseTestPaletteFloats = static_cast<size_t>(kReleaseTestJointCount) * 16;

// One reader thread: calls readAll() until the creators stop it, and counts its passes.
template <typename ReadAll>
void ReadUntilCreatesEnd(std::latch& start, const std::atomic<bool>& creating, std::atomic<std::int64_t>& passes,
                         ReadAll& readAll)
{
    start.arrive_and_wait();
    while (creating.load(std::memory_order_acquire))
    {
        readAll();
        passes.fetch_add(1, std::memory_order_relaxed);
    }
}

// Starts every thread at once, runs createOne(thread, i) kCreatesPerThread times on each creator thread and
// readAll() on each reader thread until the creators are done and a reader made a pass. Returns the number of
// readAll() calls.
template <typename CreateOne, typename ReadAll>
std::int64_t RunCreatesBesideReads(CreateOne createOne, ReadAll readAll)
{
    std::latch start(kCreatorThreads + kReaderThreads);
    std::atomic<bool> creating{true};
    std::atomic<std::int64_t> passes{0};
    std::vector<std::thread> threads;
    for (int reader = 0; reader < kReaderThreads; ++reader)
        threads.emplace_back([&] { ReadUntilCreatesEnd(start, creating, passes, readAll); });
    std::vector<std::thread> creators;
    for (int creator = 0; creator < kCreatorThreads; ++creator)
        creators.emplace_back([&, creator]
        {
            start.arrive_and_wait();
            for (uint32_t i = 0; i < kCreatesPerThread; ++i)
                createOne(creator, i);
        });
    for (std::thread& thread : creators)
        thread.join();
    // A reader that a loaded machine held off for every create still makes its pass before the stop.
    while (passes.load(std::memory_order_relaxed) == 0)
        std::this_thread::yield();
    creating.store(false, std::memory_order_release);
    for (std::thread& thread : threads)
        thread.join();
    return passes.load();
}

// One reader's pass: the number of `ids` that Get does not return with the bone count in `boneCounts`.
std::int64_t CountWrongExistingSkeletons(SkeletonStore& store, const std::vector<uint32_t>& ids,
                                         const std::vector<uint32_t>& boneCounts)
{
    std::int64_t wrong = 0;
    for (size_t k = 0; k < ids.size(); ++k)
    {
        const SkeletonData* skeleton = store.Get(ids[k]);
        if (skeleton == nullptr || skeleton->BoneCount != boneCounts[k])
            ++wrong;
    }
    return wrong;
}

// One thread of a load: creates skeletons, reads each one back at once and adds its id to `created`.
// Returns the number of skeletons that Get did not return whole.
std::int64_t CreateAndReadBack(SkeletonStore& store, uint32_t threadIndex, std::vector<uint32_t>& created)
{
    std::int64_t wrong = 0;
    for (uint32_t i = 0; i < kCreatesPerThread; ++i)
    {
        const uint32_t bones = 1 + (threadIndex * 7 + i) % 13;
        const uint32_t id = store.CreateSkeleton(bones);
        const SkeletonData* skeleton = store.Get(id);
        if (skeleton == nullptr || skeleton->BoneCount != bones || skeleton->Parent.size() != bones)
            ++wrong;
        created.push_back(id);
    }
    return wrong;
}

// One reader's pass: the number of `existing` runtimes that are missing, not built or not of `skeletonId`, plus
// the published runtimes of `skeletonId` (also new ones) that are not built.
std::int64_t CountWrongRuntimes(SkeletonStore& store, const std::vector<uint32_t>& existing, uint32_t skeletonId)
{
    std::int64_t wrong = 0;
    for (const uint32_t runtimeId : existing)
    {
        const SkeletonRuntimeState* runtime = store.GetRuntime(runtimeId);
        if (runtime == nullptr || runtime->CompactSkinMatrices.size() != 32
            || store.GetRuntimeSkeletonId(runtimeId) != skeletonId)
            ++wrong;
    }
    for (uint32_t runtimeId = 1; runtimeId <= store.GetRuntimeHighWaterMark(); ++runtimeId)
    {
        if (store.GetRuntimeSkeletonId(runtimeId) != skeletonId)
            continue; // another test's runtime, or a slot that is not published yet
        const SkeletonRuntimeState* runtime = store.GetRuntime(runtimeId);
        if (runtime == nullptr || runtime->CompactSkinMatrices.size() != 32)
            ++wrong;
    }
    return wrong;
}
// One reader's pass beside concurrent releases and creates: verifies every live
// initial runtime keeps its expected generation and intact palette, and every live
// runtime of `skeletonId` exposes an initialized palette.
std::int64_t CountWrongRuntimesBesideRelease(SkeletonStore& store,
                                             const std::vector<uint32_t>& initialIds,
                                             const std::vector<uint64_t>& initialGenerations,
                                             uint32_t skeletonId,
                                             uint64_t minimumGeneration)
{
    std::int64_t wrong = 0;
    for (size_t index = 0; index < initialIds.size(); ++index)
    {
        const uint32_t runtimeId = initialIds[index];
        const uint64_t generation = store.GetRuntimeGeneration(runtimeId);
        if (generation != 0 && generation != initialGenerations[index])
            ++wrong;
        const SkeletonRuntimeState* runtime = store.GetRuntime(runtimeId);
        if (runtime != nullptr)
        {
            if (runtime->CompactSkinMatrices.size() != kReleaseTestPaletteFloats
                || runtime->CompactSkinMatrices[0] != 1.0f)
                ++wrong;
        }
        (void)store.GetRuntimeRefCount(runtimeId);
    }

    const size_t highWater = store.GetRuntimeHighWaterMark();
    for (uint32_t runtimeId = 1; runtimeId <= highWater; ++runtimeId)
    {
        if (store.GetRuntimeSkeletonId(runtimeId) != skeletonId)
            continue;
        const uint64_t generation = store.GetRuntimeGeneration(runtimeId);
        if (generation != 0 && generation < minimumGeneration)
            ++wrong;
        const SkeletonRuntimeState* runtime = store.GetRuntime(runtimeId);
        if (runtime != nullptr)
        {
            if (runtime->CompactSkinMatrices.size() != kReleaseTestPaletteFloats
                || runtime->CompactSkinMatrices[0] != 1.0f)
                ++wrong;
        }
    }
    return wrong;
}

// One writer step: retires its slice of initial runtimes with generation checks,
// creates a new runtime (reusing pre-reclaimed free slots first), and retires half.
std::int64_t RunReleaseAndCreateStep(SkeletonStore& store,
                                     uint32_t skeletonId,
                                     int creatorIndex,
                                     uint32_t stepIndex,
                                     const std::vector<uint32_t>& initialIds,
                                     const std::vector<uint64_t>& initialGenerations,
                                     std::vector<uint32_t>& keptRuntimes)
{
    std::int64_t errors = 0;
    if (stepIndex < kInitialPerCreator)
    {
        const size_t slotIndex = static_cast<size_t>(creatorIndex) * kInitialPerCreator + stepIndex;
        const uint32_t runtimeId = initialIds[slotIndex];
        const uint64_t generation = initialGenerations[slotIndex];
        if (store.ReleaseRuntime(runtimeId, generation + 1))
            ++errors;
        if (!store.ReleaseRuntime(runtimeId, generation))
            ++errors;
        if (store.ReleaseRuntime(runtimeId, generation))
            ++errors;
    }

    const uint32_t createdId = store.CreateRuntime(skeletonId);
    if (createdId == 0)
        return errors + 1;
    const uint64_t createdGeneration = store.GetRuntimeGeneration(createdId);
    if (createdGeneration == 0)
        ++errors;

    if ((stepIndex & 1u) == 0u)
    {
        if (!store.ReleaseRuntime(createdId, createdGeneration))
            ++errors;
    }
    else
    {
        keptRuntimes.push_back(createdId);
    }
    return errors;
}
} // namespace

// Get of an existing skeleton returns that skeleton while other threads create skeletons.
TEST(SkeletonStoreConcurrency, GetFindsExistingSkeletonsWhileOtherThreadsCreate)
{
    auto& store = SkeletonStore::Instance();
    std::vector<uint32_t> ids;
    std::vector<uint32_t> boneCounts;
    for (uint32_t k = 0; k < kExistingCount; ++k)
    {
        boneCounts.push_back(1 + k % 8);
        ids.push_back(store.CreateSkeleton(boneCounts.back()));
    }
    const uint32_t countBefore = store.GetCount();

    std::atomic<std::int64_t> wrong{0};
    const std::int64_t passes = RunCreatesBesideReads(
        [&store](int, uint32_t) { store.CreateSkeleton(2); },
        [&] { wrong.fetch_add(CountWrongExistingSkeletons(store, ids, boneCounts), std::memory_order_relaxed); });

    RecordProperty("readerPasses", std::to_string(passes));
    EXPECT_GT(passes, 0);
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_EQ(store.GetCount(), countBefore + kCreatorThreads * kCreatesPerThread);
}

// A load's shape: each thread reads back the skeleton it just created while other threads create theirs.
TEST(SkeletonStoreConcurrency, CreatorFindsItsNewSkeletonBesideOtherCreators)
{
    auto& store = SkeletonStore::Instance();
    constexpr int kThreads = kCreatorThreads + kReaderThreads;
    std::vector<std::vector<uint32_t>> created(kThreads);
    std::atomic<std::int64_t> wrong{0};
    std::latch start(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back([&, t]
        {
            start.arrive_and_wait();
            const std::int64_t wrongHere =
                CreateAndReadBack(store, static_cast<uint32_t>(t), created[static_cast<size_t>(t)]);
            wrong.fetch_add(wrongHere, std::memory_order_relaxed);
        });
    for (std::thread& thread : threads)
        thread.join();

    std::set<uint32_t> distinct;
    for (const std::vector<uint32_t>& perThread : created)
        distinct.insert(perThread.begin(), perThread.end());
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_EQ(distinct.size(), static_cast<size_t>(kThreads) * kCreatesPerThread);
    EXPECT_EQ(distinct.count(0u), 0u);
}

// GetRuntime and GetRuntimeSkeletonId of an existing runtime stay correct while other threads create runtimes,
// and a reader that sees a new runtime sees it built.
TEST(SkeletonStoreConcurrency, GetRuntimeFindsExistingRuntimesWhileOtherThreadsCreate)
{
    auto& store = SkeletonStore::Instance();
    const uint32_t skeletonId = store.CreateSkeleton(2);
    store.Get(skeletonId)->SkinJointCount = 2;
    std::vector<uint32_t> existing;
    for (uint32_t k = 0; k < kExistingCount; ++k)
        existing.push_back(store.CreateRuntime(skeletonId));

    std::vector<std::vector<uint32_t>> created(kCreatorThreads);
    std::atomic<std::int64_t> wrong{0};
    const std::int64_t passes = RunCreatesBesideReads(
        [&](int creator, uint32_t) { created[static_cast<size_t>(creator)].push_back(store.CreateRuntime(skeletonId)); },
        [&] { wrong.fetch_add(CountWrongRuntimes(store, existing, skeletonId), std::memory_order_relaxed); });

    RecordProperty("readerPasses", std::to_string(passes));
    EXPECT_GT(passes, 0);
    EXPECT_EQ(wrong.load(), 0);
    for (const std::vector<uint32_t>& perThread : created)
        for (const uint32_t runtimeId : perThread)
            store.ReleaseRuntime(runtimeId);
    for (const uint32_t runtimeId : existing)
        store.ReleaseRuntime(runtimeId);
    store.ReclaimRetiredRuntimes();
}

// Lock-free GetRuntime and GetRuntimeGeneration remain race-free and observe intact palettes
// while other threads release runtimes and create new ones (from both the free list and growth).
TEST(SkeletonStoreConcurrency, GetRuntimeAndGenerationStaySafeBesideConcurrentReleaseAndCreate)
{
    auto& store = SkeletonStore::Instance();
    const uint32_t skeletonId = store.CreateSkeleton(kReleaseTestJointCount);
    store.Get(skeletonId)->SkinJointCount = kReleaseTestJointCount;

    // Populate the free list before readers start so CreateRuntime exercises slot reuse.
    std::vector<uint32_t> preReclaimed;
    preReclaimed.reserve(kPreReclaimedCount);
    for (uint32_t count = 0; count < kPreReclaimedCount; ++count)
        preReclaimed.push_back(store.CreateRuntime(skeletonId));
    for (const uint32_t runtimeId : preReclaimed)
        store.ReleaseRuntime(runtimeId);
    store.ReclaimRetiredRuntimes();

    const uint64_t minimumGeneration = store.GetRuntimeCreateEpoch() + 1;
    const size_t initialCount = static_cast<size_t>(kCreatorThreads) * kInitialPerCreator;
    std::vector<uint32_t> initialIds;
    std::vector<uint64_t> initialGenerations;
    initialIds.reserve(initialCount);
    initialGenerations.reserve(initialCount);
    for (size_t count = 0; count < initialCount; ++count)
    {
        const uint32_t runtimeId = store.CreateRuntime(skeletonId);
        ASSERT_NE(runtimeId, 0u);
        initialIds.push_back(runtimeId);
        initialGenerations.push_back(store.GetRuntimeGeneration(runtimeId));
    }

    std::vector<std::vector<uint32_t>> kept(kCreatorThreads);
    std::atomic<std::int64_t> wrong{0};
    std::atomic<std::int64_t> writerErrors{0};
    const std::int64_t passes = RunCreatesBesideReads(
        [&store, skeletonId, &initialIds, &initialGenerations, &kept, &writerErrors](int creatorIndex, uint32_t stepIndex)
        {
            const std::int64_t stepErrors = RunReleaseAndCreateStep(
                store, skeletonId, creatorIndex, stepIndex, initialIds, initialGenerations,
                kept[static_cast<size_t>(creatorIndex)]);
            writerErrors.fetch_add(stepErrors, std::memory_order_relaxed);
        },
        [&store, &initialIds, &initialGenerations, skeletonId, minimumGeneration, &wrong]()
        {
            const std::int64_t passWrong = CountWrongRuntimesBesideRelease(
                store, initialIds, initialGenerations, skeletonId, minimumGeneration);
            wrong.fetch_add(passWrong, std::memory_order_relaxed);
        });

    RecordProperty("readerPasses", std::to_string(passes));
    EXPECT_GT(passes, 0);
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_EQ(writerErrors.load(), 0);

    for (const std::vector<uint32_t>& perThread : kept)
        for (const uint32_t runtimeId : perThread)
            store.ReleaseRuntime(runtimeId);
    store.ReclaimRetiredRuntimes();
}
