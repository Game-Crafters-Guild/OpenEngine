// A Displace noise's size is meters on every planar terrain: the bake gives the same height at a world
// position whatever the terrain's Samples Per Meter, its size and its tile size. The planet arm is in
// TerrainModifierVolumeTests, the GPU kernel's in RenderPipelineDeclareTests.

#include <gtest/gtest.h>

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainTestHelpers.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

constexpr float32 kHeightScale = 64.0f;
constexpr float32 kNoiseAmplitude = 10.0f;
constexpr float32 kFeatureSize = 48.0f;
// The comparisons are of one float expression at one world position, so the arms agree to the bit;
// the tolerance only keeps a failure message readable.
constexpr float32 kAgreementMeters = 1.0e-4f;
// The noise must move the ground by more than this, or the agreement is vacuous.
constexpr float32 kMinimumReliefMeters = 1.0f;

struct ScopedTerrainService
{
    ScopedTerrainService()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }
    ~ScopedTerrainService() { TerrainService::Shutdown(); }
};

// A volume of `shape` centred at (x, z) with one Displace noise of `featureSize` meters. A circle has no
// falloff, so its weight is 1 inside the radius.
void CreateDisplaceNoise(ECS::World& world, Components::TerrainVolumeShape shape, float32 x, float32 z, float32 radius,
                         float32 featureSize)
{
    const ECS::EntityHandle e = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = shape;
    volume.Radius = radius;
    volume.Falloff = 0.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
    Components::WorldTransform transform{};
    transform.Position.X = x;
    transform.Position.Z = z;
    world.AddComponentImmediate<Components::WorldTransform>(e, transform);
    Components::TerrainNoiseEffect noise{};
    noise.Amplitude = kNoiseAmplitude;
    noise.Octaves = 3u;
    noise.Seed = 7u;
    noise.FeatureSize = featureSize;
    world.AddComponentImmediate<Components::TerrainNoiseEffect>(e, noise);
}

// A Flat tiled terrain at the origin with every tile resident and Full, and its entity.
TiledTerrainHandle CreateFlatTiledTerrain(ECS::World& world, float32 sizeX, float32 sizeZ, float32 samplesPerMeter)
{
    auto& svc = TerrainService::Get();
    TiledTerrainConfig config{};
    config.WorldSizeX = sizeX;
    config.WorldSizeZ = sizeZ;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = samplesPerMeter;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    const TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    for (uint32 z = 0; z < tiled->Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled->Config.TilesPerAxisX; ++x)
            svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;

    const ECS::EntityHandle e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = sizeX;
    terrain.SizeZ = sizeZ;
    terrain.HeightScale = kHeightScale;
    terrain.SamplesPerMeter = samplesPerMeter;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        e, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    return handle;
}

// The index of the tile that holds `position` on one axis, the last tile for the far edge.
int32 TileIndexOf(float32 position, float32 tileWorld, uint32 tiles)
{
    return std::min(static_cast<int32>(std::floor(position / tileWorld)), static_cast<int32>(tiles) - 1);
}

// The lattice index nearest to `local` meters from the tile's origin.
uint32 SampleIndexOf(float32 local, float32 spacing)
{
    return static_cast<uint32>(std::lround(local / spacing));
}

// The baked height in meters at world (x, z), a lattice point of the terrain.
float32 HeightAt(TiledTerrainHandle handle, float32 x, float32 z)
{
    const TiledTerrainData& tiled = *TerrainService::Get().GetTiledTerrainData(handle);
    const float32 tileWorld = tiled.Config.TileWorldSize;
    const TerrainTileData& tile = *tiled.Tiles.at(TileCoord{TileIndexOf(x, tileWorld, tiled.Config.TilesPerAxisX),
                                                            TileIndexOf(z, tileWorld, tiled.Config.TilesPerAxisZ)});
    const float32 spacing = tileWorld / static_cast<float32>(tile.Heightfield().GetWidth() - 1u);
    return tile.Heightfield().GetSample(
               SampleIndexOf(x - TileWorldOrigin(tiled.Corner().Float32X(), tile.Coord.X, tileWorld), spacing),
               SampleIndexOf(z - TileWorldOrigin(tiled.Corner().Float32Z(), tile.Coord.Z, tileWorld), spacing)) *
           kHeightScale;
}

// Bakes the world once.
void Bake(ECS::World& world)
{
    TerrainModifierSystem system;
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
}

// The heights of one terrain at every point of a grid of whole meters inside the circle at (x, z).
std::vector<float32> HeightsInCircle(TiledTerrainHandle handle, float32 x, float32 z, float32 radius)
{
    constexpr float32 kStepMeters = 4.0f;
    std::vector<float32> heights;
    for (float32 dz = -radius; dz <= radius; dz += kStepMeters)
        for (float32 dx = -radius; dx <= radius; dx += kStepMeters)
            if (dx * dx + dz * dz < radius * radius)
                heights.push_back(HeightAt(handle, x + dx, z + dz));
    return heights;
}

// Inside the smallest terrain under test, 256 m.
constexpr float32 kCircleCenter = 128.0f;

// One Displace noise circle of `featureSize` meters centered at (center, center) on one Flat tiled
// terrain, baked; the heights inside the circle.
std::vector<float32> BakeNoiseCircle(float32 sizeX, float32 sizeZ, float32 samplesPerMeter,
                                     float32 featureSize = kFeatureSize, float32 center = kCircleCenter)
{
    constexpr float32 kRadius = 90.0f;
    ScopedTerrainService services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrainHandle handle = CreateFlatTiledTerrain(world, sizeX, sizeZ, samplesPerMeter);
    CreateDisplaceNoise(world, Components::TerrainVolumeShape::Circle, center, center, kRadius, featureSize);
    Bake(world);
    return HeightsInCircle(handle, center, center, kRadius - 1.0f);
}

