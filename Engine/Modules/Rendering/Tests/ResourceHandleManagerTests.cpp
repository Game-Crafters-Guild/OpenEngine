// The global resource managers resolve a handle to the pointer they STORE, without a lock.
//
// Each manager keeps its pointers in a ResourceHandleTable. Command recording resolves handles on several threads for
// each draw, while asset uploads create and destroy resources: registration reaches IDevice::CreateTexture from ECS
// extraction workers via TextureService::GetOrUpload.
//
// These pin three things: the API shape (the managers return a value, never a pointer into their storage), the
// lookup beside a held lock, and the concurrent contract (a live handle always resolves to exactly the pointer that
// was registered, and an ended handle never resolves to the object that got its slot).
//
// Deliberately CPU-only: the managers are header-only, so no device and no GPU work.

#include "Rendering/Core/BufferManager.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineManager.h"
#include "Rendering/Core/ResourceHandleTable.h"
#include "Rendering/Core/SamplerManager.h"
#include "Rendering/Core/TextureManager.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;

namespace GameEngine::Rendering
{
struct ResourceHandleTableTestAccess
{
    template <typename HandleT>
    static std::unique_lock<std::mutex> HoldLock(ResourceHandleTable<HandleT>& table)
    {
        return std::unique_lock(table.m_Mutex);
    }

    // Get, with `edit` run where another thread can come between its two steps.
    template <typename HandleT, typename Edit>
    static void* GetWithEditInside(const ResourceHandleTable<HandleT>& table, HandleT handle, Edit&& edit)
    {
        const auto* slot = table.FindLiveSlot(handle);
        edit();
        return slot ? table.ReadObject(*slot, handle) : nullptr;
    }
};
} // namespace GameEngine::Rendering

namespace
{
// Distinct, stable addresses to register. The managers store the pointer opaquely
// and never dereference it, so any unique address works as a payload identity.
std::vector<std::uint8_t> MakePayloadStorage(size_t count)
{
    return std::vector<std::uint8_t>(count, 0u);
}

// Enough registrations to add several storage blocks.
constexpr size_t kGrowthRegistrations = 4096;

// A slot retires after Detail::kGenerationMask create/destroy cycles, so four
// whole generation ranges exercise four successive retirements.
constexpr uint32_t kReuseCycles = 4 * static_cast<uint32_t>(Detail::kGenerationMask);

class ResourceHandleManagerTest : public ::testing::Test
{
protected:
    void SetUp() override { ClearAll(); }
    void TearDown() override { ClearAll(); }

private:
    static void ClearAll()
    {
        TextureManager::Instance().Clear();
        BufferManager::Instance().Clear();
        PipelineManager::Instance().Clear();
        SamplerManager::Instance().Clear();
    }
};
} // namespace

// --- Shape -------------------------------------------------------------------

// Reintroducing void** anywhere in this family fails the build here.
TEST_F(ResourceHandleManagerTest, ManagersResolveToAValueNotAnInteriorPointer)
{
    static_assert(std::is_same_v<decltype(TextureManager::Instance().GetTexture(TextureHandle{})), void*>,
                  "TextureManager::GetTexture must return the stored pointer by value");
    static_assert(std::is_same_v<decltype(BufferManager::Instance().GetBuffer(BufferHandle{})), void*>,
                  "BufferManager::GetBuffer must return the stored pointer by value");
    static_assert(std::is_same_v<decltype(PipelineManager::Instance().GetPipeline(PipelineHandle{})), void*>,
                  "PipelineManager::GetPipeline must return the stored pointer by value");
    static_assert(std::is_same_v<decltype(SamplerManager::Instance().GetSampler(SamplerHandle{})), void*>,
                  "SamplerManager::GetSampler must return the stored pointer by value");

    static_assert(std::is_same_v<decltype(GetTexture(TextureHandle{})), void*>,
                  "free GetTexture must return the stored pointer by value");
    static_assert(std::is_same_v<decltype(GetBuffer(BufferHandle{})), void*>,
                  "free GetBuffer must return the stored pointer by value");
    static_assert(std::is_same_v<decltype(GetPipeline(PipelineHandle{})), void*>,
                  "free GetPipeline must return the stored pointer by value");
    static_assert(std::is_same_v<decltype(GetSampler(SamplerHandle{})), void*>,
                  "free GetSampler must return the stored pointer by value");

    SUCCEED();
}

// --- Behaviour ---------------------------------------------------------------

