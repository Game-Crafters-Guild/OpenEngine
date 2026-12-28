// Tests for SkinPaletteAtlas: per-frame bone palette atlas SSBO for instanced
// skinned draws. Validates allocation, offset tracking, buffer reuse, and
// integration with PerFrameWritePool.

#include <gtest/gtest.h>

#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

#include "SharedHeadlessDevice.h"

class SkinPaletteAtlasTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_device = MakeHeadlessDevice();
        if (!m_device)
            GTEST_SKIP() << "No Vulkan device available";
        PerFrameWritePoolConfig cfg{};
        cfg.FramesInFlight = 2;
        ASSERT_TRUE(m_pool.Initialize(m_device.get(), cfg));
    }

    void TearDown() override
    {
        m_pool.Shutdown();
        if (m_device)
            m_device->Shutdown();
    }

    // Create a test palette: boneCount identity matrices.
    SkinPalette MakeIdentityPalette(uint32_t boneCount)
    {
        SkinPalette palette;
        std::vector<float>& data = palette.Write();
        data.assign(boneCount * 16, 0.0f);
        for (uint32_t i = 0; i < boneCount; ++i)
        {
            data[i * 16 + 0] = 1.0f;  // m[0][0]
            data[i * 16 + 5] = 1.0f;  // m[1][1]
            data[i * 16 + 10] = 1.0f; // m[2][2]
            data[i * 16 + 15] = 1.0f; // m[3][3]
        }
        return palette;
    }

    std::unique_ptr<IDevice> m_device;
    PerFrameWritePool m_pool;
    SkinPaletteAtlas m_atlas;
};

TEST_F(SkinPaletteAtlasTest, MultipleUploads_GetContiguousOffsets)
{
    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 96);

    auto pal1 = MakeIdentityPalette(32);
    auto pal2 = MakeIdentityPalette(64);

    auto alloc1 = m_atlas.Upload(1, pal1, 32);
    auto alloc2 = m_atlas.Upload(2, pal2, 64);

    EXPECT_TRUE(alloc1.valid);
    EXPECT_TRUE(alloc2.valid);

    // Second allocation should start after the first.
    EXPECT_GT(alloc2.offsetInFloats, alloc1.offsetInFloats);
    EXPECT_GE(alloc2.OffsetInBones(), alloc1.OffsetInBones() + 32u);

    EXPECT_EQ(m_atlas.GetCurrentFrameAllocCount(), 2u);
    EXPECT_EQ(m_atlas.GetCurrentFrameTotalBones(), 96u);
}

TEST_F(SkinPaletteAtlasTest, Upload_TooFewMatricesOrZeroBones_ReturnsInvalid)
{
    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 0);

    const SkinPalette palette = MakeIdentityPalette(63);
    EXPECT_FALSE(m_atlas.Upload(1, palette, 64).valid);
    EXPECT_FALSE(m_atlas.Upload(1, palette, 0).valid);
}

// A runtime keeps its offset while it publishes in every frame, through Upload or Reserve, whatever other runtimes
// start or stop publishing.
TEST_F(SkinPaletteAtlasTest, ARuntimeKeepsItsOffsetWhileOthersComeAndGo)
{
    const SkinPalette palette = MakeIdentityPalette(64);

    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(1, palette, 32).valid);
    const uint32_t second = m_atlas.Reserve(2, 64);
    const PaletteAllocation third = m_atlas.Upload(3, palette, 16);
    ASSERT_NE(second, UINT32_MAX);
    ASSERT_TRUE(third.valid);

    // Runtime 1 stops, runtime 4 starts before the others, and runtimes 2 and 3 change producer.
    for (uint32_t frame = 1; frame < 4; ++frame)
    {
        m_pool.BeginFrame(frame);
        m_atlas.BeginFrame(m_pool, 0);
        ASSERT_TRUE(m_atlas.Upload(4, palette, 8).valid);
        EXPECT_EQ(m_atlas.Upload(2, palette, 64).OffsetInBones(), second) << "frame " << frame;
        EXPECT_EQ(m_atlas.Reserve(3, 16), third.OffsetInBones()) << "frame " << frame;
    }
}

