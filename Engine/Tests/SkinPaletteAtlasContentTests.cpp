// The skin palette atlas writes a range only when this frame's ring buffer does not hold the published palette there.
// Each test reads the mapped ring and compares the range with the palette.

#include <gtest/gtest.h>

#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/SkinPalette.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Rendering/Core/Device.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

#include "SharedHeadlessDevice.h"

class SkinPaletteAtlasContentTest : public ::testing::Test
{
  protected:
    static constexpr uint32_t kBones = 16;
    static constexpr size_t kFloatsPerMatrix = 16;
    static constexpr uint32_t kFramesInFlight = 2;
    static constexpr uint32_t kRingDepth = IDevice::FrameRingDepth(kFramesInFlight);
    // The start size of each ring: a palette past it grows the ring.
    static constexpr uint32_t kRingBones = 2048;

    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(InitializePool());
    }

    void TearDown() override
    {
        m_Pool.Shutdown();
        if (m_Device)
            m_Device->Shutdown();
    }

    bool InitializePool()
    {
        PerFrameWritePoolConfig config{};
        config.FramesInFlight = kFramesInFlight;
        config.usages[static_cast<size_t>(FrameWriteUsage::BonePalette)].capacityBytes =
            kRingBones * SkinPaletteAtlas::kBytesPerBone;
        return m_Pool.Initialize(m_Device.get(), config);
    }

    // A palette that holds `mark` in each float: two marks give no equal row.
    static SkinPalette MarkedPalette(float mark, uint32_t boneCount = kBones)
    {
        SkinPalette palette;
        palette.Write().assign(boneCount * kFloatsPerMatrix, mark);
        return palette;
    }

    void BeginFrame()
    {
        m_Pool.BeginFrame(m_FrameIndex++);
        m_Atlas.BeginFrame(m_Pool, 0);
    }

    float* MappedRows(uint32_t offsetInBones) const
    {
        auto* rows = static_cast<float*>(m_Device->MapBuffer(m_Atlas.GetBuffer()));
        return rows ? rows + static_cast<size_t>(offsetInBones) * BonePaletteLayout::kFloatsPerBone : nullptr;
    }

    // True when this frame's ring holds `palette` at `offsetInBones`.
    bool RingHolds(uint32_t offsetInBones, const SkinPalette& palette) const
    {
        const float* rows = MappedRows(offsetInBones);
        if (!rows)
            return false;
        for (size_t bone = 0; bone < palette.size() / kFloatsPerMatrix; ++bone)
        {
            std::array<float, BonePaletteLayout::kFloatsPerBone> expected{};
            BonePaletteLayout::PackMat4ToRows(&palette[bone * kFloatsPerMatrix], expected.data());
            if (!std::equal(expected.begin(), expected.end(), rows + bone * BonePaletteLayout::kFloatsPerBone))
                return false;
        }
        return true;
    }

    // Publishes `palette` for `runtimeId` in this frame and checks the ring.
    void ExpectPublished(uint32_t runtimeId, const SkinPalette& palette)
    {
        const PaletteAllocation allocation =
            m_Atlas.Upload(runtimeId, palette, static_cast<uint32_t>(palette.size() / kFloatsPerMatrix));
        ASSERT_TRUE(allocation.valid);
        EXPECT_TRUE(RingHolds(allocation.OffsetInBones(), palette))
            << "frame " << m_FrameIndex << ": the range of runtime " << runtimeId << " holds another pose";
    }

    std::unique_ptr<IDevice> m_Device;
    PerFrameWritePool m_Pool;
    SkinPaletteAtlas m_Atlas;
    uint32_t m_FrameIndex = 0;
};