// The resolved value is the registered payload, before and after the storage grows.
TEST_F(ResourceHandleManagerTest, ResolvedValueSurvivesReallocatingGrowth)
{
    auto payloads = MakePayloadStorage(kGrowthRegistrations + 1);
    void* const tracked = &payloads[0];

    const TextureHandle texture = CreateTexture(tracked);
    const BufferHandle buffer = CreateBuffer(tracked);
    const PipelineHandle pipeline = CreatePipeline(tracked);
    const SamplerHandle sampler = SamplerManager::Instance().CreateSampler(tracked);

    ASSERT_EQ(GetTexture(texture), tracked);
    ASSERT_EQ(GetBuffer(buffer), tracked);
    ASSERT_EQ(GetPipeline(pipeline), tracked);
    ASSERT_EQ(GetSampler(sampler), tracked);

    for (size_t i = 1; i <= kGrowthRegistrations; ++i)
    {
        void* const filler = &payloads[i];
        CreateTexture(filler);
        CreateBuffer(filler);
        CreatePipeline(filler);
        SamplerManager::Instance().CreateSampler(filler);
    }

    EXPECT_EQ(GetTexture(texture), tracked);
    EXPECT_EQ(GetBuffer(buffer), tracked);
    EXPECT_EQ(GetPipeline(pipeline), tracked);
    EXPECT_EQ(GetSampler(sampler), tracked);
}

TEST_F(ResourceHandleManagerTest, InvalidHandleResolvesToNull)
{
    EXPECT_EQ(GetTexture(INVALID_TEXTURE_HANDLE), nullptr);
    EXPECT_EQ(GetBuffer(INVALID_BUFFER_HANDLE), nullptr);
    EXPECT_EQ(GetPipeline(INVALID_PIPELINE_HANDLE), nullptr);
    EXPECT_EQ(GetSampler(SamplerHandle{}), nullptr);

    EXPECT_FALSE(IsValidTexture(INVALID_TEXTURE_HANDLE));
    EXPECT_FALSE(IsValidBuffer(INVALID_BUFFER_HANDLE));
    EXPECT_FALSE(IsValidPipeline(INVALID_PIPELINE_HANDLE));
}

TEST_F(ResourceHandleManagerTest, DestroyedHandleResolvesToNullAndTheNextHandleDiffers)
{
    auto payloads = MakePayloadStorage(2);

    const TextureHandle first = CreateTexture(&payloads[0]);
    ASSERT_TRUE(IsValidTexture(first));
    ASSERT_EQ(GetTexture(first), &payloads[0]);

    DestroyTexture(first);
    EXPECT_FALSE(IsValidTexture(first));
    EXPECT_EQ(GetTexture(first), nullptr);

    const TextureHandle second = CreateTexture(&payloads[1]);
    // The singleton keeps its generations across the fixture's Clear, so its FIFO
    // may hand out a slot an earlier test released: the promise is a new id.
    // Index reuse itself is pinned on fresh managers (HandleManagerLifetime).
    EXPECT_NE(second, first);
    EXPECT_EQ(GetTexture(second), &payloads[1]);
    // The stale handle must not resurrect through the recycled slot.
    EXPECT_EQ(GetTexture(first), nullptr);
}

TEST(ResourceHandleTable, ClearEndsTheLiveHandlesAndTheCopyNamesOnlyThem)
{
    auto payloads = MakePayloadStorage(4);
    ResourceHandleTable<BufferHandle> table;
    const BufferHandle destroyed = table.Create(&payloads[0]);
    const BufferHandle first = table.Create(&payloads[1]);
    const BufferHandle second = table.Create(&payloads[2]);
    table.Destroy(destroyed);
    EXPECT_EQ(table.CopyLiveHandles(), (std::vector<BufferHandle>{first, second}));
    EXPECT_EQ(table.Size(), 2u);

    table.Clear();
    EXPECT_TRUE(table.CopyLiveHandles().empty());
    EXPECT_EQ(table.Size(), 0u);
    EXPECT_FALSE(table.IsAlive(first));
    EXPECT_EQ(table.Get(second), nullptr);

    const BufferHandle later = table.Create(&payloads[3]);
    EXPECT_EQ(table.Get(later), &payloads[3]);
    EXPECT_EQ(table.Get(destroyed), nullptr);
}