// A runtime that published nothing in a frame frees its range at the next frame start, and a later runtime of the
// same size gets that range.
TEST_F(SkinPaletteAtlasTest, AFreedRangeIsReusedByTheNextRuntime)
{
    const SkinPalette palette = MakeIdentityPalette(32);

    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 0);
    const uint32_t first = m_atlas.Upload(1, palette, 32).OffsetInBones();
    const uint32_t second = m_atlas.Upload(2, palette, 32).OffsetInBones();

    m_pool.BeginFrame(1);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_EQ(m_atlas.Upload(2, palette, 32).OffsetInBones(), second);

    m_pool.BeginFrame(2);
    m_atlas.BeginFrame(m_pool, 0);
    EXPECT_EQ(m_atlas.Upload(2, palette, 32).OffsetInBones(), second);
    EXPECT_EQ(m_atlas.Upload(5, palette, 32).OffsetInBones(), first)
        << "the range of the runtime that left is free for the next one";
}

// Leaving runtimes reorder the live list. A runtime that a reorder moved, and the runtime that moves into its place
// when it leaves, still free their ranges when they leave.
TEST_F(SkinPaletteAtlasTest, RangesFreeWhenRuntimesLeaveAfterTheLiveListReorders)
{
    const SkinPalette palette = MakeIdentityPalette(16);

    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 0);
    const uint32_t first = m_atlas.Upload(1, palette, 16).OffsetInBones();
    ASSERT_TRUE(m_atlas.Upload(2, palette, 8).valid);
    ASSERT_TRUE(m_atlas.Upload(3, palette, 8).valid);

    // Runtime 1 leaves, so runtime 3 moves into its place; runtime 4 takes the range of runtime 1.
    m_pool.BeginFrame(1);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(2, palette, 8).valid);
    ASSERT_TRUE(m_atlas.Upload(3, palette, 8).valid);
    m_pool.BeginFrame(2);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(2, palette, 8).valid);
    ASSERT_TRUE(m_atlas.Upload(3, palette, 8).valid);
    ASSERT_EQ(m_atlas.Upload(4, palette, 16).OffsetInBones(), first) << "premise: runtime 4 reuses the range";

    // Runtime 3 leaves, then runtime 4 leaves.
    m_pool.BeginFrame(3);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(2, palette, 8).valid);
    ASSERT_TRUE(m_atlas.Upload(4, palette, 16).valid);
    m_pool.BeginFrame(4);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(2, palette, 8).valid);

    m_pool.BeginFrame(5);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(2, palette, 8).valid);
    EXPECT_EQ(m_atlas.Upload(5, palette, 16).OffsetInBones(), first)
        << "the range of runtime 4 is free when runtime 4 leaves";
}

// A runtime's first publish in a warm frame asks the heap for nothing while the runtimes fit the reserved room.
TEST_F(SkinPaletteAtlasTest, AFirstPublishInAWarmFrameAsksNoHeap)
{
    const SkinPalette palette = MakeIdentityPalette(8);
    for (uint32_t frame = 0; frame < 3; ++frame)
    {
        m_pool.BeginFrame(frame);
        m_atlas.BeginFrame(m_pool, 16);
        ASSERT_TRUE(m_atlas.Upload(1, palette, 8).valid);
        ASSERT_TRUE(m_atlas.Upload(2, palette, 8).valid);
    }

    m_pool.BeginFrame(3);
    uint64_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        m_atlas.BeginFrame(m_pool, 24);
        const bool published = m_atlas.Upload(1, palette, 8).valid &&
                               m_atlas.Upload(2, palette, 8).valid &&
                               m_atlas.Upload(3, palette, 8).valid;
        requests = scope.Count();
        ASSERT_TRUE(published);
    }
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u) << "the first publish of runtime 3 grew a container of the atlas";
}

// A runtime whose joint count changes gets a new range of the new size; no other runtime moves, and no two ranges
// overlap.
TEST_F(SkinPaletteAtlasTest, ARuntimeWhoseJointCountChangesMovesAlone)
{
    const SkinPalette palette = MakeIdentityPalette(12);

    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(1, palette, 4).valid);
    const uint32_t neighbor = m_atlas.Upload(2, palette, 4).OffsetInBones();

    m_pool.BeginFrame(1);
    m_atlas.BeginFrame(m_pool, 0);
    const uint32_t grown = m_atlas.Upload(1, palette, 12).OffsetInBones();
    EXPECT_EQ(m_atlas.Upload(2, palette, 4).OffsetInBones(), neighbor);
    EXPECT_TRUE(grown + 12u <= neighbor || neighbor + 4u <= grown)
        << "the grown range [" << grown << ", " << grown + 12u << ") overlaps its neighbor at " << neighbor;
}

