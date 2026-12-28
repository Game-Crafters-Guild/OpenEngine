#pragma once

// SkinPaletteAtlas: shared GPU buffer (SSBO) holding bone palettes for all
// skinned entity instances. The vertex shader fetches a contiguous range
// of bone slots at the offset of the instance. Equal poses can read the same range.
//
// Storage layout: each bone slot is 3 vec4 rows (mat3x4 — top 3 rows of
// a column-major mat4 with the implied (0,0,0,1) bottom row dropped).
// 12 floats / 48 bytes per bone, mathematically lossless for affine
// transforms. See Engine/Include/Engine/Rendering/BonePaletteLayout.h
// and Engine/Modules/Rendering/Shaders/Includes/bone_palette.glsl for
// the canonical layout definition shared between CPU and GPU.
//
// Ranges: each runtime that publishes (Upload or Reserve) owns one range and keeps it while it publishes in
// every frame, so no other runtime's offset moves. A runtime that publishes nothing frees its range at the next
// BeginFrame, which packs the ranges from 0 when their span passes 2 x the bones in use + kCompactionSlackBones.
//
// Ownership:
//   - Owned by RenderServices.
//   - The frame's buffer comes from PerFrameWritePool (BonePalette usage class). It holds the identity block and every
//     range that an instance reads. Upload writes a range only when that buffer does not hold the palette's version.
//     A group of equal poses keeps one range per runtime for splits.
//
// Thread safety:
//   - All publications and reads of the slot table run on one thread in the update phase.

#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/SkinPalette.h"
#include "Logger/Logger.h"
#include "Memory/RangeAllocator.h"
#include "Rendering/Core/Handle.h"
#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{
// Result of allocating space for a skeleton's palette in the atlas.
struct PaletteAllocation
{
    uint32_t offsetInFloats = 0; // Offset (in float units) into the atlas SSBO
    uint32_t boneCount = 0;      // Number of bones in this allocation
    bool valid = false;

    // Offset in bone-slot units (for shader indexing into the rows[]
    // array via the bone_palette.glsl helpers). One bone slot = 3 vec4
    // rows = 12 floats.
    uint32_t OffsetInBones() const { return offsetInFloats / BonePaletteLayout::kFloatsPerBone; }
};

class SkinPaletteAtlas
{
  public:
    SkinPaletteAtlas();

    // Frees the ranges that published nothing in the last frame, packs sparse ranges and provides the identity block.
    // First grows the ring to hold the identity block, every range and the bones of `frameBoneCount` that have no
    // range, so that growth copies nothing.
    void BeginFrame(PerFrameWritePool& pool, size_t frameBoneCount);

    /// Finalize this frame's overflow telemetry and log once per overflow episode.
    /// Call once per frame in the update phase, after all palette producers finish.
    void EndFrame();

    static constexpr uint32_t kIdentityBoneCount = 256;

    // Atlas bytes per bone slot (3 vec4 rows).
    static constexpr size_t kBytesPerBone = BonePaletteLayout::kFloatsPerBone * sizeof(float);

    // Bone-slot offset of the identity block that every frame's buffer holds.
    // A producer whose Upload/Reserve is REFUSED publishes this offset rather
    // than leaving the runtime's current-frame offset naming last frame's
    // slot: the refusing frame renders bind pose, instead of skinning the
    // entity with whichever runtime now owns that slot.
    static constexpr uint32_t kIdentityPaletteOffsetBones = 0;

    // Bones of span past twice the bones in use that BeginFrame accepts before it packs the ranges
    // (768 KiB of ring at 48 bytes a bone).
    static constexpr uint64_t kCompactionSlackBones = 16384;

    // Publish the first `boneCount` matrices of `palette` for `runtimeId`. Packs each matrix into 3 vec4 rows
    // (BonePaletteLayout) of the runtime's range, unless the range holds this version of the palette in this frame's
    // buffer. Returns the offset for shader binding; invalid for runtime 0, no bones, a palette that holds fewer
    // matrices, or no room.
    PaletteAllocation Upload(uint32_t runtimeId, const SkinPalette& palette, uint32_t boneCount);

    // The range of `runtimeId` without writing data: the GPU skinning and retarget passes write it.
    // Returns the offset in bone-slot units, or UINT32_MAX on failure.
    uint32_t Reserve(uint32_t runtimeId, uint32_t boneCount);

