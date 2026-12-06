// The far decision of Shaders/Includes/lod_select.glsl, lifted verbatim out of the shader at build time
// (ExtractShaderBlock.cmake) and compiled as C++ through GlslShim.h, so these tests run the shader's own code.
// Coverage is radius * |proj[1][1]| / clip w, as Rendering::LodProjection computes it for the scatter.

#include <gtest/gtest.h>

#include "GlslShim.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/LodProjection.h"

#include <cmath>
#include <initializer_list>
#include <utility>

// Inside the shim's namespace, so the block's exp2 resolves to the shim's before the standard library's.
namespace GameEngine::GlslShim::FarDecision
{
#include "FarDecisionExtracted.h"
} // namespace GameEngine::GlslShim::FarDecision

namespace
{
using GameEngine::GlslShim::FarDecision::ge_FarDecision;

// A far form whose budget edge is coverage 0.05 (25 x 0.002) and whose match edge is coverage 0.04
// (a 20 px radius in a raster 1000 px tall).
struct FarInputs
{
    float ProjScaleY = 1.0f;
    float BiasLog2 = 0.0f;
    float DensityCoverage = 0.002f;
    float FarDensityTerm = 25.0f;
    float PixelsToCoverage = 0.002f;
    float FarMatchRadiusPx = 20.0f;
    bool PrevFar = false;
    float Band = 0.0f;
};

constexpr float kMatchEdge = 0.04f;

bool Decide(const FarInputs& in, float sliceCoverage)
{
    return ge_FarDecision(in.ProjScaleY, sliceCoverage, in.BiasLog2, in.DensityCoverage, in.FarDensityTerm,
                          in.PixelsToCoverage, in.FarMatchRadiusPx, in.PrevFar, in.Band);
}

// A negative bias moves the budget edge only: above the match edge no bias makes a model far, and a positive
// bias keeps a model at its mesh levels below the budget edge.
TEST(FarDecision, ANegativeBiasNeverTakesAFarFormAboveItsMatch)
{
    FarInputs in;
    for (const float bias : {0.0f, -1.0f, -4.0f, -10.0f})
    {
        in.BiasLog2 = bias;
        EXPECT_FALSE(Decide(in, kMatchEdge * 1.01f)) << "bias " << bias;
        EXPECT_FALSE(Decide(in, 0.5f)) << "bias " << bias;
    }
    in.BiasLog2 = 0.0f;
    EXPECT_FALSE(Decide(in, 0.045f)) << "between the edges the match keeps the mesh";
    in.BiasLog2 = -1.0f;
    EXPECT_TRUE(Decide(in, 0.039f)) << "below both edges the model is far";
    in.BiasLog2 = 1.0f;
    EXPECT_FALSE(Decide(in, 0.039f)) << "a keep-detail bias holds the mesh: 0.078 is above the budget edge";
}

// Far terms of 0 are the row of every mesh that is not part of a far model: it is never far, whatever the
// coverage, the bias, the band or its history. One term of 0 alone also keeps it near.
TEST(FarDecision, AnUngroupedRowIsNeverFar)
{
    for (const auto& [term, match] : {std::pair{0.0f, 0.0f}, std::pair{25.0f, 0.0f}, std::pair{0.0f, 20.0f}})
        for (const float coverage : {1e-7f, 1e-3f, 0.039f, 0.5f})
            for (const float bias : {-10.0f, 0.0f})
                for (const bool prevFar : {false, true})
                {
                    FarInputs in;
                    in.FarDensityTerm = term;
                    in.FarMatchRadiusPx = match;
                    in.BiasLog2 = bias;
                    in.PrevFar = prevFar;
                    in.Band = 0.5f;
                    EXPECT_FALSE(Decide(in, coverage))
                        << "terms (" << term << ", " << match << ") coverage " << coverage << " bias " << bias;
                }
}

// The dwell band holds a far model on the match edge as on the budget edge: going near needs the coverage
// to pass the edge by (1 + band). With no far history the bare edges decide.
TEST(FarDecision, TheDwellBandHoldsTheMatchEdgeToo)
{
    FarInputs matchLimited;
    matchLimited.BiasLog2 = -4.0f;
    matchLimited.Band = 0.25f;
    EXPECT_FALSE(Decide(matchLimited, 0.045f)) << "near history: the bare match edge";
    matchLimited.PrevFar = true;
    EXPECT_TRUE(Decide(matchLimited, 0.045f)) << "far history: the match edge grows to 0.05";
    EXPECT_FALSE(Decide(matchLimited, 0.0505f)) << "past the grown match edge the model goes near";

    FarInputs budgetLimited;
    budgetLimited.FarMatchRadiusPx = 100.0f;
    budgetLimited.Band = 0.25f;
    EXPECT_FALSE(Decide(budgetLimited, 0.055f)) << "near history: the bare budget edge";
    budgetLimited.PrevFar = true;
    EXPECT_TRUE(Decide(budgetLimited, 0.055f)) << "far history: the budget edge grows to 0.0625";
    EXPECT_FALSE(Decide(budgetLimited, 0.063f));
}

// Every row of a far model passes the same sphere, bias and terms. At the match edge the decision flips at
// one coverage for every bias that keeps the budget edge farther out, and with the band off a row's history
// cannot move it, so rows with different histories still agree.
TEST(FarDecision, EveryRowOfAGroupDecidesTheSameAtTheMatchEdge)
{
    const float matchEdge = 20.0f * 0.002f;
    const float below = std::nextafter(matchEdge, 0.0f);
    for (const float bias : {0.0f, -0.25f, -2.0f, -6.0f})
        for (const bool prevFar : {false, true})
        {
            FarInputs in;
            in.BiasLog2 = bias;
            in.PrevFar = prevFar;
            EXPECT_TRUE(Decide(in, below)) << "bias " << bias << " far history " << prevFar;
            EXPECT_FALSE(Decide(in, matchEdge)) << "bias " << bias << " far history " << prevFar;
        }
}

// In a directional cascade the match is counted in the cascade's texels: a model is far where its sphere's radius is at
// most its match radius times the texel, at every distance of the eye, and the camera's pixel factor plays no part. A
// texel of 0 keeps the pixel factor.
TEST(FarDecision, ACascadeMeasuresTheMatchInItsTexels)
{
    using GameEngine::GlslShim::FarDecision::ge_FarMatchUnitToCoverage;
    constexpr float kRadius = 2.0f;
    FarInputs in;
    in.BiasLog2 = -10.0f;
    for (const float coverage : {1e-4f, 0.01f, 0.039f, 0.3f})
    {
        const float coarse = ge_FarMatchUnitToCoverage(coverage, kRadius, in.PixelsToCoverage, kRadius / 19.0f);
        const float fine = ge_FarMatchUnitToCoverage(coverage, kRadius, in.PixelsToCoverage, kRadius / 21.0f);
        EXPECT_TRUE(ge_FarDecision(in.ProjScaleY, coverage, in.BiasLog2, in.DensityCoverage, in.FarDensityTerm, coarse,
                                   in.FarMatchRadiusPx, false, 0.0f))
            << "a radius of 19 texels is within a match of 20, coverage " << coverage;
        EXPECT_FALSE(ge_FarDecision(in.ProjScaleY, coverage, in.BiasLog2, in.DensityCoverage, in.FarDensityTerm, fine,
                                    in.FarMatchRadiusPx, false, 0.0f))
            << "a radius of 21 texels is past a match of 20, coverage " << coverage;
    }
    EXPECT_EQ(ge_FarMatchUnitToCoverage(0.039f, kRadius, in.PixelsToCoverage, 0.0f), in.PixelsToCoverage);
}

// A 2D view has a projection scale of 0, and the scatter passes a coverage of 0 there: no far form.
TEST(FarDecision, ATwoDimensionalViewHasNoFarForm)
{
    for (const float projScaleY : {0.0f, -1.0f})
    {
        FarInputs in;
        in.ProjScaleY = projScaleY;
        in.BiasLog2 = -10.0f;
        EXPECT_FALSE(Decide(in, 0.0f)) << "projScaleY " << projScaleY;
        EXPECT_FALSE(Decide(in, 1e-4f)) << "projScaleY " << projScaleY;
    }
}

// In an orthographic view a sphere has one size at every distance: the height of the volume, not the
// distance, decides. A 1 m sphere in a volume 45 m tall covers 0.044: under the budget edge but above the
// match edge, so it stays near; in a volume 100 m tall it covers 0.02 (far).
TEST(FarDecision, AnOrthographicViewDecidesFarByItsHeightNotItsDistance)
{
    for (const auto& [height, far] : {std::pair{45.0f, false}, std::pair{100.0f, true}})
    {
        const float half = 0.5f * height;
        const auto proj = GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ(-half, half, -half, half, 0.1f,
                                                                                    5000.0f);
        GameEngine::Rendering::LodProjection projection;
        projection.ScaleY = std::abs(proj[1][1]);
        projection.ClipWPerDistance = std::abs(proj[2][3]);
        projection.ClipWConstant = std::abs(proj[3][3]);
        ASSERT_EQ(projection.ClipWPerDistance, 0.0f);
        ASSERT_EQ(projection.ClipWConstant, 1.0f);
        for (const float distance : {10.0f, 100.0f, 1000.0f})
        {
            FarInputs in;
            in.ProjScaleY = projection.ScaleY;
            EXPECT_EQ(Decide(in, projection.Coverage(1.0f, distance)), far)
                << "volume " << height << " m tall, sphere " << distance << " m away";
        }
    }
}
} // namespace