// Ranges that runtimes left behind are packed at the next frame start when the span passes twice the bones in use
// plus the slack. After the pack the span equals the bones in use, so the next frames do not pack again.
TEST_F(SkinPaletteAtlasTest, SparseRangesArePackedAtTheNextFrame)
{
    constexpr uint32_t kLeavingBones = 2u * static_cast<uint32_t>(SkinPaletteAtlas::kCompactionSlackBones);
    const SkinPalette palette = MakeIdentityPalette(kLeavingBones);

    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_EQ(m_atlas.Upload(1, palette, kLeavingBones).OffsetInBones(), SkinPaletteAtlas::kIdentityBoneCount);
    ASSERT_EQ(m_atlas.Upload(2, palette, 100).OffsetInBones(),
              SkinPaletteAtlas::kIdentityBoneCount + kLeavingBones);

    // Runtime 1 leaves: its range frees at frame 2's start, and the span passes the bound.
    m_pool.BeginFrame(1);
    m_atlas.BeginFrame(m_pool, 0);
    ASSERT_TRUE(m_atlas.Upload(2, palette, 100).valid);

    for (uint32_t frame = 2; frame < 5; ++frame)
    {
        m_pool.BeginFrame(frame);
        m_atlas.BeginFrame(m_pool, 0);
        EXPECT_EQ(m_atlas.Upload(2, palette, 100).OffsetInBones(), SkinPaletteAtlas::kIdentityBoneCount)
            << "frame " << frame << ": the packed range starts above the identity block and stays there";
    }
    EXPECT_EQ(m_atlas.Upload(3, palette, 50).OffsetInBones(), SkinPaletteAtlas::kIdentityBoneCount + 100u)
        << "after the pack the span ends at the bones in use";

    // Runtime 2 leaves a hole far below the bound: runtime 3 keeps its offset.
    for (uint32_t frame = 5; frame < 8; ++frame)
    {
        m_pool.BeginFrame(frame);
        m_atlas.BeginFrame(m_pool, 0);
        EXPECT_EQ(m_atlas.Upload(3, palette, 50).OffsetInBones(), SkinPaletteAtlas::kIdentityBoneCount + 100u)
            << "frame " << frame << ": a span under the bound does not pack";
    }
}

class SkinPaletteAtlasOverflowTest : public ::testing::Test
{
  protected:
    static constexpr uint32_t kCallerBoneCapacity = 64;
    static constexpr size_t kPoolCapacityBytes =
        (static_cast<size_t>(SkinPaletteAtlas::kIdentityBoneCount) + kCallerBoneCapacity) *
        SkinPaletteAtlas::kBytesPerBone;

    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        PerFrameWritePoolConfig config{};
        config.FramesInFlight = 2;
        auto& bonePalette = config.usages[static_cast<size_t>(FrameWriteUsage::BonePalette)];
        bonePalette.capacityBytes = kPoolCapacityBytes;
        bonePalette.maxCapacityBytes = 0;
        ASSERT_TRUE(m_Pool.Initialize(m_Device.get(), config));
    }

    void TearDown() override
    {
        m_Pool.Shutdown();
        if (m_Device)
            m_Device->Shutdown();
    }

    SkinPalette MakeIdentityPalette(uint32_t boneCount) const
    {
        SkinPalette palette;
        std::vector<float>& matrices = palette.Write();
        matrices.assign(static_cast<size_t>(boneCount) * 16u, 0.0f);
        for (uint32_t boneIndex = 0; boneIndex < boneCount; ++boneIndex)
        {
            const size_t base = static_cast<size_t>(boneIndex) * 16u;
            matrices[base + 0] = 1.0f;
            matrices[base + 5] = 1.0f;
            matrices[base + 10] = 1.0f;
            matrices[base + 15] = 1.0f;
        }
        return palette;
    }

    static size_t CountAtlasOverflowWarnings(const std::vector<Logger::LogMessage>& records)
    {
        return static_cast<size_t>(std::count_if(
            records.begin(), records.end(),
            [](const Logger::LogMessage& record)
            {
                return record.Level == Logger::LogLevel::Warning &&
                       record.Message.find("SkinPaletteAtlas:") != std::string::npos;
            }));
    }

    static std::string FirstAtlasOverflowWarning(const std::vector<Logger::LogMessage>& records)
    {
        for (const Logger::LogMessage& record : records)
        {
            if (record.Level == Logger::LogLevel::Warning &&
                record.Message.find("SkinPaletteAtlas:") != std::string::npos)
            {
                return record.Message;
            }
        }
        return {};
    }

    std::unique_ptr<IDevice> m_Device;
    PerFrameWritePool m_Pool;
    SkinPaletteAtlas m_Atlas;
};