// Each ring slot gets a pose once. A frame in which no pose changed writes no bone, the identity block included, and a
// new version of one palette costs its own bones only.
TEST_F(SkinPaletteAtlasContentTest, ARestingPoseIsWrittenOnceIntoEachRingSlot)
{
    constexpr uint32_t kRuntimes = 100;
    std::vector<SkinPalette> palettes;
    for (uint32_t i = 0; i < kRuntimes; ++i)
        palettes.push_back(MarkedPalette(1.0f + static_cast<float>(i)));
    // The bones that each frame of one turn of the ring writes.
    const auto writtenInOneTurn = [&]
    {
        std::vector<uint32_t> written;
        for (uint32_t slot = 0; slot < kRingDepth; ++slot)
        {
            BeginFrame();
            for (uint32_t i = 0; i < kRuntimes; ++i)
                ExpectPublished(i + 1, palettes[i]);
            EXPECT_EQ(m_Atlas.GetCurrentFrameTotalBones(), kRuntimes * kBones) << "each runtime still publishes";
            written.push_back(m_Atlas.GetCurrentFrameWrittenBones());
        }
        return written;
    };
    const auto each = [](uint32_t bones) { return std::vector<uint32_t>(kRingDepth, bones); };

    EXPECT_EQ(writtenInOneTurn(), each(SkinPaletteAtlas::kIdentityBoneCount + kRuntimes * kBones));
    EXPECT_EQ(writtenInOneTurn(), each(0));

    palettes[7].Write()[12] = 900.0f;
    EXPECT_EQ(writtenInOneTurn(), each(kBones));
    EXPECT_EQ(writtenInOneTurn(), each(0));
}

// A second pose of a runtime in one frame goes to the range of another runtime of its group. When the ring slot comes
// round again, that range holds the pose of the wrong runtime, although each runtime publishes the palette it had there.
TEST_F(SkinPaletteAtlasContentTest, ARangeThatGotThePoseOfAnotherRuntimeIsWrittenAgain)
{
    const SkinPalette first = MarkedPalette(1.0f);
    const SkinPalette second = MarkedPalette(2.0f);

    BeginFrame();
    const uint32_t rangeOfFirst = m_Atlas.Reserve(1, kBones);
    const uint32_t rangeOfSecond = m_Atlas.Reserve(2, kBones);
    ASSERT_EQ(m_Atlas.ShareReservation(1, 2), rangeOfFirst);
    ASSERT_EQ(m_Atlas.Upload(1, first, kBones).OffsetInBones(), rangeOfSecond) << "premise: the split swaps the ranges";
    ASSERT_EQ(m_Atlas.Upload(2, second, kBones).OffsetInBones(), rangeOfFirst) << "premise: the split swaps the ranges";
    EXPECT_TRUE(RingHolds(rangeOfSecond, first));
    EXPECT_TRUE(RingHolds(rangeOfFirst, second));

    for (uint32_t slot = 0; slot < kRingDepth; ++slot)
    {
        BeginFrame();
        ExpectPublished(1, first);
        ExpectPublished(2, second);
    }
}

// A growth in the frame replaces the ring buffer. The old bytes reach the new buffer only through the frame's GPU copy,
// and a frame that does not render drops that copy, so each pose is written again.
TEST_F(SkinPaletteAtlasContentTest, AReplacedRingGetsEachPoseAgain)
{
    const SkinPalette resting = MarkedPalette(1.0f);
    SkinPalette moved = MarkedPalette(2.0f);
    for (uint32_t slot = 0; slot < kRingDepth; ++slot)
    {
        BeginFrame();
        ExpectPublished(1, resting);
        ExpectPublished(2, moved);
    }

    BeginFrame();
    ExpectPublished(1, resting);
    const BufferHandle before = m_Atlas.GetBuffer();
    ASSERT_TRUE(m_Atlas.Upload(3, MarkedPalette(3.0f, kRingBones), kRingBones).valid);
    ASSERT_NE(m_Atlas.GetBuffer(), before) << "premise: the third palette grows the ring";
    // This write goes to the part that the replaced buffer holds.
    moved.Write()[0] = 4.0f;
    ASSERT_TRUE(m_Atlas.Upload(2, moved, kBones).valid);

    for (uint32_t slot = 0; slot < kRingDepth; ++slot)
    {
        BeginFrame();
        ExpectPublished(1, resting);
        ExpectPublished(2, moved);
    }
}

