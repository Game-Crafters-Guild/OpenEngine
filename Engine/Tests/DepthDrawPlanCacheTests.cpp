// The plan slots of DepthDrawPlanCache: which passes take one, and when the cache frees or evicts a slot's plan.

#include <gtest/gtest.h>

#include "DepthDrawPlanCacheTestAccess.h"
#include "Engine/Rendering/DepthDrawPlanCache.h"
#include "Engine/Rendering/DepthPassTypes.h"
#include "Memory/AllocationCountScope.h"

#include <cstddef>
#include <cstdint>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{
DepthOnlyPassParamsRG CascadeParams(uint32_t view, uint32_t cascade)
{
    DepthOnlyPassParamsRG params{};
    params.ViewId = Rendering::ViewId{view};
    params.PassType = DepthPassType::ShadowCascade;
    params.SliceIndex = cascade;
    return params;
}

// Gives the slot's plan packets of `bytes` and keeps it.
void KeepPlanOfBytes(DepthDrawPlanSlot& slot, size_t bytes)
{
    slot.Plan.Packets.resize(bytes / sizeof(DepthDrawPacket));
    slot.Kept = true;
    slot.Built = true;
}

// Four plans are over the cap and three are under it.
constexpr size_t kQuarterCapPlanBytes =
    DepthDrawPlanCache::kRetainedByteCap / 4u + DepthDrawPlanCache::kRetainedByteCap / 16u;
} // namespace

// A light-space pass takes one slot in a frame; a second pass of the same slot and a tint pass take none.
TEST(DepthDrawPlanCache, OnlyTheFirstLightSpacePassOfASlotInAFrameTakesTheSlot)
{
    DepthDrawPlanCache cache;
    cache.BeginFrame(0u);
    DepthDrawPlanSlot* slot = cache.AcquireSlot(CascadeParams(1u, 0u));
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(cache.AcquireSlot(CascadeParams(1u, 0u)), nullptr) << "a second pass of the slot in the frame";
    EXPECT_NE(cache.AcquireSlot(CascadeParams(1u, 1u)), nullptr) << "another cascade";
    EXPECT_NE(cache.AcquireSlot(CascadeParams(2u, 0u)), nullptr) << "another view";
    DepthOnlyPassParamsRG tint = CascadeParams(1u, 0u);
    tint.PassType = DepthPassType::TransmittanceCascade;
    EXPECT_EQ(cache.AcquireSlot(tint), nullptr);
    DepthOnlyPassParamsRG dynamicClass = CascadeParams(1u, 0u);
    dynamicClass.DrawnCasterClass = Rendering::GPUDrawStreamBuilder::CasterClass::Dynamic;
    EXPECT_NE(cache.AcquireSlot(dynamicClass), slot) << "a pass that draws one caster class";

    cache.BeginFrame(0u);
    EXPECT_EQ(cache.AcquireSlot(CascadeParams(1u, 0u)), slot) << "the next frame takes the same slot";
}

// Each phase of the camera prepass takes a slot of its own. The non-occluding prepass and the deforming-motion pass
// take none.
TEST(DepthDrawPlanCache, EachPhaseOfTheCameraPrepassTakesASlotOfItsOwn)
{
    DepthDrawPlanCache cache;
    cache.BeginFrame(0u);
    DepthOnlyPassParamsRG prepass{};
    prepass.ViewId = Rendering::ViewId{1u};
    prepass.PassType = DepthPassType::Prepass;
    DepthOnlyPassParamsRG recover = prepass;
    recover.Phase = Rendering::GPUDrawStreamBuilder::SlicePhase::B;
    DepthOnlyPassParamsRG nonOccluding = prepass;
    nonOccluding.Heads = PrepassHeads::NonOccluding;
    DepthOnlyPassParamsRG motion = prepass;
    motion.PassType = DepthPassType::DeformationMotion;

    DepthDrawPlanSlot* phaseA = cache.AcquireSlot(prepass);
    ASSERT_NE(phaseA, nullptr);
    DepthDrawPlanSlot* phaseB = cache.AcquireSlot(recover);
    ASSERT_NE(phaseB, nullptr);
    EXPECT_NE(phaseA, phaseB);
    EXPECT_EQ(cache.AcquireSlot(nonOccluding), nullptr);
    EXPECT_EQ(cache.AcquireSlot(motion), nullptr);

    cache.BeginFrame(0u);
    EXPECT_EQ(cache.AcquireSlot(prepass), phaseA) << "the next frame takes the same slot";
    EXPECT_EQ(cache.AcquireSlot(recover), phaseB);
}