TEST_F(SkinPaletteAtlasOverflowTest, ASecondWorldCanSplitAFullPairWithoutDroppingEitherPose)
{
    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, kCallerBoneCapacity);
    const auto a = m_Atlas.Reserve(1, 32);
    const auto b = m_Atlas.Reserve(2, 32);
    ASSERT_NE(a, UINT32_MAX);
    ASSERT_NE(b, UINT32_MAX);
    ASSERT_EQ(m_Atlas.ShareReservation(1, 2), a);
    EXPECT_EQ(m_Atlas.Reserve(1, 32), b);
    EXPECT_EQ(m_Atlas.Reserve(1, 32), b);
    EXPECT_EQ(m_Atlas.Reserve(2, 32), a);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);

    m_Pool.BeginFrame(1);
    m_Atlas.BeginFrame(m_Pool, kCallerBoneCapacity);
    ASSERT_EQ(m_Atlas.Reserve(1, 32), a);
    ASSERT_EQ(m_Atlas.Reserve(1, 32), a);
    ASSERT_EQ(m_Atlas.Reserve(2, 32), b);
    EXPECT_EQ(m_Atlas.ShareReservation(1, 2), UINT32_MAX);
    EXPECT_EQ(m_Atlas.ShareReservation(2, 1), UINT32_MAX);
}

TEST_F(SkinPaletteAtlasOverflowTest, ASecondWriterLeavesRoomForTheRestOfTheCrowd)
{
    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, kCallerBoneCapacity);
    const auto a = m_Atlas.Reserve(1, 16);
    const auto b = m_Atlas.Reserve(2, 16);
    ASSERT_NE(a, UINT32_MAX);
    ASSERT_NE(b, UINT32_MAX);
    ASSERT_EQ(m_Atlas.ShareReservation(1, 2), a);
    EXPECT_EQ(m_Atlas.Reserve(1, 16), b);
    const auto c = m_Atlas.Reserve(3, 32);
    EXPECT_EQ(c, b + 16u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);

    m_Pool.BeginFrame(1);
    m_Atlas.BeginFrame(m_Pool, kCallerBoneCapacity);
    EXPECT_EQ(m_Atlas.Reserve(1, 16), a);
    EXPECT_EQ(m_Atlas.Reserve(2, 16), b);
    ASSERT_EQ(m_Atlas.ShareReservation(1, 2), a);
    EXPECT_EQ(m_Atlas.Reserve(2, 16), b);
    EXPECT_EQ(m_Atlas.Reserve(1, 16), a);
    EXPECT_EQ(m_Atlas.Reserve(3, 32), c);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);
}

TEST_F(SkinPaletteAtlasOverflowTest, EverySplitOrderGivesEachWriterOneRange)
{
    std::array<uint32_t, 4> order{1, 2, 3, 4};
    uint32_t frame = 0;
    // The first publication occurs when the low byte of the frame stamp wraps to zero.
    constexpr uint32_t kEmptyFrames = UINT8_MAX;
    for (; frame < kEmptyFrames; ++frame)
    {
        m_Pool.BeginFrame(frame);
        m_Atlas.BeginFrame(m_Pool, 0);
    }
    do
    {
        m_Pool.BeginFrame(frame++);
        m_Atlas.BeginFrame(m_Pool, kCallerBoneCapacity);
        const auto original = m_Atlas.Reserve(1, 16);
        ASSERT_NE(original, UINT32_MAX);
        for (uint32_t reader = 2; reader <= order.size(); ++reader)
        {
            ASSERT_NE(m_Atlas.Reserve(reader, 16), UINT32_MAX);
            ASSERT_EQ(m_Atlas.ShareReservation(1, reader), original);
        }

        std::array<uint32_t, 4> offsets, repeated;
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (size_t i = 0; i < order.size(); ++i)
        {
            offsets[i] = m_Atlas.Reserve(order[i], 16);
            repeated[i] = m_Atlas.Reserve(order[i], 16);
        }
        EXPECT_EQ(scope.Count(), 0u);
        EXPECT_EQ(repeated, offsets);
        for (size_t i = 0; i < order.size(); ++i)
        {
            ASSERT_NE(offsets[i], UINT32_MAX);
            ASSERT_EQ(offsets[i] == original, i + 1 == order.size());
        }
        std::ranges::sort(offsets);
        for (size_t i = 1; i < offsets.size(); ++i)
            EXPECT_GE(offsets[i], offsets[i - 1] + 16u);
        EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(SkinPaletteAtlasOverflowTest, ExactCapacityFitLogsNoWarningAndZeroDropped)
{
    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteAtlasOverflowTest sink live");

    const SkinPalette palette32 = MakeIdentityPalette(32);

    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    EXPECT_EQ(m_Atlas.GetMaxBoneCapacity(), static_cast<size_t>(kCallerBoneCapacity));
    ASSERT_TRUE(m_Atlas.Upload(1, palette32, 32).valid);
    ASSERT_NE(m_Atlas.Reserve(2, 32), UINT32_MAX);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameAllocCount(), 2u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameTotalBones(), kCallerBoneCapacity);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 0u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 0u);
    EXPECT_GE(records.size(), 1u);
}

