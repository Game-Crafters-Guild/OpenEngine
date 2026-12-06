#include "DebugServer/Terrain/TerrainStatsReport.h"

#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/CBTWaterPlane.h"
#include "Components/Terrain/Terrain.h"

#include <gtest/gtest.h>

#include <string>

using namespace GameEngine;

namespace
{

constexpr float kTargetPixelError = 8.0f;

// A feature driven the way CBTUpdateSystem drives it: the screen-space metric with the pool-pressure switch on.
void DriveFeature(CBTTerrainECS::CBTRenderFeature& feature, uint32_t domainMode)
{
    CBTTerrain::CBTClassifyDesc classify;
    classify.Mode = CBTTerrain::kClassifyScreenSpace;
    classify.PoolPressure = 1u;
    CBTTerrainECS::CBTRenderFeature::DomainConfig domain;
    domain.DomainMode = domainMode;
    feature.SetActive(true, classify, kTargetPixelError, Components::kNoTerrainSeaLevel, domain, 0u);
}

} // namespace

// A planar terrain has no planet: its row carries no radius and no sphere relief.
TEST(TerrainTessellationReport, APlanarTerrainHasNoPlanetFields)
{
    CBTTerrainECS::CBTRenderFeature feature;
    DriveFeature(feature, CBTTerrain::kDomainPlanar);
    const nlohmann::json r = Editor::DescribeCBTDomain(feature);
    EXPECT_EQ(r.at("domain").get<std::string>(), "planar");
    EXPECT_TRUE(r.at("planetRadius").is_null()) << r.dump();
    EXPECT_TRUE(r.at("reliefAmplitude").is_null()) << r.dump();
    EXPECT_TRUE(r.at("reliefOctaves").is_null()) << r.dump();

    CBTTerrainECS::CBTRenderFeature planet;
    DriveFeature(planet, CBTTerrain::kDomainSpherical);
    EXPECT_FLOAT_EQ(Editor::DescribeCBTDomain(planet).at("planetRadius").get<float>(),
                    planet.GetDomainConfig().PlanetRadius);
}

// The kernels run the pool-pressure controller on a planar domain only (Kernel_Reset), so the switch alone does not
// arm it on a planet.
TEST(TerrainTessellationReport, PoolPressureSaysWhetherTheKernelsRunTheController)
{
    CBTTerrainECS::CBTRenderFeature planet;
    DriveFeature(planet, CBTTerrain::kDomainSpherical);
    EXPECT_FALSE(Editor::DescribeCBTDomain(planet).at("poolPressure").get<bool>());

    CBTTerrainECS::CBTRenderFeature planar;
    DriveFeature(planar, CBTTerrain::kDomainPlanar);
    EXPECT_TRUE(Editor::DescribeCBTDomain(planar).at("poolPressure").get<bool>());
}

// A settled tree keeps merge requests that its neighbors refuse, and merges nothing: the reply counts them as
// mergeWished, and no field reads as a merge stall.
TEST(TerrainTessellationReport, ASettledTreeReportsItsMergeRequestsAsMergeWished)
{
    CBTTerrain::CBTTessellationStats settled;
    settled.MergeDemand = 4767;
    settled.MergeServed = 0;
    const nlohmann::json r = Editor::DescribeCBTMerges(settled);
    EXPECT_FALSE(r.contains("mergeDemand")) << r.dump();
    EXPECT_EQ(r.at("mergeWished").get<int32_t>(), 4767);
    EXPECT_EQ(r.at("mergeServed").get<int32_t>(), 0);
}

// The reply carries the water plane the classify reads, where it comes from, and whether the kernels apply it.
TEST(TerrainTessellationReport, TheWaterPlaneNamesItsSourceAndAppliesOnAPlanarTerrainOnly)
{
    const CBTTerrainECS::CBTWaterPlane ocean{CBTTerrainECS::CBTWaterPlaneSource::Ocean, 12.5f, 6.0f, 8.0f};
    const nlohmann::json planar = Editor::DescribeCBTWaterPlane(ocean, CBTTerrain::kDomainPlanar);
    ASSERT_TRUE(planar.is_object()) << planar.dump();
    EXPECT_TRUE(planar.at("applies").get<bool>());
    EXPECT_EQ(planar.at("source").get<std::string>(), "ocean");
    EXPECT_FLOAT_EQ(planar.at("surfaceY").get<float>(), 12.5f);
    EXPECT_FLOAT_EQ(planar.at("marginM").get<float>(), 6.0f);
    EXPECT_FLOAT_EQ(planar.at("submergedCoarsen").get<float>(), 8.0f);

    const nlohmann::json planet = Editor::DescribeCBTWaterPlane(ocean, CBTTerrain::kDomainSpherical);
    EXPECT_FALSE(planet.at("applies").get<bool>());
    EXPECT_FALSE(planet.at("note").get<std::string>().empty());

    const CBTTerrainECS::CBTWaterPlane none{CBTTerrainECS::CBTWaterPlaneSource::NoWater};
    const nlohmann::json dry = Editor::DescribeCBTWaterPlane(none, CBTTerrain::kDomainPlanar);
    EXPECT_FALSE(dry.at("applies").get<bool>());
    EXPECT_EQ(dry.at("source").get<std::string>(), "none");
    EXPECT_TRUE(dry.at("surfaceY").is_null()) << dry.dump();
}
