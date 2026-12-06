#include <gtest/gtest.h>

#include "TerrainZoneTiledFixture.h"

#include "Components/Terrain/TerrainModifiers.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::TerrainECS;

namespace
{

constexpr uint32 kLargestZone = kMaxZoneDimension;
constexpr float32 kStepSeconds = 1.0f / 60.0f;
// A terrain move changes the terrain state: the system owes a full bake from its last gather.
constexpr float32 kMoveMetres = 1.0f;
// A height and a splat byte the bake does not write here: the timed bake must write over every one.
constexpr float32 kSentinelHeight = -12345.0f;
constexpr uint8 kSentinelSplat = 0xA5;

// Row-major texels of `format` over a largest zone: a fixed ramp with no zero texel, so no chunk reads as empty.
std::vector<uint8> RampRows(ZonePayloadFormat format)
{
    const std::size_t texels = static_cast<std::size_t>(kLargestZone) * kLargestZone;
    std::vector<uint8> rows(texels * ZonePayloadBytesPerTexel(format));
    for (uint32 z = 0; z < kLargestZone; ++z)
        for (uint32 x = 0; x < kLargestZone; ++x)
        {
            const std::size_t i = static_cast<std::size_t>(z) * kLargestZone + x;
            if (format == ZonePayloadFormat::PaintMaskR8)
            {
                rows[i] = static_cast<uint8>(1u + (x + 2u * z) % 254u);
                continue;
            }
            const float32 offset = 0.5f + static_cast<float32>((3u * x + 5u * z) % 97u) * 0.01f;
            std::memcpy(rows.data() + i * sizeof(float32), &offset, sizeof(float32));
        }
    return rows;
}

uint64 TileChecksum(const TerrainTileData& tile, uint64* splat)
{
    const Terrain::HeightfieldData& heights = tile.Heightfield();
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    for (uint32 z = 0; z < heights.GetHeight(); ++z)
        for (uint32 x = 0; x < heights.GetWidth(); ++x)
            hash = Hashing::Fnv1a64Value(hash, heights.GetSample(x, z));
    *splat = Hashing::Fnv1a64(tile.Splatmap.data(), tile.Splatmap.size());
    return hash;
}

// Overwrites the tile's heights and splat with the sentinels, so a bake that skips a sample leaves one behind.
void FillSentinels(TerrainTileData& tile)
{
    tile.WritableHeightfield().Fill(kSentinelHeight);
    std::fill(tile.Splatmap.begin(), tile.Splatmap.end(), kSentinelSplat);
}

std::size_t CountRewrittenHeights(const Terrain::HeightfieldData& heights)
{
    const float32* samples = heights.GetRawSamples();
    return static_cast<std::size_t>(std::count_if(samples, samples + heights.GetSampleCount(),
                                                  [](float32 h) { return h != kSentinelHeight; }));
}

// The splat texels whose layer 1 weight (byte 1 of RGBA8) is not zero: the paint zone's reach.
std::size_t CountLayerOneTexels(const std::vector<uint8>& splat)
{
    std::size_t count = 0;
    for (std::size_t i = 1; i < splat.size(); i += 4)
        count += splat[i] != 0 ? 1u : 0u;
    return count;
}

void MoveTerrainX(TestZoneTiled::OneTileTerrain& terrain, float32 x)
{
    terrain.World.GetComponentForWrite<Components::WorldTransform>(terrain.Entity)->Position.X = x;
}

} // namespace