TEST_F(SkinPaletteAtlasOverflowTest, UploadOverflowLogsOncePerEpisodeAndResetsAfterCleanFrame)
{
    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteAtlasOverflowTest sink live");

    const SkinPalette palette64 = MakeIdentityPalette(64);
    const SkinPalette palette16 = MakeIdentityPalette(16);
    const SkinPalette palette24 = MakeIdentityPalette(24);
    const SkinPalette palette32 = MakeIdentityPalette(32);

    // Frame 0: fill exact capacity, then overflow twice via Upload.
    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(1, palette64, 64).valid);
    EXPECT_FALSE(m_Atlas.Upload(2, palette16, 16).valid);
    EXPECT_FALSE(m_Atlas.Upload(3, palette24, 24).valid);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameAllocCount(), 1u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameTotalBones(), 64u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 2u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 40u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);

    const std::string firstWarning = FirstAtlasOverflowWarning(records);
    EXPECT_NE(firstWarning.find("2 palette"), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find("40 bone"), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find("104 requested"), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find("64 allocated"), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find(std::to_string(kCallerBoneCapacity)), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find(std::to_string(kPoolCapacityBytes)), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find("Draw fewer skinned characters at once, or use skeletons with fewer bones."),
              std::string::npos)
        << firstWarning;
    EXPECT_EQ(firstWarning.find("PerFrameWritePoolConfig"), std::string::npos) << firstWarning;
    EXPECT_EQ(firstWarning.find("maxCapacityBytes"), std::string::npos) << firstWarning;
    EXPECT_EQ(firstWarning.find("BonePalette ring"), std::string::npos) << firstWarning;

    // Frame 1: consecutive overflow frame in the same episode must not emit another warning.
    m_Pool.BeginFrame(1);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(1, palette64, 64).valid);
    EXPECT_FALSE(m_Atlas.Upload(2, palette16, 16).valid);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 1u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 16u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);

    // Frame 2: clean frame fits within capacity and resets the episode latch.
    m_Pool.BeginFrame(2);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(1, palette32, 32).valid);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 0u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);

    // Frame 3: overflow again in a new episode; must log a fresh warning.
    m_Pool.BeginFrame(3);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(1, palette64, 64).valid);
    EXPECT_FALSE(m_Atlas.Upload(2, palette16, 16).valid);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 1u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 16u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 2u);
}

TEST_F(SkinPaletteAtlasOverflowTest, ReserveOverflowIncrementsDroppedCountsAndLogsOncePerEpisode)
{
    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteAtlasOverflowTest sink live");

    // Frame 0: fill capacity and overflow twice via Reserve.
    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_NE(m_Atlas.Reserve(1, 64), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(2, 16), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(3, 8), UINT32_MAX);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameAllocCount(), 1u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameTotalBones(), 64u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 2u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 24u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);

    const std::string warning = FirstAtlasOverflowWarning(records);
    EXPECT_NE(warning.find("2 palette"), std::string::npos) << warning;
    EXPECT_NE(warning.find("24 bone"), std::string::npos) << warning;
    EXPECT_NE(warning.find(std::to_string(kCallerBoneCapacity)), std::string::npos) << warning;
    EXPECT_NE(warning.find(std::to_string(kPoolCapacityBytes)), std::string::npos) << warning;

    // Frame 1: consecutive Reserve overflow stays muted in the same episode.
    m_Pool.BeginFrame(1);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_NE(m_Atlas.Reserve(1, 64), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(2, 8), UINT32_MAX);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);
}

