#include <gtest/gtest.h>
#include <GenerationalVector/GenerationalVector.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <vector>

namespace GenerationalVector {

struct GenerationalManagerTestAccess {
    static void SetSlotGeneration(GenerationalManager& manager,
                                  Handle::IndexType index,
                                  Handle::GenerationType generation) {
        manager.m_Generations[index].Generation = generation;
    }
};

} // namespace GenerationalVector

namespace {

// Heap-owning payload: the container must relocate these by move-construction
// when its storage grows. A bytewise relocation leaves each std::vector's
// debug-iterator proxy pointing into the freed old buffer, so the iterator
// walk below asserts under MSVC debug iterators and reads freed memory
// elsewhere.
struct HeapPayload {
    std::vector<float> Values;

    explicit HeapPayload(int seed = 0) : Values(16) {
        std::iota(Values.begin(), Values.end(), static_cast<float>(seed));
    }
};

// Construction/destruction ledger: every element the container ever
// constructs (including move-relocations during growth) must be destroyed
// exactly once by the time the container dies.
struct BalanceCounted {
    static int Constructed;
    static int Destroyed;

    std::vector<int> Payload; // heap-owning, so leaks are real leaks

    explicit BalanceCounted(int value = 0) : Payload(4, value) { ++Constructed; }
    BalanceCounted(const BalanceCounted& other) : Payload(other.Payload) { ++Constructed; }
    BalanceCounted(BalanceCounted&& other) noexcept : Payload(std::move(other.Payload)) {
        ++Constructed;
    }
    ~BalanceCounted() { ++Destroyed; }
};

// Payloads with an alignment above that of std::max_align_t, as a SIMD vector has. No byte is padding.
template <std::size_t Alignment>
struct alignas(Alignment) OverAligned {
    std::array<int, Alignment / sizeof(int)> Values{};

    explicit OverAligned(int value) { Values.fill(value); }
    int Value() const { return Values.back(); }
};

struct alignas(16) OverAlignedOwner {
    std::array<std::unique_ptr<int>, 16 / sizeof(std::unique_ptr<int>)> Values;

    explicit OverAlignedOwner(int value) { Values.back() = std::make_unique<int>(value); }
    int Value() const { return *Values.back(); }
};

template <typename Element>
void ExpectAlignedElementsAfterGrowth() {
    GenerationalVector::GenerationalVector<Element> container;
    std::vector<GenerationalVector::Handle> handles;
    for (int i = 0; i < 100; ++i) {
        handles.push_back(container.Create(Element(i)));
        // Each growth moves the storage, so the address is read after each Create.
        const Element* element = container.Get(handles.back());
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(element) % alignof(Element), 0u) << "element " << i;
    }

    for (int i = 0; i < 100; ++i)
        EXPECT_EQ(container[handles[i]].Value(), i);
}

int BalanceCounted::Constructed = 0;
int BalanceCounted::Destroyed = 0;

} // namespace

TEST(GenerationalVectorLifetime, GrowthRelocatesHeapOwningElementsByMove) {
    GenerationalVector::GenerationalVector<HeapPayload> container;

    std::vector<GenerationalVector::Handle> handles;
    for (int i = 0; i < 9; ++i) {
        handles.push_back(container.Create(HeapPayload(i * 100)));
    }

    for (int i = 0; i < 9; ++i) {
        const HeapPayload* payload = container.Get(handles[static_cast<size_t>(i)]);
        ASSERT_NE(payload, nullptr);
        // Iterator-based walk on purpose: begin()/end() comparison is what
        // MSVC debug iterators validate against the owning container.
        const auto found =
            std::find(payload->Values.begin(), payload->Values.end(), static_cast<float>(i * 100));
        ASSERT_NE(found, payload->Values.end());
        EXPECT_EQ(found, payload->Values.begin());
        EXPECT_FLOAT_EQ(payload->Values.back(), static_cast<float>(i * 100 + 15));
    }
}

