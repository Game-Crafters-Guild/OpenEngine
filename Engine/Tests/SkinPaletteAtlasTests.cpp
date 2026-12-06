// Tests for SkinPaletteAtlas: per-frame bone palette atlas SSBO for instanced
// skinned draws. Validates allocation, offset tracking, buffer reuse, and
// integration with PerFrameWritePool.

#include <gtest/gtest.h>

#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

#include "TestDeviceHelper.h"

class SkinPaletteAtlasTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_device = CreateVulkanDeviceFast();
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
    std::vector<float> MakeIdentityPalette(uint32_t boneCount)
    {
        std::vector<float> data(boneCount * 16, 0.0f);
        for (uint32_t i = 0; i < boneCount; ++i)
        {
            data[i * 16 + 0] = 1.0f;  // m[0][0]
            data[i * 16 + 5] = 1.0f;  // m[1][1]
            data[i * 16 + 10] = 1.0f; // m[2][2]
            data[i * 16 + 15] = 1.0f; // m[3][3]
        }
        return data;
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

    auto alloc1 = m_atlas.Upload(pal1.data(), 32);
    auto alloc2 = m_atlas.Upload(pal2.data(), 64);

    EXPECT_TRUE(alloc1.valid);
    EXPECT_TRUE(alloc2.valid);

    // Second allocation should start after the first.
    EXPECT_GT(alloc2.offsetInFloats, alloc1.offsetInFloats);
    EXPECT_GE(alloc2.OffsetInBones(), alloc1.OffsetInBones() + 32u);

    EXPECT_EQ(m_atlas.GetCurrentFrameAllocCount(), 2u);
    EXPECT_EQ(m_atlas.GetCurrentFrameTotalBones(), 96u);
}

TEST_F(SkinPaletteAtlasTest, Upload_NullDataOrZeroBones_ReturnsInvalid)
{
    m_pool.BeginFrame(0);
    m_atlas.BeginFrame(m_pool, 0);

    EXPECT_FALSE(m_atlas.Upload(nullptr, 64).valid);
    float dummy = 0.0f;
    EXPECT_FALSE(m_atlas.Upload(&dummy, 0).valid);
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
        m_Device = CreateVulkanDeviceFast();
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

    std::vector<float> MakeIdentityPalette(uint32_t boneCount) const
    {
        std::vector<float> palette(static_cast<size_t>(boneCount) * 16u, 0.0f);
        for (uint32_t boneIndex = 0; boneIndex < boneCount; ++boneIndex)
        {
            const size_t base = static_cast<size_t>(boneIndex) * 16u;
            palette[base + 0] = 1.0f;
            palette[base + 5] = 1.0f;
            palette[base + 10] = 1.0f;
            palette[base + 15] = 1.0f;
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

TEST_F(SkinPaletteAtlasOverflowTest, ExactCapacityFitLogsNoWarningAndZeroDropped)
{
    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteAtlasOverflowTest sink live");

    const std::vector<float> palette32 = MakeIdentityPalette(32);

    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    EXPECT_EQ(m_Atlas.GetMaxBoneCapacity(), static_cast<size_t>(kCallerBoneCapacity));
    ASSERT_TRUE(m_Atlas.Upload(palette32.data(), 32).valid);
    ASSERT_NE(m_Atlas.Reserve(32), UINT32_MAX);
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

    const std::vector<float> palette64 = MakeIdentityPalette(64);
    const std::vector<float> palette16 = MakeIdentityPalette(16);
    const std::vector<float> palette24 = MakeIdentityPalette(24);
    const std::vector<float> palette32 = MakeIdentityPalette(32);

    // Frame 0: fill exact capacity, then overflow twice via Upload.
    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(palette64.data(), 64).valid);
    EXPECT_FALSE(m_Atlas.Upload(palette16.data(), 16).valid);
    EXPECT_FALSE(m_Atlas.Upload(palette24.data(), 24).valid);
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
    ASSERT_TRUE(m_Atlas.Upload(palette64.data(), 64).valid);
    EXPECT_FALSE(m_Atlas.Upload(palette16.data(), 16).valid);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 1u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 16u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);

    // Frame 2: clean frame fits within capacity and resets the episode latch.
    m_Pool.BeginFrame(2);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(palette32.data(), 32).valid);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 0u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 0u);
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);

    // Frame 3: overflow again in a new episode; must log a fresh warning.
    m_Pool.BeginFrame(3);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(palette64.data(), 64).valid);
    EXPECT_FALSE(m_Atlas.Upload(palette16.data(), 16).valid);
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
    ASSERT_NE(m_Atlas.Reserve(64), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(16), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(8), UINT32_MAX);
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
    ASSERT_NE(m_Atlas.Reserve(64), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(8), UINT32_MAX);
    m_Atlas.EndFrame();

    Logger::Log::Flush();
    EXPECT_EQ(CountAtlasOverflowWarnings(records), 1u);
}

TEST_F(SkinPaletteAtlasOverflowTest, OverflowViaUploadAndReserveLogsOncePerEpisodeWithCountsAndLimit)
{
    std::vector<Logger::LogMessage> records;
    TestLog::ScopedEngineLogCapture capture(&records, Logger::LogLevel::Warning);
    Logger::Log::Warning("SkinPaletteAtlasOverflowTest sink live");

    const std::vector<float> palette32 = MakeIdentityPalette(32);
    const std::vector<float> palette16 = MakeIdentityPalette(16);

    // Frame 0: fill capacity (32 + 32 = 64), then overflow via Upload (16) and Reserve (24).
    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(palette32.data(), 32).valid);
    ASSERT_NE(m_Atlas.Reserve(32), UINT32_MAX);
    EXPECT_FALSE(m_Atlas.Upload(palette16.data(), 16).valid);
    EXPECT_EQ(m_Atlas.Reserve(24), UINT32_MAX);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedCount(), 2u);
    EXPECT_EQ(m_Atlas.GetCurrentFrameDroppedBones(), 40u);

    // Frame 1: starting the next frame closes frame 0; continuing to overflow must not spam.
    m_Pool.BeginFrame(1);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(palette32.data(), 32).valid);
    ASSERT_TRUE(m_Atlas.Upload(palette32.data(), 32).valid);
    EXPECT_FALSE(m_Atlas.Upload(palette16.data(), 16).valid);

    // Frame 2: clean frame fits within capacity and closes the overflow episode.
    m_Pool.BeginFrame(2);
    m_Atlas.BeginFrame(m_Pool, 0);
    ASSERT_TRUE(m_Atlas.Upload(palette32.data(), 32).valid);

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
    ASSERT_NE(m_Atlas.Reserve(64), UINT32_MAX);
    EXPECT_EQ(m_Atlas.Reserve(16), UINT32_MAX);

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

    const std::vector<float> palette16 = MakeIdentityPalette(16);

    m_Pool.BeginFrame(0);
    m_Atlas.BeginFrame(m_Pool, 0);
    EXPECT_FALSE(m_Atlas.Upload(nullptr, 16).valid);
    EXPECT_FALSE(m_Atlas.Upload(palette16.data(), 0).valid);
    EXPECT_EQ(m_Atlas.Reserve(0), UINT32_MAX);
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