// The sampler ratio gate's timed step (GE-329 piece 3b, preregistered): the inline full bake of one 1025 x 1025 tile
// under a sculpt zone and a paint zone of the largest size, both over the whole tile, from the gathered stack: the
// gather and two bakes come first, not timed. Disabled: it runs only in a timing window (--gtest_also_run_disabled_tests).
TEST(TerrainZoneSamplerGate, DISABLED_InlineFullBakeUnderLargestZones)
{
    TestZoneTiled::OneTileTerrain terrain;
    TerrainService& svc = TerrainService::Get();
    const GUID sculptGuid = GUID::Generate();
    const GUID paintGuid = GUID::Generate();
    svc.SeedZonePayloadForTests(sculptGuid,
                                TestZoneTiled::PayloadOfRows(ZonePayloadFormat::SculptOffsetR32F, kLargestZone,
                                                             kLargestZone, RampRows(ZonePayloadFormat::SculptOffsetR32F)));
    svc.SeedZonePayloadForTests(paintGuid, TestZoneTiled::PayloadOfRows(ZonePayloadFormat::PaintMaskR8, kLargestZone,
                                                                        kLargestZone,
                                                                        RampRows(ZonePayloadFormat::PaintMaskR8)));
    const float32 half = 0.5f * TestZoneTiled::kTileWorld;
    Components::TerrainSculptZone sculpt{};
    sculpt.ExtentX = half;
    sculpt.ExtentZ = half;
    sculpt.PayloadRef.Set(sculptGuid);
    terrain.AddZone(sculpt, half, half);
    Components::TerrainPaintZone paint{};
    paint.ExtentX = half;
    paint.ExtentZ = half;
    paint.LayerIndex = 1;
    paint.PayloadRef.Set(paintGuid);
    terrain.AddZone(paint, half, half);

    // The first update gathers the two zones and bakes the whole tile.
    TerrainModifierSystem system;
    system.Update(terrain.World, kStepSeconds);
    ASSERT_TRUE(terrain.Tiled->ResidentSplatsBaked);
    uint64 warmSplat = 0;
    const uint64 warmHeights = TileChecksum(terrain.Tile(), &warmSplat);

    // A terrain move changes the terrain state, which owes a full bake from the last gather and no gather. After the
    // move back, the sentinels show that the timed update writes every height and splat byte again.
    MoveTerrainX(terrain, kMoveMetres);
    system.Update(terrain.World, kStepSeconds);
    MoveTerrainX(terrain, 0.0f);
    FillSentinels(terrain.Tile());
    const uint64 gathersBefore = TerrainModifierSystem::GetGatherCount();
    const auto start = std::chrono::steady_clock::now();
    system.Update(terrain.World, kStepSeconds);
    const auto baked = std::chrono::steady_clock::now();
    const uint64 timedGathers = TerrainModifierSystem::GetGatherCount() - gathersBefore;
    // The fixture's world has no job pool: the bake runs whole on this thread and fans out no band (0).
    const uint32 bands = system.GetLastBakeBandCountForTests();
    system.Update(terrain.World, kStepSeconds);
    const auto quiet = std::chrono::steady_clock::now();
    uint64 splat = 0;
    const uint64 heights = TileChecksum(terrain.Tile(), &splat);
    const Terrain::HeightfieldData& tileHeights = terrain.Tile().Heightfield();
    const std::size_t rewritten = CountRewrittenHeights(tileHeights);
    const auto [lowest, highest] =
        std::minmax_element(tileHeights.GetRawSamples(), tileHeights.GetRawSamples() + tileHeights.GetSampleCount());
    const std::size_t layerOneTexels = CountLayerOneTexels(terrain.Tile().Splatmap);
    EXPECT_EQ(timedGathers, 0u) << "the timed update gathered";
    EXPECT_EQ(heights, warmHeights) << "the timed bake left a height that is not the first bake's";
    EXPECT_EQ(splat, warmSplat) << "the timed bake left a splat byte that is not the first bake's";

    const char* rev = std::getenv("GE_GATE_REV");
    std::printf("GATE arm=%s rev=%s bake_ms=%.3f quiet_update_ms=%.3f bands=%u heights_fnv=%016llx splat_fnv=%016llx\n",
                TestZoneTiled::kZoneTexelPath, rev ? rev : "unset",
                std::chrono::duration<double, std::milli>(baked - start).count(),
                std::chrono::duration<double, std::milli>(quiet - baked).count(), bands,
                static_cast<unsigned long long>(heights), static_cast<unsigned long long>(splat));
    std::printf("GATE-PROOF tile=%ux%u zones=%ux%u timed_gathers=%llu rewritten=%zu of %zu height_range=%.3f..%.3f "
                "layer1_texels=%zu of %zu\n",
                tileHeights.GetWidth(), tileHeights.GetHeight(), kLargestZone, kLargestZone,
                static_cast<unsigned long long>(timedGathers), rewritten, tileHeights.GetSampleCount(), *lowest, *highest,
                layerOneTexels, terrain.Tile().Splatmap.size() / 4);
}
