#include "OceanParamsProbeTest.h"

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

using namespace GameEngine::Ocean;

namespace
{
// One case of the probe (water_contact_line_probe.comp), std430 vec4.
struct ContactCase
{
    float Gap;
    float Width;
    float GapPerPixelX;
    float GapPerPixelY;
};

// One result of the probe, std430 vec4.
struct ContactResult
{
    float ContactLine;
    float FoamLine;
    float FoamWash;
    float Unused;
};

constexpr float kLineWidth = 1.0f / 6.0f;

// The line's profile averaged over a unit pixel by a midpoint grid of kSamples by kSamples points, with the
// gap linear across the pixel. The grid resolves a line a hundredth of a pixel wide with 10 points per width.
double NumericPixelAverage(const ContactCase& c)
{
    constexpr int kSamples = 1024;
    double sum = 0.0;
    for (int y = 0; y < kSamples; ++y)
    {
        const double v = (y + 0.5) / kSamples - 0.5;
        for (int x = 0; x < kSamples; ++x)
        {
            const double u = (x + 0.5) / kSamples - 0.5;
            const double gap = c.Gap + c.GapPerPixelX * u + c.GapPerPixelY * v;
            sum += std::exp(-std::fabs(gap) / c.Width);
        }
    }
    return sum / (static_cast<double>(kSamples) * kSamples);
}

class WaterContactLineShaderTest : public OceanParamsProbeTest
{
  protected:
    void SetUp() override { SetUpProbe("water_contact_line_probe"); }

    // Evaluates the contact line and the water's foam profile at every case, with the foam depth `foamDepth` (m).
    // The probe's input is the foam depth in its first row, then the cases. It binds no parameter block.
    std::vector<ContactResult> Run(float foamDepth, const std::vector<ContactCase>& cases)
    {
        std::vector<ContactCase> input{{foamDepth, 0.0f, 0.0f, 0.0f}};
        input.insert(input.end(), cases.begin(), cases.end());
        std::vector<ContactResult> result(cases.size(), ContactResult{-17.0f, -17.0f, -17.0f, -17.0f});
        Dispatch(nullptr, input.data(), input.size() * sizeof(ContactCase), result.data(),
                 result.size() * sizeof(ContactResult));
        return result;
    }

    // Expects the contact line of every case to equal the numeric pixel average within 1 % of the value.
    void ExpectPixelAverage(const std::vector<ContactCase>& cases)
    {
        const std::vector<ContactResult> result = Run(OceanParamsGPU{}.IntersectionFoamDepth, cases);
        for (size_t caseIndex = 0; caseIndex < cases.size(); ++caseIndex)
        {
            SCOPED_TRACE(::testing::Message() << "gap=" << cases[caseIndex].Gap << " width=" << cases[caseIndex].Width
                                              << " derivatives=(" << cases[caseIndex].GapPerPixelX << ", "
                                              << cases[caseIndex].GapPerPixelY << ")");
            const double expected = NumericPixelAverage(cases[caseIndex]);
            EXPECT_NEAR(result[caseIndex].ContactLine, expected, 0.01 * expected + 1.0e-6);
        }
    }
};
} // namespace

// A thin line across the pixel's center, straight (the gap changes along x only) and on a diagonal (along x and
// y alike). The diagonal line is longer inside the pixel, so its average is higher.
TEST_F(WaterContactLineShaderTest, AThinLineAcrossThePixelCenterAveragesOverThePixel)
{
    ExpectPixelAverage({{0.0f, kLineWidth, 7.0f, 0.0f}, {0.0f, kLineWidth, 5.0f, 5.0f}, {0.0f, kLineWidth, -4.0f, 3.0f}});
}

// A thin line at the pixel's edge: the pixel holds half of it, straight and on a diagonal.
TEST_F(WaterContactLineShaderTest, AThinLineAtThePixelEdgeAveragesOverThePixel)
{
    ExpectPixelAverage({{3.5f, kLineWidth, 7.0f, 0.0f}, {-3.5f, kLineWidth, 7.0f, 0.0f}, {5.0f, kLineWidth, 5.0f, 5.0f}});
}

// A line a hundredth of a pixel wide keeps its area: the pixel that holds it reads twice its width over the span.
TEST_F(WaterContactLineShaderTest, ALineAHundredthOfAPixelWideKeepsItsArea)
{
    const std::vector<ContactCase> cases{{0.0f, 0.01f, 1.0f, 0.0f}, {0.2f, 0.01f, 0.7f, 0.7f}};
    ExpectPixelAverage(cases);
    const std::vector<ContactResult> result = Run(OceanParamsGPU{}.IntersectionFoamDepth, cases);
    EXPECT_NEAR(result[0].ContactLine, 2.0f * 0.01f / 1.0f, 1.0e-4f);
}