TEST_F(SkinPaletteAtlasOverflowTest, OverflowViaUploadAndReserveLogsOncePerEpisodeWithCountsAndLimit)
{
    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteAtlasOverflowTest sink live");

    const SkinPalette palette32 = MakeIdentityPalette(32);
    const SkinPalette palette16 = MakeIdentityPalette(16);

    // Frame 0: fill capacity (32 + 32 = 64), then overflow via Upload (16) and Reserve (24).
    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(1, palette32, 32).valid);
    ASSERT_NE(m_Atlas.Reserve(2, 32), UINT32_MAX);
    EXPECT_FALSE(m_Atlas.Upload(3, palette16, 16).valid);
    EXPECT_EQ(m_Atlas.Reserve(4, 24), UINT32_MAX);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 2u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 40u);

    // Frame 1: starting the next frame closes frame 0; continuing to overflow must not spam.
    m_Pool.BeginFrame(1);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(1, palette32, 32).valid);
    ASSERT_TRUE(m_Atlas.Upload(2, palette32, 32).valid);
    EXPECT_FALSE(m_Atlas.Upload(3, palette16, 16).valid);

    // Frame 2: clean frame fits within capacity and closes the overflow episode.
    m_Pool.BeginFrame(2);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(1, palette32, 32).valid);

    Logger::Log::Flush();
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);
    const std::string firstWarning = FirstAtlasOverflowWarning(records);
    EXPECT_NE(firstWarning.find("2 palette"), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find("40 bone"), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find(std::to_string(kCallerBoneCapacity)), std::string::npos) << firstWarning;
    EXPECT_NE(firstWarning.find(std::to_string(kPoolCapacityBytes)), std::string::npos) << firstWarning;

    // Frame 3: overflow again in a new episode; Frame 4 closes frame 3 and must log a second warning.
    m_Pool.BeginFrame(3);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_NE(m_Atlas.Reserve(1, 64), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(2, 16), UINT32_MAX);

    m_Pool.BeginFrame(4);
    m_Atlas.BeginFrame(m_Pool, 0);

    Logger::Log::Flush();
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 2u);
}

TEST_F(SkinPaletteAtlasOverflowTest, InvalidArgumentsDoNotIncrementDroppedCountsOrWarn)
{
    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteAtlasOverflowTest sink live");

    const SkinPalette palette16 = MakeIdentityPalette(16);

    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    EXPECT_FALSE(m_Atlas.Upload(1, SkinPalette{}, 16).valid);
    EXPECT_FALSE(m_Atlas.Upload(1, palette16, 0).valid);
    EXPECT_EQ(m_Atlas.Reserve(1, 0), UINT32_MAX);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 0u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 0u);
    EXPECT_GE(records.size(), 1u);
}

// =============================================================================
// BonePaletteLayout — CPU/GPU shared mat3x4 packing.
//
// These tests don't need the Vulkan device; they validate the host-side
// pack/unpack helpers that mirror Includes/bone_palette.glsl exactly.
// Any drift between the CPU pack and the GPU shader's row interpretation
// will surface here as a numerical mismatch.
// =============================================================================

namespace
{
// Apply 3 packed rows (12 floats) to a homogeneous point — mirrors
// ge_ApplyBonePalettePosition's math (with weights = (1,0,0,0) and only
// joint 0 considered, plus no atlas indexing).
void ApplyRowsToPoint(const float* rows, const float p[3], float out[3])
{
    for (int r = 0; r < 3; ++r)
    {
        out[r] = rows[r * 4 + 0] * p[0]
              + rows[r * 4 + 1] * p[1]
              + rows[r * 4 + 2] * p[2]
              + rows[r * 4 + 3]; // implicit *1 for the homogeneous w
    }
}

// Apply column-major mat4 (16 floats) to a vec3 (homogeneous w=1).
void ApplyMat4CmToPoint(const float* m, const float p[3], float out[3])
{
    for (int r = 0; r < 3; ++r)
    {
        out[r] = m[0 * 4 + r] * p[0]
              + m[1 * 4 + r] * p[1]
              + m[2 * 4 + r] * p[2]
              + m[3 * 4 + r];
    }
}
} // namespace