float32 LargestDifference(const std::vector<float32>& a, const std::vector<float32>& b)
{
    float32 largest = 0.0f;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i)
        largest = std::max(largest, std::abs(a[i] - b[i]));
    return largest;
}

float32 LargestMagnitude(const std::vector<float32>& heights)
{
    float32 largest = 0.0f;
    for (const float32 h : heights)
        largest = std::max(largest, std::abs(h));
    return largest;
}

uint32 TileWorldSizeOf(float32 sizeX, float32 sizeZ, float32 samplesPerMeter)
{
    ScopedTerrainService services;
    TiledTerrainConfig config{};
    config.WorldSizeX = sizeX;
    config.WorldSizeZ = sizeZ;
    config.SamplesPerMeter = samplesPerMeter;
    const TiledTerrainHandle handle = TerrainService::Get().CreateTiledTerrain(config);
    return static_cast<uint32>(TerrainService::Get().GetTiledTerrainData(handle)->Config.TileWorldSize);
}

} // namespace

// A 512 m terrain is one 512 m tile at 1 sample per meter and four 256 m tiles at 4: the noise keeps
// its bumps where they were.
TEST(TerrainNoiseFeatureSize, ASamplesPerMeterEditKeepsTheWavelength)
{
    ASSERT_EQ(TileWorldSizeOf(512.0f, 512.0f, 1.0f), 512u);
    ASSERT_EQ(TileWorldSizeOf(512.0f, 512.0f, 4.0f), 256u);
    const std::vector<float32> coarse = BakeNoiseCircle(512.0f, 512.0f, 1.0f);
    const std::vector<float32> fine = BakeNoiseCircle(512.0f, 512.0f, 4.0f);
    ASSERT_EQ(coarse.size(), fine.size());
    EXPECT_GT(LargestMagnitude(coarse), kMinimumReliefMeters) << "the noise moved no ground";
    EXPECT_LE(LargestDifference(coarse, fine), kAgreementMeters) << "the bumps moved with Samples Per Meter";
}

// A 256 m terrain is one tile; at 1024 x 512 m it is two 512 m tiles. The noise keeps its bumps.
TEST(TerrainNoiseFeatureSize, ATerrainThatGrowsPastOneTileKeepsTheWavelength)
{
    ASSERT_EQ(TileWorldSizeOf(256.0f, 256.0f, 2.0f), 256u);
    ASSERT_EQ(TileWorldSizeOf(1024.0f, 512.0f, 2.0f), 512u);
    const std::vector<float32> small = BakeNoiseCircle(256.0f, 256.0f, 2.0f);
    const std::vector<float32> grown = BakeNoiseCircle(1024.0f, 512.0f, 2.0f);
    ASSERT_EQ(small.size(), grown.size());
    EXPECT_GT(LargestMagnitude(small), kMinimumReliefMeters) << "the noise moved no ground";
    EXPECT_LE(LargestDifference(small, grown), kAgreementMeters) << "the bumps moved when the terrain grew";
}

// One Global Displace noise over a 256 m terrain (256 m tile) and a 512 m terrain (512 m tile) that
// overlap: at each shared world position the two terrains hold the same height.
TEST(TerrainNoiseFeatureSize, TwoTerrainsOfDifferentTileSizeAgreeUnderOneGlobalVolume)
{
    ScopedTerrainService services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrainHandle small = CreateFlatTiledTerrain(world, 256.0f, 256.0f, 2.0f);
    const TiledTerrainHandle large = CreateFlatTiledTerrain(world, 512.0f, 512.0f, 2.0f);
    ASSERT_NE(TerrainService::Get().GetTiledTerrainData(small)->Config.TileWorldSize,
              TerrainService::Get().GetTiledTerrainData(large)->Config.TileWorldSize);
    CreateDisplaceNoise(world, Components::TerrainVolumeShape::Global, 0.0f, 0.0f, 0.0f, kFeatureSize);
    Bake(world);

    const std::vector<float32> onSmall = HeightsInCircle(small, 128.0f, 128.0f, 120.0f);
    const std::vector<float32> onLarge = HeightsInCircle(large, 128.0f, 128.0f, 120.0f);
    EXPECT_GT(LargestMagnitude(onSmall), kMinimumReliefMeters) << "the noise moved no ground";
    EXPECT_LE(LargestDifference(onSmall, onLarge), kAgreementMeters)
        << "the two terrains disagree under one volume";
}

// A Feature Size of 0, a negative value or NaN bakes at the minimum, never a NaN height.
TEST(TerrainNoiseFeatureSize, AFeatureSizeBelowTheMinimumBakesAtTheMinimum)
{
    // At 0.1 m every whole meter is a lattice corner, where the noise is 0: the samples sit a quarter meter
    // off, on the 0.25 m lattice of 4 samples per meter.
    constexpr float32 kSamplesPerMeter = 4.0f;
    constexpr float32 kOffCornerCenter = kCircleCenter + 0.25f;
    const std::vector<float32> minimum = BakeNoiseCircle(512.0f, 512.0f, kSamplesPerMeter,
                                                         Components::kMinNoiseFeatureSizeMeters, kOffCornerCenter);
    EXPECT_GT(LargestMagnitude(minimum), kMinimumReliefMeters) << "the noise at the minimum moved no ground";
    for (const float32 size : {0.0f, -5.0f, std::numeric_limits<float32>::quiet_NaN()})
        EXPECT_EQ(BakeNoiseCircle(512.0f, 512.0f, kSamplesPerMeter, size, kOffCornerCenter), minimum)
            << "Feature Size " << size;
}