    /// Let a first-time reader use the owner's pose and lend its reserved range to the group.
    /// Returns the shared offset in bones, or UINT32_MAX if the two reservations cannot share.
    uint32_t ShareReservation(uint32_t ownerId, uint32_t readerId);

    // Get the atlas buffer handle for the current frame (for shader binding).
    Rendering::BufferHandle GetBuffer() const
    {
        return m_Pool ? m_Pool->GetBuffer(FrameWriteUsage::BonePalette) : Rendering::BufferHandle{};
    }

    // Byte size of the buffer GetBuffer returns — descriptor writes need an
    // explicit range and the pool's capacity is that range.
    uint64_t GetBufferBytes() const
    {
        return m_Pool ? m_Pool->GetCapacity(FrameWriteUsage::BonePalette) : 0;
    }

    // LAST frame's atlas, read by the TAA skinned motion-vector pass to
    // evaluate the previous skinned pose. Pair every use with
    // HasPreviousFrame(): on the first frame after startup or a device
    // rebuild there is no previous pose, and callers must fall back to the
    // current palette on both endpoints (zero pose motion) rather than
    // sampling undefined bytes.
    Rendering::BufferHandle GetPreviousBuffer() const
    {
        return m_Pool ? m_Pool->GetPreviousBuffer(FrameWriteUsage::BonePalette)
                      : Rendering::BufferHandle{};
    }

    bool HasPreviousFrame() const
    {
        return m_Pool && m_Pool->HasPreviousFrameBuffer(FrameWriteUsage::BonePalette);
    }

    size_t GetPreviousCapacityBytes() const
    {
        return m_Pool ? m_Pool->GetPreviousCapacity(FrameWriteUsage::BonePalette) : 0;
    }

    // Full extent of the current frame's atlas ring, for descriptor binds that
    // index it by bone offset rather than sub-allocating a range.
    size_t GetCapacityBytes() const
    {
        return m_Pool ? m_Pool->GetCapacity(FrameWriteUsage::BonePalette) : 0;
    }

    /// Current-frame publish and overflow counters and caller bone capacity.
    uint32_t GetCurrentFrameAllocCount() const { return m_CurrentFrameAllocCount; }
    uint32_t GetCurrentFrameTotalBones() const { return m_CurrentFrameTotalBones; }
    /// Bones that the CPU wrote into this frame's buffer, the identity block included. 0 when each ring slot already
    /// holds every published pose.
    uint32_t GetCurrentFrameWrittenBones() const { return m_CurrentFrameWrittenBones; }
    uint32_t GetCurrentFrameDroppedCount() const { return m_CurrentFrameDroppedCount; }
    uint32_t GetCurrentFrameDroppedBones() const { return m_CurrentFrameDroppedBones; }
    size_t GetMaxBoneCapacity() const { return BoneCapacityFromBytes(MaxCapacityBytes()); }

  private:
    static constexpr size_t kPaletteAlignment = 16;

    // What a range holds in one ring slot: the palette that the CPU wrote last and the ring buffer that got it. A
    // device gives no buffer handle twice, so a replaced ring matches no content. Default: unknown bytes.
    struct RangeContent
    {
        Rendering::BufferHandle Ring{};
        uint64_t PaletteVersion = 0;
        bool operator==(const RangeContent&) const = default;
    };
    using RangeContents = std::array<RangeContent, Rendering::FrameBufferAllocator::kMaxRingSlots>; // by ring slot

    // The range of one runtime and the frame it last published in.
    struct Slot
    {
        Memory::RangeAllocator::Allocation Range{};
        RangeContents Contents{};  // of Range, also when another runtime of the group wrote it
        uint32_t LivePosition = 0; // index in m_LiveRuntimes while Range is valid
        uint32_t FrameSlot = 0;   // pose owner until a split, then the range this runtime writes
        uint32_t NextSpare = 0;   // the owner heads the list of idle ranges in its group
        uint8_t PublishedFrame = 0;
        bool Republished = false;

        // An unpublished range lives only until the next BeginFrame, so the low byte suffices.
        bool PublishedIn(uint64_t frame) const
        {
            return Range.IsValid() && PublishedFrame == static_cast<uint8_t>(frame);
        }
    };