TEST(GenerationalVectorLifetime, ForEachVisitsRecycledSlots) {
    GenerationalVector::GenerationalVector<HeapPayload> container;

    const auto first = container.Create(HeapPayload(1000));
    const auto second = container.Create(HeapPayload(2000));
    container.Destroy(first);
    const auto recycled = container.Create(HeapPayload(3000)); // first's slot, generation >= 2

    ASSERT_EQ(recycled.Index(), first.Index());
    ASSERT_GT(recycled.Generation(), first.Generation());

    std::vector<float> visited;
    std::vector<GenerationalVector::Handle> visitedHandles;
    container.ForEach([&](GenerationalVector::Handle handle, const HeapPayload& payload) {
        visitedHandles.push_back(handle);
        visited.push_back(payload.Values.front());
    });

    ASSERT_EQ(visited.size(), 2u);
    EXPECT_NE(std::find(visited.begin(), visited.end(), 2000.0f), visited.end());
    EXPECT_NE(std::find(visited.begin(), visited.end(), 3000.0f), visited.end());
    // The handle passed to the visitor must be the slot's LIVE handle — usable
    // for a later Get — not a guessed generation.
    EXPECT_NE(std::find(visitedHandles.begin(), visitedHandles.end(), recycled),
              visitedHandles.end());
    EXPECT_NE(std::find(visitedHandles.begin(), visitedHandles.end(), second),
              visitedHandles.end());
}

TEST(GenerationalVectorLifetime, DestructionBalancesConstructionAcrossGrowthAndRecycling) {
    BalanceCounted::Constructed = 0;
    BalanceCounted::Destroyed = 0;
    {
        GenerationalVector::GenerationalVector<BalanceCounted> container;
        std::vector<GenerationalVector::Handle> handles;
        for (int i = 0; i < 6; ++i) {
            handles.push_back(container.Create(BalanceCounted(i)));
        }
        container.Destroy(handles[1]);
        container.Create(BalanceCounted(42)); // recycled slot
        container.Destroy(handles[4]);
        // The container dies with five live elements, one of them in a
        // recycled slot; its destructor must destroy every one of them.
    }
    EXPECT_EQ(BalanceCounted::Constructed, BalanceCounted::Destroyed)
        << "every element the container constructed (including move-relocations "
           "during growth) must be destroyed exactly once";
    EXPECT_GT(BalanceCounted::Constructed, 0);
}

TEST(GenerationalVectorLifetime, ClearDestroysRecycledSlotElements) {
    BalanceCounted::Constructed = 0;
    BalanceCounted::Destroyed = 0;

    GenerationalVector::GenerationalVector<BalanceCounted> container;
    const auto a = container.Create(BalanceCounted(1));
    container.Create(BalanceCounted(2));
    container.Destroy(a);
    container.Create(BalanceCounted(3)); // recycled slot, generation >= 2

    container.Clear();
    EXPECT_EQ(container.Size(), 0u);
    EXPECT_EQ(BalanceCounted::Constructed, BalanceCounted::Destroyed);
}

TEST(GenerationalVectorLifetime, RepeatedReuseKeepsCapacityBoundedAndRefusesStaleHandles) {
    GenerationalVector::GenerationalVector<HeapPayload> container;
    constexpr uint32_t kCycles = 1024u;
    std::vector<GenerationalVector::Handle> stale;
    stale.reserve(kCycles);

    for (uint32_t cycle = 0; cycle < kCycles; ++cycle) {
        const auto handle = container.Create(HeapPayload(static_cast<int>(cycle)));
        ASSERT_TRUE(handle.IsValid());
        EXPECT_EQ(handle.Index(), 0u);
        EXPECT_EQ(container.Capacity(), 1u);
        for (const auto old : stale) {
            ASSERT_FALSE(container.IsValid(old));
            ASSERT_EQ(container.Get(old), nullptr);
        }
        container.Destroy(handle);
        stale.push_back(handle);
    }
    EXPECT_EQ(container.Size(), 0u);
    EXPECT_EQ(container.Capacity(), 1u);
}

