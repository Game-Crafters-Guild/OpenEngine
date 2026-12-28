#include "TerrainGrass/GrassPlacementElisionInputs.h"

#include "Terrain/TerrainTypes.h"

#include <gtest/gtest.h>

#include <array>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::TerrainGrass;

namespace
{

// A fully populated input set, so every test below perturbs ONE term of something that is
// otherwise identical. Values are arbitrary but distinct: a builder that dropped a term would
// still produce equal blobs if the terms it kept happened to collide.
struct Fixture
{
    std::vector<uint8> PlaceParams{1, 2, 3, 4, 5, 6, 7, 8};
    std::vector<uint8> TerrainParams{9, 10, 11, 12};
    std::vector<uint8> TerrainMaterials{15, 16, 17};
    std::vector<uint32> SeededIndirectWords{201, 0, 0, 202, 201, 7, 524288};

    GrassPlacementElisionInputs Make() const
    {
        GrassPlacementElisionInputs inputs;
        inputs.PlaceParams = PlaceParams;
        inputs.Plan.Params.NearDensity = 21.0f;
        inputs.Plan.Params.FarRadius = 369.5f;
        inputs.Plan.Params.Falloff = 2.0f;
        inputs.Plan.Params.Seed = 3.0f;
        inputs.Plan.CellSpan = 95;
        inputs.Plan.CellCount = 9025;
        inputs.Plan.PlannedCandidates = 524288;
        inputs.Plan.Capacity = 524288;
        inputs.Plan.Lod1StartDistance = 66.5f;
        inputs.Plan.RangeReduced = true;
        inputs.TerrainParams = TerrainParams;
        inputs.TerrainMaterials = TerrainMaterials;
        inputs.TerrainContentEpoch = 7;
        inputs.SurfacePageIdentity = 0xABCDEF0102030405ull;
        inputs.PageDeviceEpoch = 2;
        inputs.PageWindowSerial = 31;
        inputs.SurfacePlanes = 3u;
        inputs.SeededIndirectWords = SeededIndirectWords;
        return inputs;
    }
};

Rendering::ElisionInputBlob Build(const GrassPlacementElisionInputs& inputs)
{
    Rendering::ElisionInputBlob blob;
    BuildGrassPlacementElisionBlob(inputs, blob);
    return blob;
}

} // namespace

// The whole gate rests on this: identical inputs must produce identical bytes, or the placement
// dispatch recomputes forever and the elision never engages.
TEST(GrassPlacementElision, IdenticalInputsProduceIdenticalBytes)
{
    const Fixture fixture;
    const Rendering::ElisionInputBlob first = Build(fixture.Make());
    const Rendering::ElisionInputBlob second = Build(fixture.Make());
    EXPECT_TRUE(first == second);
    EXPECT_GT(first.SizeBytes(), 0u);
}

// Placement never reads wind. A moving gust must leave both terrain rows reusable, while an
// edit on either side of the wind fields must still invalidate the placement.
TEST(GrassPlacementElision, WindAloneKeepsEveryTerrainPlacement)
{
    const Fixture fixture;
    std::array<Terrain::TerrainGPUParams, 2> rows{};
    auto inputs = fixture.Make();
    inputs.TerrainParams = {reinterpret_cast<const uint8*>(rows.data()), sizeof(rows)};
    const auto base = Build(inputs);
    for (auto& row : rows)
    {
        row.GrassWindStrength = 0.25f;
        row.GrassWindRestingLean = 0.4f;
        row.GrassWindFlutterAmount = 0.6f;
        row.GrassWindFlutterSpeed = 1.0f;
        EXPECT_TRUE(Build(inputs) == base);

        row.GrassRange += 1.0f;
        EXPECT_FALSE(Build(inputs) == base);
        row.GrassRange -= 1.0f;
        ++row.GrassLayerIndex;
        EXPECT_FALSE(Build(inputs) == base);
        --row.GrassLayerIndex;
        ++row.GrassBacklightColor;
        EXPECT_FALSE(Build(inputs) == base);
        --row.GrassBacklightColor;
        ++row.GrassBladeSegments;
        EXPECT_FALSE(Build(inputs) == base);
        --row.GrassBladeSegments;
    }
}