// A device rebuild drops every kept plan; a frame on the same device keeps them.
TEST(DepthDrawPlanCache, ADeviceRebuildDropsEveryKeptPlan)
{
    DepthDrawPlanCache cache;
    cache.BeginFrame(3u);
    DepthDrawPlanSlot* slot = cache.AcquireSlot(CascadeParams(1u, 0u));
    ASSERT_NE(slot, nullptr);
    slot->Kept = true;
    cache.BeginFrame(3u);
    EXPECT_TRUE(slot->Kept);
    ASSERT_EQ(cache.AcquireSlot(CascadeParams(1u, 0u)), slot);
    cache.BeginFrame(4u);
    EXPECT_FALSE(slot->Kept);
}

// Under the byte cap, a slot that no pass takes for longer than kIdleSlotFrames keeps its plan and its storage, so
// its pass emits the plan again when it comes back.
TEST(DepthDrawPlanCache, UnderTheByteCapAnIdleSlotKeepsItsPlanAndItsStorage)
{
    DepthDrawPlanCache cache;
    cache.BeginFrame(0u);
    DepthDrawPlanSlot* idle = cache.AcquireSlot(CascadeParams(1u, 0u));
    ASSERT_NE(idle, nullptr);
    KeepPlanOfBytes(*idle, 64u * sizeof(DepthDrawPacket));
    const size_t capacity = idle->Plan.Packets.capacity();
    for (uint64_t frame = 0; frame < 2u * DepthDrawPlanCache::kIdleSlotFrames; ++frame)
    {
        cache.BeginFrame(0u);
        ASSERT_NE(cache.AcquireSlot(CascadeParams(1u, 1u)), nullptr);
    }
    cache.BeginFrame(0u);
    EXPECT_EQ(DepthDrawPlanCacheTestAccess::SlotCount(cache), 2u);
    EXPECT_EQ(cache.AcquireSlot(CascadeParams(1u, 0u)), idle);
    EXPECT_TRUE(idle->Kept);
    EXPECT_EQ(idle->Plan.Packets.capacity(), capacity);
}

// Over the byte cap, a slot that no pass took for longer than kIdleSlotFrames is freed before any plan is evicted.
TEST(DepthDrawPlanCache, OverTheByteCapAnIdleSlotIsFreedFirst)
{
    DepthDrawPlanCache cache;
    cache.BeginFrame(0u);
    DepthDrawPlanSlot* idle = cache.AcquireSlot(CascadeParams(1u, 0u));
    ASSERT_NE(idle, nullptr);
    KeepPlanOfBytes(*idle, kQuarterCapPlanBytes);
    for (uint64_t frame = 0; frame < DepthDrawPlanCache::kIdleSlotFrames; ++frame)
        cache.BeginFrame(0u);
    std::vector<DepthDrawPlanSlot*> active;
    for (uint32_t cascade = 1u; cascade <= 3u; ++cascade)
    {
        active.push_back(cache.AcquireSlot(CascadeParams(1u, cascade)));
        ASSERT_NE(active.back(), nullptr);
        KeepPlanOfBytes(*active.back(), kQuarterCapPlanBytes);
    }
    cache.BeginFrame(0u);
    EXPECT_EQ(DepthDrawPlanCacheTestAccess::SlotCount(cache), active.size());
    EXPECT_LE(DepthDrawPlanCacheTestAccess::RetainedPlanBytes(cache), DepthDrawPlanCache::kRetainedByteCap);
    for (const DepthDrawPlanSlot* slot : active)
        EXPECT_TRUE(slot->Kept && !slot->Evicted);
}