TEST(HandleManagerLifetime, RepeatedReuseNeverReturnsInvalidOrResurrectsAnyStaleHandle)
{
    // Exercise both index zero (whose wrapped generation produced raw ID zero)
    // and a nonzero index (whose wrapped generation resurrected old handles).
    for (const bool keepFirstAlive : {false, true})
    {
        SCOPED_TRACE(keepFirstAlive);
        HandleManager manager;
        const Handle anchor = keepFirstAlive ? manager.Create() : Handle{};
        const size_t baseline = keepFirstAlive ? 1u : 0u;
        std::vector<Handle> stale;
        for (uint32_t cycle = 0; cycle < kReuseCycles; ++cycle)
        {
            SCOPED_TRACE(cycle);
            const Handle current = manager.Create();
            ASSERT_TRUE(current.IsValid());
            ASSERT_TRUE(manager.IsAlive(current));
            EXPECT_NE(current.Generation(), 0u);
            EXPECT_EQ(manager.Size(), baseline + 1u);
            for (const Handle old : stale)
                ASSERT_FALSE(manager.IsAlive(old)) << "stale handle resurrected: " << old.id;

            size_t visited = 0;
            manager.ForEachAlive([&](Handle live) {
                EXPECT_TRUE(live.IsValid());
                EXPECT_TRUE(live == current || (keepFirstAlive && live == anchor));
                ++visited;
            });
            EXPECT_EQ(visited, baseline + 1u);
            if (!stale.empty()) manager.Destroy(stale.back());
            EXPECT_TRUE(manager.IsAlive(current)) << "stale destruction affected the live replacement";
            manager.Destroy(current);
            manager.Destroy(current);
            manager.Destroy(Handle{});
            EXPECT_FALSE(manager.IsAlive(current));
            EXPECT_EQ(manager.Size(), baseline);
            visited = 0;
            manager.ForEachAlive([&](Handle live) {
                EXPECT_EQ(live, anchor);
                ++visited;
            });
            EXPECT_EQ(visited, baseline);
            stale.push_back(current);
        }
        if (keepFirstAlive) manager.Destroy(anchor);
        EXPECT_EQ(manager.Size(), 0u);
    }
}

TEST(HandleManagerLifetime, RetiredSlotsPreserveMoveClearAndAliveIterationAccounting)
{
    // Each slot absorbs kGenerationMask create/destroy cycles before it retires,
    // so this retires exactly three slots and leaves the fourth free.
    constexpr uint32_t kRetiredSlots = 3;
    constexpr uint32_t kCyclesUntilRetired = kRetiredSlots * static_cast<uint32_t>(Detail::kGenerationMask);
    HandleManager source;
    std::vector<Handle> retired;
    for (uint32_t cycle = 0; cycle < kCyclesUntilRetired; ++cycle)
    {
        const Handle handle = source.Create();
        ASSERT_TRUE(handle.IsValid());
        source.Destroy(handle);
        retired.push_back(handle);
    }
    const Handle first = source.Create();
    const Handle second = source.Create();
    const Handle freed = source.Create();
    source.Destroy(freed);

    const auto expectLivePair = [&](const HandleManager& manager) {
        EXPECT_EQ(manager.Size(), 2u);
        std::vector<Handle> alive;
        manager.ForEachAlive([&](Handle handle) { alive.push_back(handle); });
        EXPECT_EQ(alive, (std::vector<Handle>{first, second}));
        for (const Handle old : retired) EXPECT_FALSE(manager.IsAlive(old));
        EXPECT_FALSE(manager.IsAlive(freed));
    };
    const auto expectEmpty = [](const HandleManager& manager) {
        EXPECT_EQ(manager.Size(), 0u);
        size_t count = 0;
        manager.ForEachAlive([&](Handle) { ++count; });
        EXPECT_EQ(count, 0u);
    };

    HandleManager moved(std::move(source));
    expectLivePair(moved);
    expectEmpty(source);
    HandleManager assigned;
    assigned.Create();
    assigned = std::move(moved);
    expectLivePair(assigned);
    expectEmpty(moved);

    const Handle recycled = assigned.Create();
    ASSERT_TRUE(recycled.IsValid());
    EXPECT_EQ(recycled.Index(), freed.Index());
    EXPECT_NE(recycled.Generation(), freed.Generation());
    EXPECT_EQ(assigned.Size(), 3u);
    assigned.Destroy(first);
    assigned.Destroy(first);
    EXPECT_EQ(assigned.Size(), 2u);
    assigned.Clear();
    expectEmpty(assigned);
    EXPECT_FALSE(assigned.IsAlive(first));
    EXPECT_FALSE(assigned.IsAlive(second));
    EXPECT_FALSE(assigned.IsAlive(recycled));
    const Handle fresh = assigned.Create();
    EXPECT_TRUE(fresh.IsValid());
    EXPECT_TRUE(assigned.IsAlive(fresh));
    EXPECT_EQ(assigned.Size(), 1u);
}

