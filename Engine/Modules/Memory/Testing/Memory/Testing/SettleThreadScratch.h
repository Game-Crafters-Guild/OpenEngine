#pragma once

#include "Memory/ScratchScope.h"

namespace GameEngine::Memory::Testing
{

/// Drops the block that a spike left in the calling thread's scratch arena, and keeps a first block.
/// The arena drops such a block one to two windows of 1024 outermost closes after the spike, and the
/// next scope then allocates, so a test that counts allocations can count one that an earlier test caused.
/// Call it with no scope open, after the setup and before the frames that warm the path.
///
///     Memory::Testing::SettleThreadScratch();
///     WarmTheFrames();
///     const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
inline void SettleThreadScratch()
{
    // RetentionWindow::kResetsPerWindow twice, then kBookkeepingCloses (ScratchScope.cpp). ScratchScopeTests pins
    // the sum.
    constexpr int kCloses = 2 * 1024 + 64;
    for (int close = 0; close < kCloses; ++close)
        ScratchScope scope;
    ScratchScope firstBlock;
    firstBlock.Allocate(1);
}

} // namespace GameEngine::Memory::Testing