// The other half: every term the kernels read must be able to force a recompute. A term left out
// of the blob is a term whose change is invisible to the gate, which is how an elided frame shows
// grass for the wrong camera, the wrong terrain, or the wrong surface pages.
TEST(GrassPlacementElision, EveryTermChangesTheBlob)
{
    const Fixture fixture;
    const Rendering::ElisionInputBlob base = Build(fixture.Make());

    {
        Fixture perturbed = fixture;
        perturbed.PlaceParams[3] ^= 0x01u; // the camera moved by one bit
        EXPECT_FALSE(Build(perturbed.Make()) == base) << "place params are not in the blob";
    }
    {
        Fixture perturbed = fixture;
        perturbed.TerrainParams[1] ^= 0x01u;
        EXPECT_FALSE(Build(perturbed.Make()) == base) << "terrain params are not in the blob";
    }
    {
        Fixture perturbed = fixture;
        perturbed.TerrainMaterials[2] ^= 0x01u; // a material's tint: the root colour every blade carries
        EXPECT_FALSE(Build(perturbed.Make()) == base) << "the terrain material table is not in the blob";
    }
    {
        // The last word is the pool size; the ones before it are the two LOD sub-mesh records.
        Fixture perturbed = fixture;
        perturbed.SeededIndirectWords.back() += 1u;
        EXPECT_FALSE(Build(perturbed.Make()) == base) << "the seeded pool size is not in the blob";
    }
    {
        Fixture perturbed = fixture;
        perturbed.SeededIndirectWords[4] += 1u; // LOD 1's first index: a rebuilt blade mesh
        EXPECT_FALSE(Build(perturbed.Make()) == base) << "the seeded LOD records are not in the blob";
    }

    const auto mutated = [&](auto&& mutate)
    {
        GrassPlacementElisionInputs inputs = fixture.Make();
        mutate(inputs);
        return Build(inputs);
    };
    EXPECT_FALSE(mutated([](auto& i) { i.TerrainContentEpoch += 1; }) == base)
        << "the terrain content epoch is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.SurfacePageIdentity ^= 1ull; }) == base)
        << "the paged terrain's identity is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.PageDeviceEpoch += 1; }) == base)
        << "the page feature's device epoch is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.PageWindowSerial += 1; }) == base)
        << "a page change under the cell window (the window serial) is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.SurfacePlanes ^= 4u; }) == base)
        << "the surface planes are not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.Params.NearDensity += 1.0f; }) == base)
        << "the authored density is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.Params.FarRadius += 1.0f; }) == base)
        << "the fitted range is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.Params.Falloff += 1.0f; }) == base)
        << "the falloff is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.Params.Seed += 1.0f; }) == base)
        << "the placement seed is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.CellSpan += 1; }) == base)
        << "the cell span is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.CellCount += 1; }) == base)
        << "the cell count is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.PlannedCandidates += 1; }) == base)
        << "the planned candidate count is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.Capacity += 1; }) == base)
        << "the pool capacity is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.Lod1StartDistance += 1.0f; }) == base)
        << "the LOD 1 distance is not in the blob";
    EXPECT_FALSE(mutated([](auto& i) { i.Plan.RangeReduced = false; }) == base)
        << "the range-reduced flag is not in the blob";
}

// Spans are length-prefixed for this case: a shorter run whose remaining bytes match the longer
// one it followed would otherwise compare equal, and a terrain leaving the scene is exactly that
// shape.
TEST(GrassPlacementElision, AShorterSpanDoesNotCompareEqualToItsPrefix)
{
    Fixture longer;
    longer.TerrainParams = {9, 10, 11, 12};
    Fixture shorter = longer;
    shorter.TerrainParams = {9, 10, 11};
    EXPECT_FALSE(Build(longer.Make()) == Build(shorter.Make()));
}

// Empty spans are legal (no terrain materials, no seeded constants yet) and must not make the builder
// produce a blob that collides with a populated one.
TEST(GrassPlacementElision, EmptySpansAreDistinctFromPopulatedOnes)
{
    const Fixture fixture;
    GrassPlacementElisionInputs empty = fixture.Make();
    empty.TerrainMaterials = {};
    EXPECT_FALSE(Build(empty) == Build(fixture.Make()));

    Rendering::ElisionInputBlob first;
    Rendering::ElisionInputBlob second;
    BuildGrassPlacementElisionBlob(empty, first);
    BuildGrassPlacementElisionBlob(empty, second);
    EXPECT_TRUE(first == second);
}