TEST(GenerationalVectorLifetime, MaxGenerationSlotRetiresInsteadOfWrapping) {
    GenerationalVector::GenerationalManager manager;
    const auto first = manager.Create();
    ASSERT_TRUE(first.IsValid());
    ASSERT_EQ(first.Index(), 0u);
    ASSERT_EQ(first.Generation(), 1u);

    constexpr auto kMaxGeneration =
        std::numeric_limits<GenerationalVector::Handle::GenerationType>::max();
    GenerationalVector::GenerationalManagerTestAccess::SetSlotGeneration(
        manager, first.Index(), kMaxGeneration);
    const GenerationalVector::Handle atMax(first.Index(), kMaxGeneration);
    ASSERT_TRUE(manager.IsAlive(atMax));

    manager.Destroy(atMax);
    EXPECT_FALSE(manager.IsAlive(atMax));
    EXPECT_FALSE(manager.IsAlive(first));
    EXPECT_EQ(manager.AliveCount(), 0u);

    const auto next = manager.Create();
    ASSERT_TRUE(next.IsValid());
    EXPECT_NE(next.Index(), first.Index());
    EXPECT_FALSE(manager.IsAlive(first));
    EXPECT_FALSE(manager.IsAlive(atMax));
    EXPECT_TRUE(manager.IsAlive(next));
}

// A handle kept across a Clear never resolves again, and the slots are reused
// under new generations.
TEST(GenerationalVectorLifetime, ClearKeepsGenerationsSoAHandleKeptAcrossItNeverResolvesAgain) {
    GenerationalVector::GenerationalVector<int> container;
    const auto kept = container.Create(1);
    const auto freed = container.Create(2);
    container.Destroy(freed);
    container.Clear();
    EXPECT_EQ(container.Size(), 0u);
    EXPECT_EQ(container.Get(kept), nullptr);

    const auto first = container.Create(3);
    const auto second = container.Create(4);
    for (const auto created : {first, second}) {
        EXPECT_LT(created.Index(), 2u) << "a slot from before the Clear is reused";
        EXPECT_NE(created, kept);
        EXPECT_NE(created, freed);
    }
    EXPECT_EQ(container.Get(kept), nullptr);
    EXPECT_EQ(container.Get(freed), nullptr);
    ASSERT_NE(container.Get(second), nullptr);
    EXPECT_EQ(*container.Get(second), 4);
}

// A moved-from manager starts over empty: no live handle, an alive count of 0.
TEST(GenerationalVectorLifetime, AMovedFromManagerStartsOverEmpty) {
    GenerationalVector::GenerationalManager source;
    const auto first = source.Create();
    const auto second = source.Create();
    GenerationalVector::GenerationalManager target(std::move(source));
    EXPECT_EQ(source.AliveCount(), 0u);
    EXPECT_FALSE(source.IsAlive(first));
    EXPECT_TRUE(target.IsAlive(first));
    EXPECT_TRUE(target.IsAlive(second));
    EXPECT_EQ(target.AliveCount(), 2u);

    GenerationalVector::GenerationalManager assigned;
    assigned = std::move(target);
    EXPECT_EQ(target.AliveCount(), 0u);
    EXPECT_EQ(assigned.AliveCount(), 2u);
}

TEST(GenerationalVectorLifetime, ClearRetiresALiveSlotAtTheLastGeneration) {
    GenerationalVector::GenerationalManager manager;
    const auto first = manager.Create();
    constexpr auto kMaxGeneration =
        std::numeric_limits<GenerationalVector::Handle::GenerationType>::max();
    GenerationalVector::GenerationalManagerTestAccess::SetSlotGeneration(
        manager, first.Index(), kMaxGeneration);
    const GenerationalVector::Handle atMax(first.Index(), kMaxGeneration);
    ASSERT_TRUE(manager.IsAlive(atMax));

    manager.Clear();
    EXPECT_FALSE(manager.IsAlive(atMax));
    EXPECT_EQ(manager.AliveCount(), 0u);

    const auto next = manager.Create();
    EXPECT_NE(next.Index(), first.Index());
    EXPECT_FALSE(manager.IsAlive(atMax));
}

TEST(GenerationalVectorLifetime, AnOverAlignedElementIsAlignedAfterGrowth) {
    ExpectAlignedElementsAfterGrowth<OverAligned<16>>();
    ExpectAlignedElementsAfterGrowth<OverAligned<64>>();
    ExpectAlignedElementsAfterGrowth<OverAlignedOwner>();
}
