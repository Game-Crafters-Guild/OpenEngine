#include <gtest/gtest.h>

#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanCascadeArray.h"
#include "Rendering/Core/Device.h"
#include "TestDeviceHelper.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Ocean;

namespace
{

constexpr uint32_t kResolution = 256;
constexpr uint32_t kLodCount = 4;

// The snap and its change test before the anchor: one 32-bit world eye, origin = floor((eye - extent / 2) /
// texel) * texel, and a change when a layer's origin, texel or scale compares unequal.
struct WorldFloatSnap
{
    float Origin[kLodCount][2] = {};

    bool Snap(float baseScale, float eyeX, float eyeZ)
    {
        bool changed = false;
        for (uint32_t lod = 0; lod < kLodCount; ++lod)
        {
            const float scale = static_cast<float>(1u << lod);
            const float texel = (baseScale * scale) / static_cast<float>(kResolution);
            const float extent = baseScale * scale;
            const float originX = std::floor((eyeX - extent * 0.5f) / texel) * texel;
            const float originZ = std::floor((eyeZ - extent * 0.5f) / texel) * texel;
            changed = changed || Origin[lod][0] != originX || Origin[lod][1] != originZ;
            Origin[lod][0] = originX;
            Origin[lod][1] = originZ;
        }
        return changed;
    }
};

// Distance in texels from the world origin of a layer (the anchor origin plus its 32-bit origin, in double)
// to the nearest point of its world texel grid.
double OffGridTexels(double anchorOrigin, float origin, float texel)
{
    const double world = (anchorOrigin + static_cast<double>(origin)) / static_cast<double>(texel);
    return std::abs(world - std::round(world));
}

class OceanCascadeAnchorTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_Device->Shutdown();
    }

    std::unique_ptr<IDevice> m_Device;
};

} // namespace

// Near the origin the anchor is (0,0) and the snap is today's 32-bit snap: every origin keeps its bits and
// every frame changes exactly when today's does, at the P1 and P1b eyes, for a whole-texel and a fractional
// move, and for a texel that is not a power of two.
TEST_F(OceanCascadeAnchorTest, NearTheOriginTheSnapKeepsTheOriginsAndChangesOfTheWorldFloatSnap)
{
    const float eyes[][2] = {{12.0f, -20.0f},  {12.37f, -19.83f}, {12.38f, -19.83f}, {12.38f, -19.58f},
                             {-0.0f, 0.0f},    {12.37f, -19.83f}, {511.99f, -511.99f}, {-512.0f, 300.125f}};
    for (const float baseScale : {64.0f, 60.0f})
    {
        SCOPED_TRACE(::testing::Message() << "base scale " << baseScale);
        OceanCascadeArray array;
        ASSERT_TRUE(array.Initialize(m_Device.get(), kResolution, kLodCount, TextureFormat::R16_FLOAT, baseScale,
                                     "OceanCascadeAnchorTest"));
        WorldFloatSnap reference;
        for (const auto& eye : eyes)
        {
            SCOPED_TRACE(::testing::Message() << "eye " << eye[0] << ", " << eye[1]);
            const bool expected = reference.Snap(baseScale, eye[0], eye[1]);
            EXPECT_EQ(array.SnapToCamera(OceanSnapEye{OceanAnchor{}, eye[0], eye[1]}), expected);
            const OceanCascadeLayoutGPU& layout = array.GetLayout();
            for (uint32_t lod = 0; lod < kLodCount; ++lod)
            {
                EXPECT_EQ(std::bit_cast<uint32_t>(layout.CascadeOriginScale[lod][0]),
                          std::bit_cast<uint32_t>(reference.Origin[lod][0]));
                EXPECT_EQ(std::bit_cast<uint32_t>(layout.CascadeOriginScale[lod][1]),
                          std::bit_cast<uint32_t>(reference.Origin[lod][1]));
            }
        }
    }
}