TEST(BonePaletteLayoutTests, PackUnpackRoundTrip_PreservesAffineRows)
{
    using namespace BonePaletteLayout;

    // Sample affine mat4 (column-major). Translation+rotation+scale.
    // Row 3 = (0,0,0,1) — affine invariant.
    float m[16] = {
        // col 0
        2.0f, 0.0f, 0.0f, 0.0f,
        // col 1
        0.0f, 1.5f, 0.5f, 0.0f,
        // col 2
        0.0f, -0.5f, 1.5f, 0.0f,
        // col 3 (translation)
        10.0f, 20.0f, 30.0f, 1.0f
    };

    float rows[kFloatsPerBone];
    PackMat4ToRows(m, rows);

    float reconstructed[16];
    UnpackRowsToMat4(rows, reconstructed);

    // Top 3 rows preserved exactly.
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 3; ++r)
            EXPECT_FLOAT_EQ(reconstructed[c * 4 + r], m[c * 4 + r]) << "col " << c << " row " << r;

    // Implied bottom row reconstructed as (0, 0, 0, 1).
    EXPECT_FLOAT_EQ(reconstructed[0 * 4 + 3], 0.0f);
    EXPECT_FLOAT_EQ(reconstructed[1 * 4 + 3], 0.0f);
    EXPECT_FLOAT_EQ(reconstructed[2 * 4 + 3], 0.0f);
    EXPECT_FLOAT_EQ(reconstructed[3 * 4 + 3], 1.0f);
}

TEST(BonePaletteLayoutTests, RowApply_EquivalentToMat4Apply)
{
    using namespace BonePaletteLayout;

    float m[16] = {
        0.7071f, 0.7071f, 0.0f, 0.0f, // col 0: rotate Z
        -0.7071f, 0.7071f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        5.0f, -3.0f, 2.0f, 1.0f
    };

    float rows[kFloatsPerBone];
    PackMat4ToRows(m, rows);

    const float p[3] = {1.0f, 0.0f, 0.0f};
    float fromMat[3];
    float fromRows[3];
    ApplyMat4CmToPoint(m, p, fromMat);
    ApplyRowsToPoint(rows, p, fromRows);

    EXPECT_NEAR(fromRows[0], fromMat[0], 1e-5f);
    EXPECT_NEAR(fromRows[1], fromMat[1], 1e-5f);
    EXPECT_NEAR(fromRows[2], fromMat[2], 1e-5f);
}

TEST(BonePaletteLayoutTests, IdentityMatrixPacksToCanonicalRows)
{
    using namespace BonePaletteLayout;

    float identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };

    float rows[kFloatsPerBone];
    PackMat4ToRows(identity, rows);

    // Row 0 should be (1, 0, 0, 0); row 1 = (0, 1, 0, 0); row 2 = (0, 0, 1, 0).
    EXPECT_FLOAT_EQ(rows[0 * 4 + 0], 1.0f);
    EXPECT_FLOAT_EQ(rows[0 * 4 + 1], 0.0f);
    EXPECT_FLOAT_EQ(rows[0 * 4 + 2], 0.0f);
    EXPECT_FLOAT_EQ(rows[0 * 4 + 3], 0.0f);
    EXPECT_FLOAT_EQ(rows[1 * 4 + 0], 0.0f);
    EXPECT_FLOAT_EQ(rows[1 * 4 + 1], 1.0f);
    EXPECT_FLOAT_EQ(rows[1 * 4 + 2], 0.0f);
    EXPECT_FLOAT_EQ(rows[1 * 4 + 3], 0.0f);
    EXPECT_FLOAT_EQ(rows[2 * 4 + 0], 0.0f);
    EXPECT_FLOAT_EQ(rows[2 * 4 + 1], 0.0f);
    EXPECT_FLOAT_EQ(rows[2 * 4 + 2], 1.0f);
    EXPECT_FLOAT_EQ(rows[2 * 4 + 3], 0.0f);
}

TEST(BonePaletteLayoutTests, ConstantsMatchSharedSpec)
{
    // Mirrors the GLSL constants in Includes/bone_palette.glsl.
    EXPECT_EQ(BonePaletteLayout::kFloatsPerBone, 12u);
    EXPECT_EQ(BonePaletteLayout::kVec4sPerBone, 3u);
}
