#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace GameEngine
{
namespace Rendering
{

class CommandList;

// Mirrors VkDrawIndexedIndirectCommand. 5 uint32s = 20 bytes per record.
inline constexpr uint32_t kDrawCommandStride = 5 * sizeof(uint32_t);

inline constexpr uint32_t kStaticCasterClass  = static_cast<uint32_t>(GPUDrawStreamBuilder::CasterClass::Static);
inline constexpr uint32_t kDynamicCasterClass = static_cast<uint32_t>(GPUDrawStreamBuilder::CasterClass::Dynamic);

// Where one scatter call puts the class blocks of the slices that split caster classes.
// A split slice has no tail, so its static and dynamic cursor halves follow its head half.
struct CasterClassLayout
{
    uint32_t callRecordBase   = 0;
    uint32_t blockRecords     = 0;
    uint32_t stagingBlock     = 0;
    uint32_t drawBlock        = 0;
    uint32_t cursorHalfStride = 0;

    uint32_t CursorBase(uint32_t sliceCursorBase, uint32_t casterClass) const
    {
        return sliceCursorBase + cursorHalfStride * (1u + casterClass);
    }
    uint32_t StagingRecordBase(uint32_t classIndex, uint32_t casterClass) const
    {
        return callRecordBase + (stagingBlock + 2u * classIndex + casterClass) * blockRecords;
    }
    uint32_t DrawRecordBase(uint32_t classIndex, uint32_t casterClass) const
    {
        return callRecordBase + (drawBlock + 2u * classIndex + casterClass) * blockRecords;
    }
    // The class segment of one row or run. Absent (maxDrawCount 0) for a slice with no class blocks.
    GPUDrawStreamBuilder::BatchDrawSegment Segment(uint32_t classIndex, uint32_t sliceCursorBase,
                                                   uint32_t casterClass, uint32_t recordOffset,
                                                   uint32_t countSlot, uint32_t capacity) const
    {
        GPUDrawStreamBuilder::BatchDrawSegment segment{};
        if (classIndex == GPUDrawStreamBuilder::kNoCasterClassBlock)
            return segment;
        segment.cmdByteOffset =
            static_cast<size_t>(DrawRecordBase(classIndex, casterClass) + recordOffset) * kDrawCommandStride;
        segment.countByteOffset =
            static_cast<size_t>(CursorBase(sliceCursorBase, casterClass) + countSlot) * sizeof(uint32_t);
        segment.maxDrawCount = capacity;
        return segment;
    }
};

// One batch table of a scatter call. Every slice that reads the table shares the set.
struct RowPassTable
{
    DescriptorSetHandle Set{}; // invalid: the slices of the table run no row pass and draw nothing
    uint32_t            Rows = 0;
    uint32_t            Runs = 0;
};

// Records the passes that run over the rows of each slice of one scatter call: the row sums, then the compaction.
// A slice's regions are its head, then its crossfade tail or its two caster class blocks. All regions of a slice
// have the row layout of its table.
struct RowPassRecorder
{
    std::span<const GPUDrawStreamBuilder::SliceRegistration> Slices;
    std::span<const uint8_t>  Deferred;     // by slice; empty when the call defers none
    std::span<const uint32_t> TailIndex;    // by slice; kNoTailBlock without a tail
    std::span<const uint32_t> ClassIndex;   // by slice; kNoCasterClassBlock without class blocks
    std::span<const uint32_t> CursorOffset; // by slice, from CallCursorBase
    std::array<RowPassTable, 2> Tables;     // by SliceTable
    uint32_t CallCursorBase   = 0;
    uint32_t HeadDrawBlock    = 0; // the record blocks count from the call's record base
    uint32_t TailStagingBlock = 0;
    uint32_t TailDrawBlock    = 0;
    uint32_t StatsBase        = 0; // stats row of slice 0
    uint32_t StatsRowWords    = 0;
    CasterClassLayout ClassLayout; // also the record base, the records per block and the cursor half stride

    uint32_t RecordBase(uint32_t block) const { return ClassLayout.callRecordBase + block * ClassLayout.blockRecords; }

    // Records the row sums and, with a valid `compact`, a barrier and the compaction. The caller makes the writes of
    // the scatter visible before the call, and those of the last pass after it.
    void Record(CommandList& commands, PipelineHandle rowSums, PipelineHandle compact) const;
};

} // namespace Rendering
} // namespace GameEngine