TEST_F(ResourceHandleManagerTest, RepeatedBufferReuseKeepsEveryCreatedPayloadReachable)
{
    auto payloads = MakePayloadStorage(kReuseCycles);
    std::vector<BufferHandle> stale;
    for (size_t cycle = 0; cycle < payloads.size(); ++cycle)
    {
        SCOPED_TRACE(cycle);
        const BufferHandle current = CreateBuffer(&payloads[cycle]);
        ASSERT_TRUE(current.IsValid());
        ASSERT_TRUE(IsValidBuffer(current));
        EXPECT_EQ(GetBuffer(current), &payloads[cycle]);
        for (const BufferHandle old : stale) ASSERT_EQ(GetBuffer(old), nullptr);
        DestroyBuffer(current);
        EXPECT_EQ(GetBuffer(current), nullptr);
        stale.push_back(current);
    }
}

TEST(HandleManagerLifetime, RetiredGenerationalVectorSlotsReleaseOwnedPayloads)
{
    struct CountedPayload
    {
        explicit CountedPayload(uint32_t& live) : Live(live) { ++Live; }
        ~CountedPayload() { --Live; }
        uint32_t& Live;
    };
    uint32_t live = 0;
    GenerationalVector<std::unique_ptr<CountedPayload>> storage;
    for (uint32_t cycle = 0; cycle < kReuseCycles; ++cycle)
    {
        SCOPED_TRACE(cycle);
        const Handle current = storage.Create(std::make_unique<CountedPayload>(live));
        ASSERT_TRUE(current.IsValid());
        ASSERT_NE(storage.Get(current), nullptr);
        ASSERT_NE(*storage.Get(current), nullptr);
        ASSERT_EQ(live, 1u) << "an exhausted slot retained its owning payload";
        EXPECT_EQ(storage.Size(), 1u);
        uint32_t visited = 0;
        storage.ForEach([&](Handle h, const auto& value) {
            EXPECT_EQ(h, current);
            EXPECT_NE(value, nullptr);
            ++visited;
        });
        EXPECT_EQ(visited, 1u);
        storage.Destroy(current);
        EXPECT_EQ(storage.Get(current), nullptr);
        EXPECT_EQ(storage.Size(), 0u);
        EXPECT_EQ(live, 0u) << "a destroyed slot retained its owning payload";
    }
    storage.Clear();
    EXPECT_EQ(live, 0u);
}

// A handle kept across a Clear never resolves again, and the freed slots are
// reused under new generations (the Vulkan view table is cleared at a
// device rebuild while holders may keep view handles).
TEST(HandleManagerLifetime, ClearKeepsGenerationsSoAHandleKeptAcrossItNeverResolvesAgain)
{
    GenerationalVector<int> storage;
    const Handle kept = storage.Create(1);
    const Handle freed = storage.Create(2);
    storage.Destroy(freed);
    storage.Clear();
    EXPECT_EQ(storage.Size(), 0u);
    EXPECT_EQ(storage.Get(kept), nullptr);

    // FIFO order: the slot freed before the Clear, then the slots it released.
    const Handle first = storage.Create(3);
    const Handle second = storage.Create(4);
    EXPECT_EQ(first.Index(), freed.Index());
    EXPECT_EQ(second.Index(), kept.Index());
    EXPECT_NE(first, freed);
    EXPECT_NE(second, kept);
    EXPECT_EQ(storage.Get(kept), nullptr);
    EXPECT_EQ(storage.Get(freed), nullptr);
    ASSERT_NE(storage.Get(second), nullptr);
    EXPECT_EQ(*storage.Get(second), 4);
}

TEST(HandleManagerLifetime, ClearRetiresALiveSlotAtTheLastGeneration)
{
    GenerationalVector<int> storage;
    Handle exhausted = storage.Create(0);
    while (exhausted.Generation() != Detail::kGenerationMask)
    {
        storage.Destroy(exhausted);
        exhausted = storage.Create(0);
    }
    storage.Clear();
    EXPECT_EQ(storage.Get(exhausted), nullptr);
    const Handle next = storage.Create(1);
    EXPECT_NE(next.Index(), exhausted.Index());
    EXPECT_EQ(storage.Get(exhausted), nullptr);
}