    // One part of this frame's ring that the atlas holds, in bone slots from the start of the ring. A ring that
    // grows in the frame starts a new part; the parts before it stay mapped until the next BeginFrame.
    struct FrameBlock
    {
        uint64_t FirstBone = 0;
        uint64_t EndBone = 0;
        Rendering::BufferHandle Ring{};
        float* Rows = nullptr;

        float* RowsAt(uint64_t bone) const { return Rows + (bone - FirstBone) * BonePaletteLayout::kFloatsPerBone; }
    };

    // Where a publish put a palette.
    struct Publication
    {
        uint32_t OffsetBones = UINT32_MAX; // UINT32_MAX: refused
        RangeContents* Contents = nullptr; // null for a range that lives for this frame only
    };

    static constexpr size_t BoneCapacityFromBytes(size_t capacityBytes)
    {
        const size_t totalSlots = capacityBytes / kBytesPerBone;
        return totalSlots > kIdentityBoneCount ? totalSlots - kIdentityBoneCount : 0;
    }

    size_t MaxCapacityBytes() const;
    void RecordOverflow(uint32_t boneCount);
    // The range of `runtimeId`, with a range of `boneCount` made when it has none; refused when the ring has no room
    // for it. Contents stays valid until the next publish.
    Publication PublishSlot(uint32_t runtimeId, uint32_t boneCount);
    void FreeSlot(uint32_t runtimeId);
    void FreeUnpublishedSlots();
    void PackSlots();
    // Holds this frame's ring up to `endBone`; false when the ring cannot grow.
    bool HoldFrameThrough(uint64_t endBone);
    // The part of this frame's ring that holds the whole range; null when the range crosses two parts.
    const FrameBlock* BlockHolding(uint64_t firstBone, uint32_t boneCount) const;
    // Writes `palette` at `firstBone` unless `contents` says that this frame's buffer holds it there.
    void WriteChangedPalette(RangeContents* contents, uint64_t firstBone, const SkinPalette& palette,
                             uint32_t boneCount);
    void WritePalette(uint64_t firstBone, const std::vector<float>& matrices, uint32_t boneCount);
    // Debug check of a skipped write: reads the rows of one runtime of each frame back, in turn. True when they are
    // `matrices`, and for every other runtime.
    bool SampledRowsMatch(const FrameBlock& block, uint64_t firstBone, const std::vector<float>& matrices,
                          uint32_t boneCount) const;

    // Room that the constructor reserves: a warm frame asks the heap for nothing, and the containers below grow only
    // when a count passes this and its highest value so far.
    static constexpr uint32_t kReservedRuntimes = 256;

    PerFrameWritePool* m_Pool = nullptr;
    // Range records grow only at a new peak. Bound: 2 x the most simultaneous ranges + 1,
    // including writes with different joint counts for the same runtime in a frame.
    Memory::RangeAllocator m_Ranges;
    std::vector<Slot> m_Slots; // by runtime id
    // Runtime ids that hold a range. Grows at a first publish past the highest live count so far.
    std::vector<uint32_t> m_LiveRuntimes;
    // Grows when a frame makes more new ranges past the span than any frame before. Bound: 2 + the most new ranges
    // past the span in one frame (the identity block, the span, one block for each such range).
    std::vector<FrameBlock> m_FrameBlocks;
    SkinPalette m_IdentityPalette;      // the identity matrices of the identity block
    RangeContents m_IdentityContents{}; // of the identity block
    uint32_t m_RingSlot = 0;            // the pool's ring slot of this frame
    uint64_t m_Frame = 0;               // BeginFrame count
    uint32_t m_PublishedInFrame = 0;    // runtimes with a range that published in m_Frame
    uint64_t m_UsedBones = 0;    // bones in the ranges of live runtimes
    uint64_t m_SpanBones = 0;    // end of the highest range made since the last pack
    uint64_t m_FrameEndBone = 0; // bone slots this frame's ring holds
    uint32_t m_CurrentFrameAllocCount = 0;
    uint32_t m_CurrentFrameTotalBones = 0;
    uint32_t m_CurrentFrameWrittenBones = 0;
    uint32_t m_CurrentFrameDroppedCount = 0;
    uint32_t m_CurrentFrameDroppedBones = 0;
    size_t m_CurrentFrameOverflowLimitBytes = 0;
    size_t m_CurrentFrameOverflowSlotBytes = 0;
    bool m_FrameActive = false;
    bool m_OverflowWarnedInEpisode = false;
};

} // namespace Engine::Renderer
} // namespace GameEngine