// A gap that changes by a tenth of the width across the pixel draws the unfiltered profile. The largest difference is
// at the line's center, where the profile has a kink: about a quarter of the span over the width (0.03 bounds it).
TEST_F(WaterContactLineShaderTest, AGapThatChangesLittleAcrossThePixelDrawsTheUnfilteredProfile)
{
    const float span = kLineWidth / 10.0f;
    const std::vector<ContactCase> cases{{0.0f, kLineWidth, span, 0.0f},
                                         {kLineWidth, kLineWidth, span, 0.5f * span},
                                         {-2.0f * kLineWidth, kLineWidth, 0.0f, span}};
    const std::vector<ContactResult> result = Run(OceanParamsGPU{}.IntersectionFoamDepth, cases);
    for (size_t caseIndex = 0; caseIndex < cases.size(); ++caseIndex)
    {
        SCOPED_TRACE(::testing::Message() << "gap=" << cases[caseIndex].Gap);
        EXPECT_NEAR(result[caseIndex].ContactLine, std::exp(-std::fabs(cases[caseIndex].Gap) / kLineWidth), 0.03f);
    }
    EXPECT_NEAR(result[1].ContactLine, std::exp(-1.0f), 1.0e-3f);
}

// The pixels of a row across a thin line hold the line's area: their sum is the integral of the profile, twice the
// width, over the gap's change per pixel along the row. Straight and diagonal lines, a line on a pixel's center and
// one between pixels.
TEST_F(WaterContactLineShaderTest, ARowOfPixelsAcrossALineSumsToTheLineArea)
{
    struct Row
    {
        float StepX;
        float StepY;
        float Offset;
    };
    for (const Row row : {Row{7.0f, 0.0f, 0.0f}, Row{7.0f, 0.0f, 0.37f}, Row{5.0f, 5.0f, 0.5f}, Row{0.3f, 0.1f, 0.21f}})
    {
        SCOPED_TRACE(::testing::Message() << "step=(" << row.StepX << ", " << row.StepY << ") offset=" << row.Offset);
        std::vector<ContactCase> cases;
        for (int pixel = -64; pixel <= 64; ++pixel)
            cases.push_back({(pixel + row.Offset) * row.StepX, kLineWidth, row.StepX, row.StepY});
        double sum = 0.0;
        for (const ContactResult& result : Run(OceanParamsGPU{}.IntersectionFoamDepth, cases))
            sum += result.ContactLine;
        const double area = 2.0 * kLineWidth / row.StepX;
        EXPECT_NEAR(sum, area, 0.005 * area);
    }
}

// The lake's far bank: the water lies 600 m away and the gap changes by about 7 m per pixel. At a gap of 0 or of one
// depth quantum, each foam term is the term's area (twice its width) over the gap's change per pixel, and never
// draws at full strength.
TEST_F(WaterContactLineShaderTest, AContactThinnerThanAPixelDrawsNoFullStrengthLine)
{
    constexpr float kNear = 0.01f;
    constexpr float kWaterEyeDepth = 600.0f;
    constexpr float kGapPerPixel = 7.0f;
    // One step of the reverse-Z raw depth at the water's depth, in meters of eye depth.
    const float raw = kNear / kWaterEyeDepth;
    const float quantum = kWaterEyeDepth - kNear / std::nextafter(raw, 1.0f);
    ASSERT_GT(quantum, 0.0f);

    OceanParamsGPU params{};
    ASSERT_FLOAT_EQ(params.IntersectionFoamDepth, 1.0f);
    const float lineArea = 2.0f * params.IntersectionFoamDepth / 6.0f / kGapPerPixel;
    const float washArea = 2.0f * params.IntersectionFoamDepth / 2.0f / kGapPerPixel;
    const std::vector<ContactCase> cases{{0.0f, kLineWidth, kGapPerPixel, 0.0f},
                                         {quantum, kLineWidth, kGapPerPixel, 0.0f},
                                         {-quantum, kLineWidth, kGapPerPixel, 0.0f}};
    const std::vector<ContactResult> result = Run(params.IntersectionFoamDepth, cases);
    for (size_t caseIndex = 0; caseIndex < cases.size(); ++caseIndex)
    {
        SCOPED_TRACE(::testing::Message() << "gap=" << cases[caseIndex].Gap);
        EXPECT_NEAR(result[caseIndex].FoamLine, lineArea, 0.01f * lineArea);
        EXPECT_NEAR(result[caseIndex].FoamWash, washArea, 0.02f * washArea);
    }
}

// A bank near the camera: the gap changes by at most a tenth of the narrow line's width across a pixel, so the line
// and the wash keep their unfiltered profile. At the center the pixel average is lower by about a quarter of the
// span over the term's width, plus the effect of the short span's floor of a 32nd of the width.
TEST_F(WaterContactLineShaderTest, AContactWiderThanAPixelKeepsItsFullLine)
{
    OceanParamsGPU params{};
    params.IntersectionFoamDepth = 0.6f;
    const float lineWidth = params.IntersectionFoamDepth / 6.0f;
    const std::vector<ContactCase> cases{{0.0f, lineWidth, 0.01f, 0.0f},
                                         {0.05f, lineWidth, 0.005f, 0.005f},
                                         {-0.1f, lineWidth, 0.0f, 0.01f},
                                         {0.4f, lineWidth, 0.01f, -0.002f}};
    const std::vector<ContactResult> result = Run(params.IntersectionFoamDepth, cases);
    for (size_t caseIndex = 0; caseIndex < cases.size(); ++caseIndex)
    {
        SCOPED_TRACE(::testing::Message() << "gap=" << cases[caseIndex].Gap);
        const float gap = std::fabs(cases[caseIndex].Gap);
        EXPECT_NEAR(result[caseIndex].FoamLine, std::exp(-gap / lineWidth), 0.03f);
        EXPECT_NEAR(result[caseIndex].FoamWash, std::exp(-gap * 2.0f / params.IntersectionFoamDepth), 0.015f);
    }
}
