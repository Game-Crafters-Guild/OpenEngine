#include "GlslShim.h"
#include "Wind/WindSettings.h"
#include <gtest/gtest.h>
#include <vector>

namespace ApplyShader
{
using namespace GameEngine::GlslShim;
using GameEngine::GlslShim::sqrt;
using GameEngine::GlslShim::abs;
using GameEngine::GlslShim::sin;
using GameEngine::GlslShim::cos;
using GameEngine::GlslShim::atan;
using GameEngine::GlslShim::length;
#include "GrassWindVolumesExtracted.h"
#include "GrassWindApplyExtracted.h"
}

TEST(GrassWindVolumes, OnlyGlobalContributionsFollowTheTerrainStrength)
{
    EXPECT_FLOAT_EQ(ApplyShader::kVegetationReferenceSpeed, GameEngine::Wind::kVegetationReferenceSpeed);
    EXPECT_FLOAT_EQ(ApplyShader::grassWindResponse(0.0f, true), 0.0f);
    EXPECT_FLOAT_EQ(8.0f * ApplyShader::grassWindResponse(0.35f, true), 0.35f);
    EXPECT_FLOAT_EQ(8.0f * ApplyShader::grassWindResponse(0.0f, false), 1.0f);
    ApplyShader::GrassResolvedWind wind{};
    ApplyShader::GrassWindVolume zone{};
    zone.VelocityWeight = ApplyShader::vec4(2, 0, 4, 1);
    wind = ApplyShader::grassBlendVolume(wind, zone, 1.0f, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(wind.instant.x, 3.0f);
    EXPECT_FLOAT_EQ(wind.instant.z, 6.0f);
    EXPECT_FLOAT_EQ(wind.velocity.z, 4.0f);
    zone.Mode.x = 1.0f;
    zone.VelocityWeight = ApplyShader::vec4(0, 0, 0, 1);
    wind = ApplyShader::grassBlendVolume(wind, zone, 0.5f, 0.0f, 1.0f);
    EXPECT_FLOAT_EQ(wind.instant.x, 1.5f);
    EXPECT_FLOAT_EQ(wind.velocity.z, 2.0f);
}

TEST(GrassWindVolumes, AShelteredZoneLeavesNoPhaseInTheNextLocalWind)
{
    ApplyShader::GrassResolvedWind wind{};
    ApplyShader::GrassWindVolume zone{};
    zone.CenterShape.w = -1.0f;
    zone.VelocityWeight = ApplyShader::vec4(3, 0, 0, 1);
    zone.Gust = ApplyShader::vec4(0, 5, 10, 0);
    wind = ApplyShader::grassBlendVolume(wind, zone, zone.VelocityWeight.w, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(wind.velocity.x, 3.0f);

    zone.VelocityWeight = ApplyShader::vec4(0, 0, 0, 1);
    wind = ApplyShader::grassBlendVolume(wind, zone, zone.VelocityWeight.w, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(wind.velocity.x, 0.0f);

    zone.VelocityWeight = ApplyShader::vec4(0, 0, 2, 0.25f);
    zone.Gust = ApplyShader::vec4(0, 1, 20, 0);
    wind = ApplyShader::grassBlendVolume(wind, zone, zone.VelocityWeight.w, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(wind.velocity.z, 0.5f);
    EXPECT_FLOAT_EQ(wind.instant.z, 0.75f);
    EXPECT_FLOAT_EQ(wind.instant.x, 0.0f);
}