// --- Concurrent contract -----------------------------------------------------

// Every draw resolves its buffers and its pipeline, so a lookup must not wait for a thread that creates or destroys
// a resource. The lookup runs on a second thread while this one holds the lock that every write takes.
TEST(ResourceHandleTable, ALookupFinishesWhileAnotherThreadHoldsTheLock)
{
    std::uint8_t payload = 0;
    ResourceHandleTable<BufferHandle> table;
    const BufferHandle handle = table.Create(&payload);

    std::unique_lock<std::mutex> held = ResourceHandleTableTestAccess::HoldLock(table);
    std::future<void*> lookup =
        std::async(std::launch::async, [&] { return table.IsAlive(handle) ? table.Get(handle) : nullptr; });
    const bool finished = lookup.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    held.unlock();
    EXPECT_TRUE(finished) << "the lookup waited for the table's lock";
    EXPECT_EQ(lookup.get(), &payload);
}

// Another thread destroys the handle and gives its slot to a new one while a lookup is between its two steps.
TEST(ResourceHandleTable, ALookupNeverReturnsTheObjectThatGotTheSlotOfItsHandle)
{
    auto payloads = MakePayloadStorage(2);
    ResourceHandleTable<BufferHandle> table;
    const BufferHandle ended = table.Create(&payloads[0]);
    BufferHandle next{};
    void* const resolved = ResourceHandleTableTestAccess::GetWithEditInside(table, ended, [&] {
        table.Destroy(ended);
        next = table.Create(&payloads[1]);
    });
    ASSERT_EQ(next.Index(), ended.Index()) << "the new handle must take the same slot for this test to test anything";
    EXPECT_EQ(resolved, nullptr);
    EXPECT_EQ(table.Get(next), &payloads[1]);
}

// Registration on one thread, resolves on others: the exact shape that reaches
// TextureManager from the ECS extraction wave. Every resolve must observe the
// pointer that was registered for that handle.
TEST_F(ResourceHandleManagerTest, ConcurrentRegistrationDoesNotDisturbResolves)
{
    constexpr size_t kTrackedCount = 64;
    constexpr size_t kReaderThreads = 4;
    constexpr size_t kResolvesPerReader = 20000;

    auto payloads = MakePayloadStorage(kTrackedCount + kGrowthRegistrations);

    std::vector<TextureHandle> tracked;
    tracked.reserve(kTrackedCount);
    for (size_t i = 0; i < kTrackedCount; ++i)
    {
        tracked.push_back(CreateTexture(&payloads[i]));
        ASSERT_TRUE(tracked.back().IsValid());
    }

    std::atomic<bool> start{false};
    std::atomic<bool> writerDone{false};
    std::atomic<uint64_t> mismatches{0};
    std::atomic<uint64_t> nulls{0};

    // Writer: grows the storage continuously for the whole run.
    std::thread writer([&] {
        while (!start.load(std::memory_order_acquire)) { std::this_thread::yield(); }
        for (size_t i = 0; i < kGrowthRegistrations; ++i)
        {
            CreateTexture(&payloads[kTrackedCount + i]);
        }
        writerDone.store(true, std::memory_order_release);
    });

    std::vector<std::thread> readers;
    readers.reserve(kReaderThreads);
    for (size_t t = 0; t < kReaderThreads; ++t)
    {
        readers.emplace_back([&, t] {
            while (!start.load(std::memory_order_acquire)) { std::this_thread::yield(); }
            for (size_t n = 0; n < kResolvesPerReader; ++n)
            {
                const size_t idx = (n + t) % kTrackedCount;
                // Resolve through the same free function the Vulkan backend uses.
                void* const resolved = GetTexture(tracked[idx]);
                if (resolved == nullptr)
                {
                    nulls.fetch_add(1, std::memory_order_relaxed);
                }
                else if (resolved != &payloads[idx])
                {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    writer.join();
    for (auto& r : readers) { r.join(); }

    EXPECT_TRUE(writerDone.load(std::memory_order_acquire));
    EXPECT_EQ(mismatches.load(), 0u) << "a resolve observed a payload other than the one registered";
    EXPECT_EQ(nulls.load(), 0u) << "a live handle resolved to null while another thread was registering";

    // The tracked handles are still intact after the storm.
    for (size_t i = 0; i < kTrackedCount; ++i)
    {
        ASSERT_EQ(GetTexture(tracked[i]), &payloads[i]);
    }
}
