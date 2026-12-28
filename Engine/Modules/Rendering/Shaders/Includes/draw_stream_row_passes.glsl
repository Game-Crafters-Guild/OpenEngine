#ifndef GE_DRAW_STREAM_ROW_PASSES_GLSL
#define GE_DRAW_STREAM_ROW_PASSES_GLSL

// The descriptor set, the push constants and the row sums of the two row passes of a draw stream:
// draw_stream_row_sums.comp writes the sums, draw_stream_group_compact.comp reads them.
//
// The scatter claims each slice region (head, crossfade tail or caster class block) in rows: one cursor per
// (class, mesh, parity) row of the slice's batch table. The records before a row of the draw block are the live
// records of all rows before it in its run, and a run can hold thousands of rows. The sums give that count in a
// fixed number of reads. A region keeps three arrays in the cursor arena, from rowSumBase:
//   one entry per row     live records of the rows before it in its block of kRowsPerSumBlock rows
//   one entry per block   live records of the blocks before it in its group of kBlocksPerSumGroup blocks
//   one entry per group   live records of the groups before it
// The three entries of a row add up to the live records of the region before that row.

// MUST match GPUDrawStreamBuilder::kRowsPerSumBlock and kBlocksPerSumGroup.
const uint kRowsPerSumBlock   = 128u;
const uint kBlocksPerSumGroup = 128u;

// Mirrors GPUDrawStreamBuilder::BatchTableEntry (16 B std430); the slice's
// scatter table, rows sorted by (classKey, orderedMeshAxis | parity).
struct BatchTableEntry {
    uint materialIndex;
    uint meshIndex;      // ordered mesh axis | parity bit 24 (unused here)
    uint recordOffset;   // slice-relative exclusive prefix of capacities
    uint capacity;       // snapshot live-instance count
};

layout(set = 0, binding = 0, std430) restrict readonly buffer BatchTableBuffer {
    BatchTableEntry batchTable[];
};

// Shared cursor arena. Of one region: the row cursors that the scatter claimed (read), the draw count of each
// run (the DrawIndexedIndirectCount count slots, written by the compaction) and the row sums.
// No invocation of a row pass reads what another one of the same dispatch writes, so the buffer is not coherent.
layout(set = 0, binding = 2, std430) restrict buffer BatchCursorsBuffer {
    uint cursors[];
};

// Mirrors GPUDrawStreamBuilder::RowPassPushConstants.
layout(push_constant) uniform PushConstants {
    uint recordCount;    // slice capacity domain (snapshotRecords)
    uint rowCount;       // slice table rows
    uint cursorBase;     // arena-absolute base of the region's row cursors
    uint countBase;      // arena-absolute base of the region's run count slots
    uint srcRecordBase;  // arena-absolute staging block base (scatter output)
    uint dstRecordBase;  // arena-absolute draw block base (consumer input)
    // != 0 for a crossfade TAIL region. The tail has the same row layout as the
    // head — same table, same recordOffsets, same runs — so it runs through
    // the same shaders, with one difference: its records are claimed in PAIRS,
    // so the written prefix is always even. A row whose capacity is odd and
    // whose tail filled would otherwise report one slot the scatter refused to
    // write, and that unwritten record would compact into the draw block.
    uint pairedRecords;
    uint rowSumBase;     // arena-absolute base of the region's row sums
    uint recordSumWord;  // word of the slice's stats row that counts the region's claims, or kNoRecordSum
} pc;

#ifdef GE_COUNT_ROW_READS
// Test builds only: the most cursor and sum entries that one invocation read.
layout(set = 0, binding = 6, std430) restrict coherent buffer RowReadsBuffer {
    uint mostRowReads;
};
uint g_RowReads = 0u;
void CountRowRead() { ++g_RowReads; }
void ReportRowReads() { atomicMax(mostRowReads, g_RowReads); }
#else
void CountRowRead() {}
void ReportRowReads() {}
#endif

uint ReadCursor(uint slot) {
    CountRowRead();
    return cursors[slot];
}

// The records of a row that the scatter wrote. A cursor can exceed the row's capacity when the captured-snapshot
// invariant breaks (the overflow tripwire fired at scatter time); min() drops those claims for one frame.
uint LiveOfClaims(uint row, uint claims) {
    uint live = min(claims, batchTable[row].capacity);
    return (pc.pairedRecords != 0u) ? (live & ~1u) : live;
}

uint RowLive(uint row) {
    return LiveOfClaims(row, ReadCursor(pc.cursorBase + row));
}

uint BlockSumBase() { return pc.rowSumBase + pc.rowCount; }
uint SumBlockCount() { return (pc.rowCount + kRowsPerSumBlock - 1u) / kRowsPerSumBlock; }
uint GroupSumBase() { return BlockSumBase() + SumBlockCount(); }
uint SumGroupCount() { return (SumBlockCount() + kBlocksPerSumGroup - 1u) / kBlocksPerSumGroup; }

// The live records of the region before `row`.
uint LiveBeforeRow(uint row) {
    uint block = row / kRowsPerSumBlock;
    return ReadCursor(pc.rowSumBase + row) + ReadCursor(BlockSumBase() + block)
         + ReadCursor(GroupSumBase() + block / kBlocksPerSumGroup);
}

#endif
