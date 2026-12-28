#include "RowPassRecorder.h"

#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"

namespace GameEngine
{
namespace Rendering
{

namespace
{
using RowRegion  = GPUDrawStreamBuilder::RowPassPushConstants;
using SliceStats = GPUDrawStreamBuilder::ScatterSliceStats;

// The head and the two caster class blocks. A split slice has no tail, so this is the most a slice has.
constexpr uint32_t kMaxRowRegions = 3;

constexpr uint32_t kCompactGroupSize = 64; // local_size_x of draw_stream_group_compact.comp

// What one thread of a row pass handles.
enum class RowPassDomain
{
    Rows,    // a table row
    Records, // a capacity slot of the slice
};

uint32_t DispatchGroups(uint32_t threads, uint32_t groupSize)
{
    return (threads + groupSize - 1u) / groupSize;
}

struct RowRegions
{
    std::array<RowRegion, kMaxRowRegions> Regions{};
    uint32_t                              Count = 0;

    // The span points into this object; the object must outlive the span. View() of a temporary does not compile.
    std::span<const RowRegion> View() const& { return std::span(Regions).first(Count); }
    std::span<const RowRegion> View() const&& = delete;
};

// The word of the slice's stats row at byte `field` of ScatterSliceStats. A slice past the last stats row has none.
uint32_t RecordSumWord(const RowPassRecorder& call, uint32_t slice, size_t field)
{
    const uint32_t row = call.StatsBase + slice;
    return row < GPUDrawStreamBuilder::kStatsSliceCapacity
               ? row * call.StatsRowWords + static_cast<uint32_t>(field / sizeof(uint32_t))
               : GPUDrawStreamBuilder::kNoRecordSum;
}

RowRegion MakeRowRegion(const RowPassRecorder& call, const RowPassTable& table, uint32_t cursorBase, uint32_t srcRecordBase,
                        uint32_t dstRecordBase)
{
    RowRegion region{};
    region.recordCount   = call.ClassLayout.blockRecords;
    region.rowCount      = table.Rows;
    region.cursorBase    = cursorBase;
    region.countBase     = cursorBase + table.Rows;
    region.rowSumBase    = region.countBase + table.Runs;
    region.recordSumWord = GPUDrawStreamBuilder::kNoRecordSum;
    region.srcRecordBase = srcRecordBase;
    region.dstRecordBase = dstRecordBase;
    return region;
}

RowRegions CollectRowRegions(const RowPassRecorder& call, uint32_t slice, const RowPassTable& table)
{
    const CasterClassLayout& layout = call.ClassLayout;
    const uint32_t cursorBase = call.CallCursorBase + call.CursorOffset[slice];

    RowRegions out;
    RowRegion& head = out.Regions[out.Count++];
    head = MakeRowRegion(call, table, cursorBase, call.RecordBase(slice), call.RecordBase(call.HeadDrawBlock + slice));
    head.recordSumWord = RecordSumWord(call, slice, offsetof(SliceStats, headRecords));
    if (const uint32_t tail = call.TailIndex[slice]; tail != GPUDrawStreamBuilder::kNoTailBlock)
    {
        RowRegion& region = out.Regions[out.Count++];
        region = MakeRowRegion(call, table, cursorBase + layout.cursorHalfStride,
                               call.RecordBase(call.TailStagingBlock + tail), call.RecordBase(call.TailDrawBlock + tail));
        region.pairedRecords = 1u; // the scatter claims tail records in pairs
        region.recordSumWord = RecordSumWord(call, slice, offsetof(SliceStats, tailRecords));
        return out;
    }
    if (const uint32_t classIndex = call.ClassIndex[slice]; classIndex != GPUDrawStreamBuilder::kNoCasterClassBlock)
    {
        for (const uint32_t casterClass : {kStaticCasterClass, kDynamicCasterClass})
        {
            RowRegion& region = out.Regions[out.Count++];
            region = MakeRowRegion(call, table, layout.CursorBase(cursorBase, casterClass),
                                   layout.StagingRecordBase(classIndex, casterClass),
                                   layout.DrawRecordBase(classIndex, casterClass));
            if (casterClass == kStaticCasterClass)
                region.recordSumWord = RecordSumWord(call, slice, offsetof(SliceStats, staticRecords));
        }
    }
    return out;
}

// Dispatches `pipeline` once for each region of each slice that the scatter dispatched.
void DispatchRowPass(CommandList& commands, const RowPassRecorder& call, PipelineHandle pipeline, RowPassDomain domain)
{
    commands.SetPipeline(pipeline);
    for (uint32_t s = 0; s < static_cast<uint32_t>(call.Slices.size()); ++s)
    {
        const RowPassTable& table = call.Tables[static_cast<size_t>(call.Slices[s].table)];
        // The scatter dispatched no slice that is deferred or whose table has no row.
        if ((!call.Deferred.empty() && call.Deferred[s]) || table.Rows == 0u || !table.Set.IsValid())
            continue;
        const uint32_t groups = domain == RowPassDomain::Rows
                                    ? DispatchGroups(table.Rows, GPUDrawStreamBuilder::kRowsPerSumBlock)
                                    : DispatchGroups(call.ClassLayout.blockRecords, kCompactGroupSize);
        const RowRegions regions = CollectRowRegions(call, s, table);
        for (const RowRegion& region : regions.View())
        {
            commands.SetPushConstants(region);
            commands.BindDescriptorSet(0, table.Set, pipeline);
            commands.Dispatch(groups, 1, 1);
        }
    }
}
} // namespace

void RowPassRecorder::Record(CommandList& commands, PipelineHandle rowSums, PipelineHandle compact) const
{
    DispatchRowPass(commands, *this, rowSums, RowPassDomain::Rows);
    if (!compact.IsValid())
        return;
    commands.Barrier(ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64_t>(PipelineStageMask::ComputeShader),
        static_cast<uint64_t>(PipelineStageMask::ComputeShader),
        static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
        static_cast<uint64_t>(ResourceAccessMask::ShaderRead)
            | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite)));
    DispatchRowPass(commands, *this, compact, RowPassDomain::Records);
}

} // namespace Rendering
} // namespace GameEngine
