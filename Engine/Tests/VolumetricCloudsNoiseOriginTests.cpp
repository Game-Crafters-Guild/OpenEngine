// The volumetric clouds march from positions relative to the view's render origin. The noise origin that the CPU
// uploads keeps a world point on the same noise coordinate in every sector, so the clouds do not move or step
// when the camera is far from the world origin or crosses into another sector.

#include <gtest/gtest.h>

#include "Engine/Rendering/VolumetricCloudsParamsUBO.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using GameEngine::Engine::Renderer::FillVolumetricCloudsNoiseOrigin;
using GameEngine::Engine::Renderer::kVolumetricCloudsNoiseFrequency;
using GameEngine::Engine::Renderer::VolumetricCloudsParamsUBO;
using Mathematics::WorldPosition;

namespace
{

// The distance between two noise coordinates on the repeating tile, in tiles.
double TileDistance(double a, double b)
{
    const double d = Math::Fract(a - b);
    return std::min(d, 1.0 - d);
}

// One fp32 rounding of a coordinate below one tile: far under a millimeter of world space.
constexpr double kTolerance = 1e-6;

// The march's noise coordinate of a point, from its offset to the render origin and the origin's uploaded
// coordinate, against the point's own world coordinate, on one axis.
void ExpectWorldCoordinate(double relative, float originCoordinate, double world, double frequency, const char* axis)
{
    EXPECT_LT(TileDistance(relative * frequency + originCoordinate, world * frequency), kTolerance) << axis;
}

// The noise origin of the base, before the reduction moved to Mathematics::SectorOriginPatternCoordinate.
float BaseNoiseOriginCoordinate(int32_t sector, double tilesPerMeter)
{
    return static_cast<float>(Math::Fract(static_cast<double>(sector) * Mathematics::kWorldSectorSize * tilesPerMeter));
}

// The bit pattern of one float.
uint32_t Bits(float value)
{
    uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

} // namespace

TEST(VolumetricCloudsNoiseOrigin, IsZeroInSectorZero)
{
    VolumetricCloudsParamsUBO ubo{};
    ubo.shapeOriginX = ubo.shapeOriginY = ubo.shapeOriginZ = 0.5f;
    ubo.detailOriginX = ubo.detailOriginY = ubo.detailOriginZ = 0.5f;
    FillVolumetricCloudsNoiseOrigin(Mathematics::Vector3Int{0, 0, 0}, ubo);
    EXPECT_EQ(ubo.shapeOriginX, 0.0f);
    EXPECT_EQ(ubo.shapeOriginY, 0.0f);
    EXPECT_EQ(ubo.shapeOriginZ, 0.0f);
    EXPECT_EQ(ubo.detailOriginX, 0.0f);
    EXPECT_EQ(ubo.detailOriginY, 0.0f);
    EXPECT_EQ(ubo.detailOriginZ, 0.0f);
}

TEST(VolumetricCloudsNoiseOrigin, AWorldPointKeepsItsNoiseCoordinate300KmOut)
{
    VolumetricCloudsParamsUBO ubo{};
    ubo.cloudScale = 1.3f;
    ubo.detailNoiseScale = 10.0f;
    const Mathematics::Vector3Int sector{293, 1, -2};
    FillVolumetricCloudsNoiseOrigin(sector, ubo);

    // A point inside the sector, and its offset to the sector's origin.
    const WorldPosition world{300000.0123, 1500.25, -2048.75};
    const Mathematics::Vector3F64 relative =
        world.ExactOffsetFrom(WorldPosition::FromSector(sector, Mathematics::Vector3{}));
    const double shapeFrequency = kVolumetricCloudsNoiseFrequency * ubo.cloudScale;
    const double detailFrequency = shapeFrequency * ubo.detailNoiseScale;

    ExpectWorldCoordinate(relative.X, ubo.shapeOriginX, world.X, shapeFrequency, "shape x");
    ExpectWorldCoordinate(relative.Y, ubo.shapeOriginY, world.Y, shapeFrequency, "shape y");
    ExpectWorldCoordinate(relative.Z, ubo.shapeOriginZ, world.Z, shapeFrequency, "shape z");
    ExpectWorldCoordinate(relative.X, ubo.detailOriginX, world.X, detailFrequency, "detail x");
    ExpectWorldCoordinate(relative.Y, ubo.detailOriginY, world.Y, detailFrequency, "detail y");
    ExpectWorldCoordinate(relative.Z, ubo.detailOriginZ, world.Z, detailFrequency, "detail z");
}

// The clouds' noise origin keeps the bits of the base over the sector range: every sector within 300 of 0, and
// sectors from -2^20 to 2^20 on a stride of 977, for the default scales and for scales at the ends of their range.
TEST(VolumetricCloudsNoiseOrigin, KeepsTheBitsOfTheBaseOverTheSectorRange)
{
    std::vector<int32_t> sectors;
    for (int32_t sector = -300; sector <= 300; ++sector)
        sectors.push_back(sector);
    for (int32_t sector = -(1 << 20); sector <= (1 << 20); sector += 977)
        sectors.push_back(sector);
    sectors.push_back(1 << 20);
    const std::pair<float, float> scales[] = {{1.0f, 10.0f}, {0.01f, 0.01f}, {1.3f, 10.0f}, {37.0f, 113.0f}};
    for (const auto& [cloudScale, detailScale] : scales)
    {
        VolumetricCloudsParamsUBO ubo{};
        ubo.cloudScale = cloudScale;
        ubo.detailNoiseScale = detailScale;
        const double shapeFrequency = kVolumetricCloudsNoiseFrequency * static_cast<double>(cloudScale);
        const double detailFrequency = shapeFrequency * static_cast<double>(detailScale);
        for (const int32_t sector : sectors)
        {
            FillVolumetricCloudsNoiseOrigin(Mathematics::Vector3Int{sector, -sector, sector}, ubo);
            ASSERT_EQ(Bits(ubo.shapeOriginX), Bits(BaseNoiseOriginCoordinate(sector, shapeFrequency))) << sector;
            ASSERT_EQ(Bits(ubo.shapeOriginY), Bits(BaseNoiseOriginCoordinate(-sector, shapeFrequency))) << sector;
            ASSERT_EQ(Bits(ubo.detailOriginX), Bits(BaseNoiseOriginCoordinate(sector, detailFrequency))) << sector;
            ASSERT_EQ(Bits(ubo.detailOriginY), Bits(BaseNoiseOriginCoordinate(-sector, detailFrequency))) << sector;
        }
    }
}

// The cloud parameter block that a shipped package reflects has the C++ struct's layout: the offsets of `expected`, and
// no more bytes than the struct. A pass may declare only the first members.
void ExpectBlockOfTheStruct(const char* shaderPkg, uint32_t bindingIndex,
                            std::span<const std::pair<const char*, size_t>> expected, size_t& outSize)
{
    using namespace GameEngine::Rendering;
    ShaderPackage package{};
    std::string error;
    ASSERT_TRUE(LoadShaderPkg(shaderPkg, ShaderSourceKind::SpirV, package, &error)) << error;
    const BlockLayout* block = nullptr;
    for (const DescriptorSetMeta& set : package.meta.Sets)
        for (const DescriptorBindingMeta& binding : set.Bindings)
            if (set.Set == 0u && binding.Binding == bindingIndex && binding.Block)
                block = &*binding.Block;
    ASSERT_NE(block, nullptr) << shaderPkg << " has no block at set 0, binding " << bindingIndex;
    outSize = block->Size;
    EXPECT_LE(block->Size, sizeof(VolumetricCloudsParamsUBO)) << shaderPkg;
    for (const auto& [name, offset] : expected)
    {
        const auto member = std::find_if(block->Members.begin(), block->Members.end(),
                                         [name](const Member& candidate) { return candidate.Name == name; });
        ASSERT_NE(member, block->Members.end()) << shaderPkg << ": " << name;
        EXPECT_EQ(member->Offset, offset) << shaderPkg << ": " << name;
    }
}

TEST(VolumetricCloudsNoiseOrigin, TheBlocksOfTheMarchAndTheShadowHaveTheLayoutOfTheStruct)
{
    const std::pair<const char*, size_t> expected[] = {
        {"historyWeight", offsetof(VolumetricCloudsParamsUBO, historyWeight)},
        {"shapeOriginX", offsetof(VolumetricCloudsParamsUBO, shapeOriginX)},
        {"shapeOriginY", offsetof(VolumetricCloudsParamsUBO, shapeOriginY)},
        {"shapeOriginZ", offsetof(VolumetricCloudsParamsUBO, shapeOriginZ)},
        {"detailOriginX", offsetof(VolumetricCloudsParamsUBO, detailOriginX)},
        {"detailOriginY", offsetof(VolumetricCloudsParamsUBO, detailOriginY)},
        {"detailOriginZ", offsetof(VolumetricCloudsParamsUBO, detailOriginZ)},
        {"multipleScattering", offsetof(VolumetricCloudsParamsUBO, multipleScattering)},
        {"skyLighting", offsetof(VolumetricCloudsParamsUBO, skyLighting)},
        {"marchPhase", offsetof(VolumetricCloudsParamsUBO, marchPhase)},
    };
    size_t size = 0;
    ExpectBlockOfTheStruct("Shaders/volumetric_clouds_march.shaderpkg", 4u, expected, size);
    ExpectBlockOfTheStruct("Shaders/volumetric_clouds_shadow.shaderpkg", 3u, expected, size);
}

TEST(VolumetricCloudsNoiseOrigin, TheResolveBlockHasTheLayoutOfTheStruct)
{
    const std::pair<const char*, size_t> expected[] = {
        {"historyWeight", offsetof(VolumetricCloudsParamsUBO, historyWeight)},
        {"marchPhase", offsetof(VolumetricCloudsParamsUBO, marchPhase)},
    };
    size_t size = 0;
    ExpectBlockOfTheStruct("Shaders/volumetric_clouds_resolve.shaderpkg", 3u, expected, size);
}

// The composite reads the last member, so its block is the whole struct.
TEST(VolumetricCloudsNoiseOrigin, TheCompositeBlockHasTheLayoutOfTheStruct)
{
    const std::pair<const char*, size_t> expected[] = {
        {"thickness", offsetof(VolumetricCloudsParamsUBO, thickness)},
        {"sunColorR", offsetof(VolumetricCloudsParamsUBO, sunColorR)},
        {"skyLighting", offsetof(VolumetricCloudsParamsUBO, skyLighting)},
        {"iblUp", offsetof(VolumetricCloudsParamsUBO, iblUp)},
    };
    size_t size = 0;
    ExpectBlockOfTheStruct("Shaders/volumetric_clouds_composite.shaderpkg", 2u, expected, size);
    EXPECT_EQ(size, sizeof(VolumetricCloudsParamsUBO));
}
