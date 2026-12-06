// The size of the GPU culling's one visibility buffer: 4 B per row per slice, in 64 bits.

#include <gtest/gtest.h>

#include "Source/Core/RowPathLimits.h"

#include <cstdint>

using namespace GameEngine::Rendering;

TEST(GPUCullingVisibilityBytes, HoldsFourBytesPerEntryAndAMinimum)
{
    EXPECT_EQ(VisibilityBufferBytes(0u), 4096u);
    EXPECT_EQ(VisibilityBufferBytes(1000u), 4096u);
    EXPECT_EQ(VisibilityBufferBytes(2000u), 8000u);
}

// The entries of every slice of a frame can pass 32 bits: 16,777,216 rows over 300 slices.
TEST(GPUCullingVisibilityBytes, CountsEntriesPast32Bits)
{
    constexpr uint64_t kEntries = uint64_t{1u << 24} * 300u;
    EXPECT_EQ(VisibilityBufferBytes(kEntries), kEntries * 4u);
}
