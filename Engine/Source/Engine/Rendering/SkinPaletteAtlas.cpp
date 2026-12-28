#include "Engine/Rendering/SkinPaletteAtlas.h"

#include <cassert>
#include <cstring>

namespace GameEngine::Engine::Renderer
{
namespace
{
constexpr size_t kFloatsPerMatrix = 16;

// The bone slots past the identity block that the largest BonePalette ring holds: no range can end past them.
uint64_t RangeCapacityBones()
{
    const PerFrameWritePoolConfig config{};
    const size_t ringBones =
        config.usages[static_cast<size_t>(FrameWriteUsage::BonePalette)].maxCapacityBytes / SkinPaletteAtlas::kBytesPerBone;
    return ringBones - SkinPaletteAtlas::kIdentityBoneCount;
}
} // namespace

SkinPaletteAtlas::SkinPaletteAtlas()
    : m_Ranges("SkinPaletteAtlas.Ranges", Memory::Residency::Gpu, kBytesPerBone, RangeCapacityBones(),
               kReservedRuntimes)
{
    // Column-major identity matrices, packed through the same path as live uploads.
    std::vector<float>& identity = m_IdentityPalette.Write();
    identity.assign(static_cast<size_t>(kIdentityBoneCount) * kFloatsPerMatrix, 0.0f);
    for (uint32_t bone = 0; bone < kIdentityBoneCount; ++bone)
    {
        const size_t base = static_cast<size_t>(bone) * kFloatsPerMatrix;
        identity[base + 0] = 1.0f;
        identity[base + 5] = 1.0f;
        identity[base + 10] = 1.0f;
        identity[base + 15] = 1.0f;
    }
    m_Slots.reserve(static_cast<size_t>(kReservedRuntimes) + 1u); // runtime ids 1 to kReservedRuntimes
    m_LiveRuntimes.reserve(kReservedRuntimes);
    m_FrameBlocks.reserve(kReservedRuntimes);
}

void SkinPaletteAtlas::BeginFrame(PerFrameWritePool& pool, size_t frameBoneCount)
{
    // Finalize an unclosed frame so its overflow episode state is still reported.
    if (m_FrameActive)
        EndFrame();

    m_Pool = &pool;
    m_FrameActive = true;
    m_CurrentFrameDroppedCount = 0;
    m_CurrentFrameDroppedBones = 0;
    m_CurrentFrameOverflowLimitBytes = 0;
    m_CurrentFrameOverflowSlotBytes = 0;

    m_Ranges.ReclaimThrough(m_Frame);
    FreeUnpublishedSlots();
    ++m_Frame;
    m_PublishedInFrame = 0;
    if (m_SpanBones > 2u * m_UsedBones + kCompactionSlackBones)
        PackSlots();

    const uint64_t bonesWithoutRange = frameBoneCount > m_UsedBones ? frameBoneCount - m_UsedBones : 0u;
    const size_t frameBytes =
        static_cast<size_t>(kIdentityBoneCount + m_SpanBones + bonesWithoutRange) * kBytesPerBone;
    pool.Reserve(FrameWriteUsage::BonePalette, std::min(frameBytes, pool.GetMaxCapacity(FrameWriteUsage::BonePalette)));

    m_FrameBlocks.clear();
    m_FrameEndBone = 0;
    m_CurrentFrameWrittenBones = 0;
    m_RingSlot = pool.IsInitialized() ? pool.GetCurrentSlot(FrameWriteUsage::BonePalette) : 0u;
    if (HoldFrameThrough(kIdentityBoneCount))
        WriteChangedPalette(&m_IdentityContents, kIdentityPaletteOffsetBones, m_IdentityPalette, kIdentityBoneCount);
    // A span past the ring's limit holds what fits; each publish past it is refused.
    HoldFrameThrough(kIdentityBoneCount + m_SpanBones);

    m_CurrentFrameAllocCount = 0;
    m_CurrentFrameTotalBones = 0;
}

void SkinPaletteAtlas::EndFrame()
{
    if (!m_FrameActive)
        return;
    m_FrameActive = false;

    if (m_CurrentFrameDroppedCount == 0)
    {
        m_OverflowWarnedInEpisode = false;
        return;
    }

    if (m_OverflowWarnedInEpisode)
        return;
    m_OverflowWarnedInEpisode = true;

    const size_t limitBones = BoneCapacityFromBytes(m_CurrentFrameOverflowLimitBytes);
    const size_t requestedBones =
        static_cast<size_t>(m_CurrentFrameTotalBones) + static_cast<size_t>(m_CurrentFrameDroppedBones);
    const size_t requiredBytes = (requestedBones + kIdentityBoneCount) * kBytesPerBone;

    if (m_CurrentFrameOverflowSlotBytes < m_CurrentFrameOverflowLimitBytes &&
        requiredBytes <= m_CurrentFrameOverflowLimitBytes)
    {
        Logger::Log::Warning(
            "SkinPaletteAtlas: dropped {} palette allocation(s) ({} bone(s); {} requested, {} allocated) "
            "because the GPU ran out of memory while growing the skin palette buffer past {} bytes "
            "(limit {} bone(s), {} bytes). Overflowed meshes render in bind pose. "
            "Draw fewer skinned characters at once, or use skeletons with fewer bones.",
            m_CurrentFrameDroppedCount, m_CurrentFrameDroppedBones, requestedBones, m_CurrentFrameTotalBones,
            m_CurrentFrameOverflowSlotBytes, limitBones, m_CurrentFrameOverflowLimitBytes);
        return;
    }

    Logger::Log::Warning(
        "SkinPaletteAtlas: dropped {} palette allocation(s) ({} bone(s); {} requested, {} allocated) "
        "past the skin palette buffer limit of {} bone(s) ({} bytes). "
        "Overflowed meshes render in bind pose. "
        "Draw fewer skinned characters at once, or use skeletons with fewer bones.",
        m_CurrentFrameDroppedCount, m_CurrentFrameDroppedBones, requestedBones, m_CurrentFrameTotalBones,
        limitBones, m_CurrentFrameOverflowLimitBytes);
}

PaletteAllocation SkinPaletteAtlas::Upload(uint32_t runtimeId, const SkinPalette& palette, uint32_t boneCount)
{
    PaletteAllocation result{};
    if (palette.size() / kFloatsPerMatrix < boneCount)
        return result;
    const Publication publication = PublishSlot(runtimeId, boneCount);
    if (publication.OffsetBones == UINT32_MAX)
        return result;
    WriteChangedPalette(publication.Contents, publication.OffsetBones, palette, boneCount);
    result.offsetInFloats = publication.OffsetBones * BonePaletteLayout::kFloatsPerBone;
    result.boneCount = boneCount;
    result.valid = true;
    return result;
}

uint32_t SkinPaletteAtlas::Reserve(uint32_t runtimeId, uint32_t boneCount)
{
    const Publication publication = PublishSlot(runtimeId, boneCount);
    if (publication.Contents)
        (*publication.Contents)[m_RingSlot] = {}; // the GPU writes the range
    return publication.OffsetBones;
}

uint32_t SkinPaletteAtlas::ShareReservation(uint32_t ownerId, uint32_t readerId)
{
    if (ownerId == readerId || ownerId >= m_Slots.size() || readerId >= m_Slots.size())
        return UINT32_MAX;
    Slot& owner = m_Slots[ownerId];
    Slot& reader = m_Slots[readerId];
    if (!owner.PublishedIn(m_Frame) || owner.Republished || owner.FrameSlot != ownerId ||
        !reader.PublishedIn(m_Frame) || reader.Republished || reader.FrameSlot != readerId ||
        reader.NextSpare != 0 || reader.Range.Size != owner.Range.Size)
        return UINT32_MAX;

    reader.FrameSlot = ownerId;
    reader.NextSpare = owner.NextSpare;
    owner.NextSpare = readerId;
    return static_cast<uint32_t>(kIdentityBoneCount + owner.Range.Offset);
}

size_t SkinPaletteAtlas::MaxCapacityBytes() const
{
    if (!m_Pool || !m_Pool->IsInitialized())
        return 0;
    return (std::max)(m_Pool->GetCapacity(FrameWriteUsage::BonePalette),
                      m_Pool->GetMaxCapacity(FrameWriteUsage::BonePalette));
}

void SkinPaletteAtlas::RecordOverflow(uint32_t boneCount)
{
    ++m_CurrentFrameDroppedCount;
    m_CurrentFrameDroppedBones += boneCount;
    m_CurrentFrameOverflowLimitBytes = MaxCapacityBytes();
    m_CurrentFrameOverflowSlotBytes = GetCapacityBytes();
}

SkinPaletteAtlas::Publication SkinPaletteAtlas::PublishSlot(uint32_t runtimeId, uint32_t boneCount)
{
    if (!m_Pool || runtimeId == 0 || boneCount == 0)
        return {};
    // Past the reserved ids the table grows to the highest runtime id once; SkeletonStore reuses freed ids.
    if (runtimeId >= m_Slots.size())
        m_Slots.resize(static_cast<size_t>(runtimeId) + 1u);
    Slot& slot = m_Slots[runtimeId];
    const bool repeated = slot.PublishedIn(m_Frame);
    if (!repeated && slot.Range.IsValid() && slot.Range.Size != boneCount)
        FreeSlot(runtimeId); // the runtime's skeleton changed its joint count

    // An earlier write with a different joint count still needs its full range until the frame ends.
    const bool separate = repeated && slot.Range.Size != boneCount;
    uint64_t offset = slot.Range.Offset;
    if (!slot.Range.IsValid() || separate)
    {
        const Memory::RangeAllocator::Allocation range = m_Ranges.Allocate(boneCount);
        if (!range.IsValid() || !HoldFrameThrough(kIdentityBoneCount + range.Offset + range.Size))
        {
            m_Ranges.Free(range);
            RecordOverflow(boneCount);
            return {};
        }
        offset = range.Offset;
        if (separate)
            m_Ranges.FreeAfter(range, m_Frame);
        else
        {
            slot.Range = range;
            slot.LivePosition = static_cast<uint32_t>(m_LiveRuntimes.size());
            m_LiveRuntimes.push_back(runtimeId);
            m_UsedBones += range.Size;
            m_SpanBones = (std::max)(m_SpanBones, range.Offset + range.Size);
        }
    }
    else if (!HoldFrameThrough(kIdentityBoneCount + slot.Range.Offset + slot.Range.Size))
    {
        RecordOverflow(boneCount);
        return {};
    }

    if (!repeated)
    {
        slot.FrameSlot = runtimeId;
        slot.NextSpare = 0;
        slot.Republished = false;
        slot.PublishedFrame = static_cast<uint8_t>(m_Frame);
        ++m_PublishedInFrame;
    }
    else
    {
        // A second writer takes one idle range and keeps it. The last reader gets the
        // original range. None of these choices changes a runtime's stable reservation.
        if (!slot.Republished)
        {
            Slot& owner = m_Slots[slot.FrameSlot];
            if (owner.NextSpare != 0)
            {
                slot.FrameSlot = owner.NextSpare;
                owner.NextSpare = m_Slots[slot.FrameSlot].NextSpare;
            }
            slot.Republished = true;
        }
        if (!separate)
            offset = m_Slots[slot.FrameSlot].Range.Offset;
    }
    ++m_CurrentFrameAllocCount;
    m_CurrentFrameTotalBones += boneCount;
    return {static_cast<uint32_t>(kIdentityBoneCount + offset),
            separate ? nullptr : &m_Slots[slot.FrameSlot].Contents};
}

void SkinPaletteAtlas::FreeSlot(uint32_t runtimeId)
{
    Slot& slot = m_Slots[runtimeId];
    m_Ranges.Free(slot.Range);
    m_UsedBones -= slot.Range.Size;
    if (slot.PublishedIn(m_Frame))
        --m_PublishedInFrame;
    const uint32_t last = m_LiveRuntimes.back();
    m_LiveRuntimes[slot.LivePosition] = last;
    m_Slots[last].LivePosition = slot.LivePosition;
    m_LiveRuntimes.pop_back();
    slot = Slot{};
}

void SkinPaletteAtlas::FreeUnpublishedSlots()
{
    // A steady frame publishes every range: one compare, no walk.
    if (m_PublishedInFrame == m_LiveRuntimes.size())
        return;
    for (size_t position = 0; position < m_LiveRuntimes.size();)
    {
        const uint32_t runtimeId = m_LiveRuntimes[position];
        if (m_Slots[runtimeId].PublishedIn(m_Frame))
            ++position;
        else
            FreeSlot(runtimeId); // moves the last live runtime to `position`
    }
}

void SkinPaletteAtlas::PackSlots()
{
    // Not steady state. Trigger: runtimes left and the span passed 2 x the bones in use + the slack. Bound: one free
    // and one new range per live runtime; every runtime gets a new offset, so each animated row is written again once.
    // The new ranges start at 0 and follow each other: the span equals the bones in use.
    for (const uint32_t runtimeId : m_LiveRuntimes)
        m_Ranges.Free(m_Slots[runtimeId].Range);
    m_SpanBones = 0;
    for (const uint32_t runtimeId : m_LiveRuntimes)
    {
        Slot& slot = m_Slots[runtimeId];
        slot.Range = m_Ranges.Allocate(slot.Range.Size);
        slot.Contents = {};
        assert(slot.Range.IsValid() && "a pack makes the ranges again in the space that it freed");
        m_SpanBones = (std::max)(m_SpanBones, slot.Range.Offset + slot.Range.Size);
    }
}

bool SkinPaletteAtlas::HoldFrameThrough(uint64_t endBone)
{
    if (endBone <= m_FrameEndBone)
        return true;
    if (!m_Pool)
        return false;
    const size_t bytes = static_cast<size_t>(endBone - m_FrameEndBone) * kBytesPerBone;
    if (!m_Pool->MakeRoomInFrame(FrameWriteUsage::BonePalette, bytes, kPaletteAlignment))
        return false;
    const PerFrameWritePool::Allocation allocation =
        m_Pool->Allocate(FrameWriteUsage::BonePalette, bytes, kPaletteAlignment);
    // The atlas is the ring's only writer, so its parts follow each other from offset 0. A bone is a multiple of the
    // alignment, so no padding comes between them.
    if (!allocation.IsValid() || allocation.offset != static_cast<size_t>(m_FrameEndBone) * kBytesPerBone)
        return false;
    m_FrameBlocks.push_back(
        FrameBlock{m_FrameEndBone, endBone, allocation.buffer, static_cast<float*>(allocation.ptr)});
    m_FrameEndBone = endBone;
    return true;
}

const SkinPaletteAtlas::FrameBlock* SkinPaletteAtlas::BlockHolding(uint64_t firstBone, uint32_t boneCount) const
{
    for (const FrameBlock& block : m_FrameBlocks)
    {
        if (firstBone < block.EndBone)
            return firstBone + boneCount <= block.EndBone ? &block : nullptr;
    }
    return nullptr;
}

void SkinPaletteAtlas::WriteChangedPalette(RangeContents* contents, uint64_t firstBone, const SkinPalette& palette,
                                           uint32_t boneCount)
{
    const FrameBlock* block = contents ? BlockHolding(firstBone, boneCount) : nullptr;
    const RangeContent content = block ? RangeContent{block->Ring, palette.GetVersion()} : RangeContent{};
    if (block && (*contents)[m_RingSlot] == content)
    {
        assert(SampledRowsMatch(*block, firstBone, palette, boneCount) &&
               "the range holds other rows than this palette: a producer kept the reference of SkinPalette::Write, or "
               "another writer used the range");
        return;
    }
    WritePalette(firstBone, palette, boneCount);
    if (contents)
        (*contents)[m_RingSlot] = content;
}

bool SkinPaletteAtlas::SampledRowsMatch(const FrameBlock& block, uint64_t firstBone, const std::vector<float>& matrices,
                                        uint32_t boneCount) const
{
    if (m_LiveRuntimes.empty() || m_PublishedInFrame != 1u + m_Frame % m_LiveRuntimes.size())
        return true;
    for (uint32_t bone = 0; bone < boneCount; ++bone)
    {
        float rows[BonePaletteLayout::kFloatsPerBone];
        BonePaletteLayout::PackMat4ToRows(matrices.data() + bone * kFloatsPerMatrix, rows);
        if (std::memcmp(rows, block.RowsAt(firstBone + bone), sizeof(rows)) != 0)
            return false;
    }
    return true;
}

void SkinPaletteAtlas::WritePalette(uint64_t firstBone, const std::vector<float>& matrices, uint32_t boneCount)
{
    m_CurrentFrameWrittenBones += boneCount;
    uint64_t bone = firstBone;
    uint64_t written = 0;
    for (const FrameBlock& block : m_FrameBlocks)
    {
        if (written == boneCount)
            return;
        if (bone >= block.EndBone)
            continue;
        const uint64_t count = (std::min)(static_cast<uint64_t>(boneCount) - written, block.EndBone - bone);
        float* rows = block.RowsAt(bone);
        for (uint64_t i = 0; i < count; ++i)
        {
            BonePaletteLayout::PackMat4ToRows(matrices.data() + (written + i) * kFloatsPerMatrix,
                                              rows + i * BonePaletteLayout::kFloatsPerBone);
        }
        bone += count;
        written += count;
    }
}

} // namespace GameEngine::Engine::Renderer