// A device rebuild makes the pool again: its rings hold nothing, the identity block included.
TEST_F(SkinPaletteAtlasContentTest, APoolThatIsMadeAgainGetsEachPoseAgain)
{
    const SkinPalette resting = MarkedPalette(1.0f);
    const auto publishInOneTurn = [&]
    {
        for (uint32_t slot = 0; slot < kRingDepth; ++slot)
        {
            BeginFrame();
            ExpectPublished(1, resting);
            EXPECT_EQ(m_Atlas.GetCurrentFrameWrittenBones(), SkinPaletteAtlas::kIdentityBoneCount + kBones);
        }
    };
    publishInOneTurn();
    m_Pool.Shutdown();
    ASSERT_TRUE(InitializePool());
    publishInOneTurn();
}

// The GPU writes the range that a runtime reserves, so a CPU pose that follows is written, also when it is the pose
// that the CPU wrote there before.
TEST_F(SkinPaletteAtlasContentTest, ACpuPoseAfterAGpuPoseIsWritten)
{
    const SkinPalette resting = MarkedPalette(1.0f);
    for (uint32_t slot = 0; slot < kRingDepth; ++slot)
    {
        BeginFrame();
        ExpectPublished(1, resting);
    }
    for (uint32_t slot = 0; slot < kRingDepth; ++slot)
    {
        BeginFrame();
        const uint32_t reserved = m_Atlas.Reserve(1, kBones);
        ASSERT_NE(reserved, UINT32_MAX);
        std::fill_n(MappedRows(reserved), kBones * BonePaletteLayout::kFloatsPerBone, 5.0f); // the kernel's write
    }
    for (uint32_t slot = 0; slot < kRingDepth; ++slot)
    {
        BeginFrame();
        ExpectPublished(1, resting);
    }
}

// A pack moves a range to an offset where another runtime's bytes are, and a runtime that returns gets another range:
// both write the pose that did not change.
TEST_F(SkinPaletteAtlasContentTest, APoseIsWrittenAtTheNewOffsetOfItsRange)
{
    constexpr uint32_t kLeavingBones = 2u * static_cast<uint32_t>(SkinPaletteAtlas::kCompactionSlackBones);
    const SkinPalette leaving = MarkedPalette(1.0f, kLeavingBones);
    const SkinPalette resting = MarkedPalette(2.0f);

    BeginFrame();
    ExpectPublished(3, leaving);
    ExpectPublished(2, resting);
    const uint32_t sparse = m_Atlas.Upload(2, resting, kBones).OffsetInBones();
    for (uint32_t frame = 0; frame < 2u * kRingDepth; ++frame)
    {
        BeginFrame();
        ExpectPublished(2, resting);
    }
    ASSERT_NE(m_Atlas.Upload(2, resting, kBones).OffsetInBones(), sparse) << "premise: the pack moved the range";

    // Runtime 2 leaves, runtime 4 takes its range, and runtime 2 returns.
    BeginFrame();
    BeginFrame();
    const SkinPalette taker = MarkedPalette(3.0f);
    ExpectPublished(4, taker);
    for (uint32_t slot = 0; slot < kRingDepth; ++slot)
    {
        BeginFrame();
        ExpectPublished(4, taker);
        ExpectPublished(2, resting);
    }
}

// The copy of an entity starts with the pose of its source: the range of the copy gets that pose, and the two palettes
// change apart.
TEST_F(SkinPaletteAtlasContentTest, ACopiedPaletteIsWrittenIntoTheRangeOfTheCopy)
{
    SkinPalette source = MarkedPalette(1.0f);
    SkinPalette copy = MarkedPalette(2.0f);
    const auto publishInOneTurn = [&]
    {
        for (uint32_t slot = 0; slot < kRingDepth; ++slot)
        {
            BeginFrame();
            ExpectPublished(1, source);
            ExpectPublished(2, copy);
        }
    };
    publishInOneTurn();
    copy = source;
    publishInOneTurn();
    source.Write()[0] = 3.0f;
    EXPECT_EQ(copy[0], 1.0f);
    publishInOneTurn();
}