// 300 km out, with a texel that is not a power of two (MinScale 60 m at 256 texels: 0.234375 m) and an odd snap
// index, every layer's origin lies on its world texel grid within 1e-6 of a texel. The 32-bit world snap
// rounds the origin of layer 0 to a float step of 31.25 mm and misses its grid by 15.625 mm.
TEST_F(OceanCascadeAnchorTest, FarOutEveryOriginLiesOnItsWorldTexelGrid)
{
    constexpr float kBaseScale = 60.0f;
    constexpr double kEyeX = 300012.0;
    constexpr double kEyeZ = 299980.0;
    OceanCascadeArray array;
    ASSERT_TRUE(array.Initialize(m_Device.get(), kResolution, kLodCount, TextureFormat::R16_FLOAT, kBaseScale,
                                 "OceanCascadeAnchorTest"));
    const OceanAnchor anchor{293, 293};
    const double anchorOrigin = 293.0 * Mathematics::kWorldSectorSize;
    array.SnapToCamera(OceanSnapEye{anchor, static_cast<float>(kEyeX - anchorOrigin),
                                    static_cast<float>(kEyeZ - anchorOrigin)});
    const OceanCascadeLayoutGPU& layout = array.GetLayout();
    const double firstIndex = std::floor((kEyeX - 30.0) / 0.234375);
    ASSERT_EQ(std::fmod(firstIndex, 2.0), 1.0) << "the snap index of layer 0 is odd";
    for (uint32_t lod = 0; lod < kLodCount; ++lod)
    {
        SCOPED_TRACE(::testing::Message() << "lod " << lod);
        const float texel = layout.CascadeOriginScale[lod][2];
        const double extent = static_cast<double>(kBaseScale) * static_cast<double>(1u << lod);
        EXPECT_LE(OffGridTexels(anchorOrigin, layout.CascadeOriginScale[lod][0], texel), 1e-6);
        EXPECT_LE(OffGridTexels(anchorOrigin, layout.CascadeOriginScale[lod][1], texel), 1e-6);
        const double expectedX = std::floor((kEyeX - extent * 0.5) / texel) * texel;
        EXPECT_LE(std::abs(anchorOrigin + layout.CascadeOriginScale[lod][0] - expectedX), 1e-6 * texel);
    }
    WorldFloatSnap worldFloat;
    worldFloat.Snap(kBaseScale, static_cast<float>(kEyeX), static_cast<float>(kEyeZ));
    EXPECT_GT(OffGridTexels(0.0, worldFloat.Origin[0][0], 0.234375f), 0.05) << "the 32-bit world snap is off its grid";
}

// The snap camera crosses the sector edge at x = 300,544 m by 2 cm, which moves no texel of any layer. The
// layout does not change: every origin is moved into the new anchor and composes to the same world origin
// within 1e-6 of a texel. In the frame of the anchor before, the layout is the one of before.
TEST_F(OceanCascadeAnchorTest, FarOutASectorCrossingThatMovesNoTexelKeepsEveryLayerInPlace)
{
    constexpr float kBaseScale = 60.0f;
    OceanCascadeArray array;
    ASSERT_TRUE(array.Initialize(m_Device.get(), kResolution, kLodCount, TextureFormat::R16_FLOAT, kBaseScale,
                                 "OceanCascadeAnchorTest"));
    const OceanAnchor before{293, 293};
    const OceanAnchor after{294, 293};
    array.SnapToCamera(OceanSnapEye{before, static_cast<float>(300543.99 - 300032.0), -52.0f});
    const OceanCascadeLayoutGPU first = array.GetLayout();
    EXPECT_FALSE(array.SnapToCamera(OceanSnapEye{after, static_cast<float>(300544.01 - 301056.0), -52.0f}));
    EXPECT_EQ(array.GetAnchor(), after);
    const OceanCascadeLayoutGPU& second = array.GetLayout();
    const OceanCascadeLayoutGPU back = array.LayoutInAnchor(before);
    for (uint32_t lod = 0; lod < kLodCount; ++lod)
    {
        SCOPED_TRACE(::testing::Message() << "lod " << lod);
        const double texel = static_cast<double>(first.CascadeOriginScale[lod][2]);
        EXPECT_LE(std::abs((301056.0 + second.CascadeOriginScale[lod][0]) -
                           (300032.0 + first.CascadeOriginScale[lod][0])),
                  1e-6 * texel);
        EXPECT_EQ(second.CascadeOriginScale[lod][1], first.CascadeOriginScale[lod][1]);
        EXPECT_LE(std::abs(static_cast<double>(back.CascadeOriginScale[lod][0]) - first.CascadeOriginScale[lod][0]),
                  1e-6 * texel);
    }
    const OceanCascadeLayoutGPU own = array.LayoutInAnchor(after);
    EXPECT_EQ(std::memcmp(&own, &second, sizeof(own)), 0);
}
