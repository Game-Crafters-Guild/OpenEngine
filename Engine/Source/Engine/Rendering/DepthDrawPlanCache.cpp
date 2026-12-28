// DepthDrawPlanCache.cpp
#include "Engine/Rendering/DepthDrawPlanCache.h"

#include <algorithm>
#include <cassert>

namespace GameEngine
{
namespace Engine::Renderer
{
namespace
{
// The bytes that one slot holds: the slot and the capacity of its packet storage.
size_t SlotBytes(const DepthDrawPlanSlot& slot)
{
    return sizeof(DepthDrawPlanSlot) + slot.Plan.Packets.capacity() * sizeof(DepthDrawPacket);
}

// The passes that keep a plan: the shadow passes, and each phase of the camera prepass. The non-occluding prepass
// draws no entity batch, so it has no plan.
bool KeepsDrawPlan(const DepthOnlyPassParamsRG& params)
{
    switch (params.PassType)
    {
    case DepthPassType::ShadowCascade:
    case DepthPassType::AreaShadow:
    case DepthPassType::SpotShadow:
    case DepthPassType::PointShadow:
        return true;
    case DepthPassType::Prepass:
        return params.Heads == PrepassHeads::Occluding;
    case DepthPassType::TransmittanceCascade:
    case DepthPassType::DeformationMotion:
    case DepthPassType::Count:
        break;
    }
    return false;
}
} // namespace

DepthDrawPlanCache::DepthDrawPlanCache() = default;

DepthDrawPlanCache::~DepthDrawPlanCache()
{
    for (auto& [key, slot] : m_Slots)
        m_SlotPool.Delete(slot);
}

uint64_t DepthDrawPlanCache::SlotKey(const DepthOnlyPassParamsRG& params)
{
    // view 32 bits | pass type 4 | slice 16 | phase 2 | caster class 2 (0 none, 1 + class) | heads 1.
    assert(params.SliceIndex < (1u << 16));
    const uint64_t casterClass = params.DrawnCasterClass ? 1u + static_cast<uint64_t>(*params.DrawnCasterClass) : 0u;
    return (static_cast<uint64_t>(params.ViewId) << 32) | (static_cast<uint64_t>(params.PassType) << 28) |
           (static_cast<uint64_t>(params.SliceIndex) << 12) | (static_cast<uint64_t>(params.Phase) << 10) |
           (casterClass << 8) | static_cast<uint64_t>(params.Heads);
}

DepthDrawPlanSlot* DepthDrawPlanCache::AcquireSlot(const DepthOnlyPassParamsRG& params)
{
    if (!KeepsDrawPlan(params))
        return nullptr;
    const uint64_t key = SlotKey(params);
    DepthDrawPlanSlot*& slot = m_Slots.GetOrInsert(key);
    if (slot == nullptr)
        slot = m_SlotPool.New(key);
    else if (slot->AcquiredFrame == m_Frame)
        return nullptr; // a second pass of the slot in this frame builds its own plan
    slot->AcquiredFrame = m_Frame;
    return slot->Evicted ? nullptr : slot;
}

void DepthDrawPlanCache::BeginFrame(uint64_t deviceRebuildGeneration)
{
    ++m_Frame;
    const bool deviceRebuilt = deviceRebuildGeneration != m_DeviceRebuildGeneration;
    m_DeviceRebuildGeneration = deviceRebuildGeneration;
    m_RetainedPlanBytes = 0;
    for (auto& [key, slot] : m_Slots)
    {
        // A rebuilt device holds none of the handles of a kept plan.
        if (deviceRebuilt)
            slot->Kept = false;
        m_RetainedPlanBytes += SlotBytes(*slot);
    }
    if (m_RetainedPlanBytes > m_RetainedByteCap)
        FreeOverCapPlans();
    else if (m_EvictedSlots > 0)
        AdmitEvictedSlots();
}

void DepthDrawPlanCache::FreeSlot(DepthDrawPlanSlot* slot)
{
    if (slot->Evicted)
        --m_EvictedSlots;
    m_Slots.Erase(slot->Key);
    m_SlotPool.Delete(slot);
}

void DepthDrawPlanCache::FreeOverCapPlans()
{
    // The slots acquired longest ago go first: an idle slot whole, any other slot its plan storage.
    m_SlotOrder.clear();
    for (auto& [key, slot] : m_Slots)
        m_SlotOrder.push_back(slot);
    std::sort(m_SlotOrder.begin(), m_SlotOrder.end(), [](const DepthDrawPlanSlot* a, const DepthDrawPlanSlot* b)
              { return a->AcquiredFrame < b->AcquiredFrame; });
    for (DepthDrawPlanSlot* slot : m_SlotOrder)
    {
        if (m_RetainedPlanBytes <= m_RetainedByteCap)
            break;
        m_RetainedPlanBytes -= SlotBytes(*slot);
        if (m_Frame - slot->AcquiredFrame > kIdleSlotFrames)
        {
            FreeSlot(slot);
            continue;
        }
        if (!slot->Evicted)
        {
            slot->EvictedPackets = static_cast<uint32_t>(slot->Plan.Packets.size());
            slot->Evicted = true;
            ++m_EvictedSlots;
        }
        slot->Plan.Clear();
        slot->Plan.Packets.shrink_to_fit();
        slot->Kept = false;
        slot->Built = false;
        m_RetainedPlanBytes += SlotBytes(*slot);
    }
    m_SlotOrder.clear();
}

void DepthDrawPlanCache::AdmitEvictedSlots()
{
    // Storage of exactly the last plan's packets: a pass that builds the same plan again stays under the cap, so the
    // slot is not evicted again.
    for (auto& [key, slot] : m_Slots)
    {
        const size_t planBytes = size_t{slot->EvictedPackets} * sizeof(DepthDrawPacket);
        if (!slot->Evicted || m_RetainedPlanBytes + planBytes > m_RetainedByteCap)
            continue;
        slot->Plan.Packets.reserve(slot->EvictedPackets);
        slot->Evicted = false;
        --m_EvictedSlots;
        m_RetainedPlanBytes += planBytes;
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