// Over the byte cap, the plans of the slots taken longest ago are evicted until the rest fit. No pass takes an
// evicted slot: its pass builds on the scratch arena, and the frames that follow allocate nothing.
TEST(DepthDrawPlanCache, OverTheByteCapTheLeastRecentlyUsedPlansAreEvicted)
{
    constexpr size_t kSlots = 6u;
    DepthDrawPlanCache cache;
    std::vector<DepthDrawPlanSlot*> slots;
    for (size_t index = 0; index < kSlots; ++index)
    {
        cache.BeginFrame(0u);
        DepthDrawPlanSlot* slot = cache.AcquireSlot(CascadeParams(1u, static_cast<uint32_t>(index)));
        ASSERT_NE(slot, nullptr);
        // Packets of an eighth of the cap in a larger capacity: only a cap that counts the capacity evicts, and an
        // evicted plan does not fit back beside the three kept capacities.
        slot->Plan.Packets.reserve(kQuarterCapPlanBytes / sizeof(DepthDrawPacket));
        KeepPlanOfBytes(*slot, DepthDrawPlanCache::kRetainedByteCap / 8u);
        slots.push_back(slot);
    }
    cache.BeginFrame(0u);
    EXPECT_LE(DepthDrawPlanCacheTestAccess::RetainedPlanBytes(cache), DepthDrawPlanCache::kRetainedByteCap);
    EXPECT_EQ(DepthDrawPlanCacheTestAccess::SlotCount(cache), kSlots);
    for (size_t index = 0; index < kSlots; ++index)
    {
        const bool evicted = index < kSlots - 3u;
        EXPECT_EQ(slots[index]->Evicted, evicted) << "slot " << index;
        EXPECT_EQ(slots[index]->Kept, !evicted) << "slot " << index;
        EXPECT_EQ(slots[index]->Plan.Packets.capacity() == 0u, evicted) << "slot " << index;
    }
    for (int frame = 0; frame < 2; ++frame)
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        cache.BeginFrame(0u);
        for (size_t index = 0; index < kSlots; ++index)
        {
            const bool evicted = index < kSlots - 3u;
            EXPECT_EQ(cache.AcquireSlot(CascadeParams(1u, static_cast<uint32_t>(index))) == nullptr, evicted)
                << "frame " << frame << ", slot " << index;
        }
        EXPECT_EQ(allocations.Count(), 0u) << "frame " << frame;
    }
}

// An evicted slot takes storage for its last plan's packets back at the first frame whose cap has room for them.
TEST(DepthDrawPlanCache, AnEvictedSlotTakesItsStorageBackWhenItsPlanFits)
{
    DepthDrawPlanCache cache;
    std::vector<DepthDrawPlanSlot*> slots;
    for (uint32_t cascade = 0; cascade < 2u; ++cascade)
    {
        cache.BeginFrame(0u);
        slots.push_back(cache.AcquireSlot(CascadeParams(1u, cascade)));
        ASSERT_NE(slots.back(), nullptr);
        KeepPlanOfBytes(*slots.back(), 100u * sizeof(DepthDrawPacket));
    }
    // Room for one of the two plans.
    DepthDrawPlanCacheTestAccess::SetRetainedByteCap(cache, 2u * sizeof(DepthDrawPlanSlot) +
                                                                150u * sizeof(DepthDrawPacket));
    cache.BeginFrame(0u);
    ASSERT_TRUE(slots[0]->Evicted);
    ASSERT_FALSE(slots[1]->Evicted);
    EXPECT_EQ(cache.AcquireSlot(CascadeParams(1u, 0u)), nullptr);
    ASSERT_EQ(cache.AcquireSlot(CascadeParams(1u, 1u)), slots[1]);
    cache.BeginFrame(0u);
    EXPECT_TRUE(slots[0]->Evicted) << "no room for 100 packets beside the kept plan";

    DepthDrawPlanCacheTestAccess::SetRetainedByteCap(cache, DepthDrawPlanCache::kRetainedByteCap);
    cache.BeginFrame(0u);
    EXPECT_FALSE(slots[0]->Evicted);
    EXPECT_EQ(slots[0]->Plan.Packets.capacity(), 100u);
    EXPECT_EQ(cache.AcquireSlot(CascadeParams(1u, 0u)), slots[0]);
}
