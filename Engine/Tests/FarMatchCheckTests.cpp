// The measures of a far form against its mesh (FarMatchMeasures.h): the 2 x 2 resolve and the scores, on
// images built on the host; and the match check's ladder (FarMatchCapture.h) and match size (FarMatchCheck.h), on
// records built here.

#include "Engine/Rendering/FarRepresentation/FarMatchCapture.h"
#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "Engine/Rendering/FarRepresentation/FarMatchMeasures.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/VectorOps.h"
#include "Types/Color.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <iterator>
#include <random>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using Mathematics::Vector3;

namespace
{

constexpr uint32 kImageSize = 32u;
constexpr float kDiscRadius = 4.0f;
constexpr uint8 kDiscGray = 120u;

// The axes of a capture that already holds the image's frame.
FarFrameAxes IdentityAxes()
{
    return {Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f)};
}

// A capture of kImageSize x kImageSize texels at 2 x 2 samples: a disc of kDiscRadius texels whose center
// is `shiftSamples` samples right of the image's center, in gray `color` (an sRGB byte); the rest is cleared,
// as a target holds what the alpha test discarded.
struct DiscCapture
{
    Vector<uint8> Color;
    Vector<uint8> NormalDepth;
    Vector<uint8> Surface;

    DiscCapture(uint32 shiftSamples, uint8 color)
    {
        const uint32 side = kImageSize * kFarCaptureSupersample;
        Color.assign(side * side * 4u, uint8(0));
        NormalDepth.assign(side * side * 8u, uint8(0));
        Surface.assign(side * side * 4u, uint8(255));
        const float center = 0.5f * static_cast<float>(side);
        const float radius = kDiscRadius * static_cast<float>(kFarCaptureSupersample);
        for (uint32 y = 0; y < side; ++y)
            for (uint32 x = 0; x < side; ++x)
            {
                const std::size_t sample = static_cast<std::size_t>(y) * side + x;
                const float dx = static_cast<float>(x) + 0.5f - center - static_cast<float>(shiftSamples);
                const float dy = static_cast<float>(y) + 0.5f - center;
                const bool inside = dx * dx + dy * dy <= radius * radius;
                Color[sample * 4u + 3u] = inside ? uint8(255) : uint8(0);
                if (inside)
                    for (uint32 channel = 0; channel < 3u; ++channel)
                        Color[sample * 4u + channel] = color;
            }
    }

    FarResolvedImage Resolve() const
    {
        return ResolveFarCapture({Color, NormalDepth, Surface, kImageSize * kFarCaptureSupersample}, 0u, 0u,
                                 kImageSize, IdentityAxes());
    }
};

} // namespace

// A shift of one sample, half a texel, moves the outline by under one texel: the tolerant overlap counts it
// as no error, where the plain overlap sees it.
TEST(FarMatchCheck, TheToleranceForgivesAShiftUnderOnePixel)
{
    const FarResolvedImage reference = DiscCapture(0u, kDiscGray).Resolve();
    const FarResolvedImage candidate = DiscCapture(1u, kDiscGray).Resolve();
    const FarMatchScore score = ScoreFarMatch(reference, candidate);
    EXPECT_LT(score.Overlap, 1.0f) << "the shifted disc covers the same texels: the test shows nothing";
    EXPECT_FLOAT_EQ(score.TolerantOverlap, 1.0f);
}

// A shift of two texels leaves a band of one texel on each side of the disc outside the other's dilation:
// for a disc of radius 4 texels that is more than a tenth of the union, under the gate of 0.90.
TEST(FarMatchCheck, AShiftOfTwoPixelsFailsTheTolerantOverlap)
{
    const FarResolvedImage reference = DiscCapture(0u, kDiscGray).Resolve();
    const FarResolvedImage candidate = DiscCapture(4u, kDiscGray).Resolve();
    const FarMatchScore score = ScoreFarMatch(reference, candidate);
    EXPECT_LT(score.TolerantOverlap, 0.90f);
    EXPECT_GT(score.TolerantOverlap, score.Overlap) << "the dilation forgave nothing";
}

// A capture with no normal and no surface samples resolves its coverage and color as a full capture does, and leaves
// the normal, depth and roughness at their values for no sample.
TEST(FarMatchCheck, AColorOnlyCaptureResolvesCoverageAndColor)
{
    const DiscCapture disc(0u, kDiscGray);
    const FarResolvedImage full = disc.Resolve();
    const FarResolvedImage colorOnly =
        ResolveFarCapture({disc.Color, {}, {}, kImageSize * kFarCaptureSupersample}, 0u, 0u, kImageSize, IdentityAxes());
    ASSERT_EQ(colorOnly.Size, full.Size);
    EXPECT_EQ(colorOnly.Coverage, full.Coverage);
    for (uint32 texel = 0; texel < kImageSize * kImageSize; ++texel)
    {
        EXPECT_EQ(colorOnly.LinearColor[texel].x, full.LinearColor[texel].x) << "texel " << texel;
        EXPECT_EQ(colorOnly.LinearColor[texel].y, full.LinearColor[texel].y) << "texel " << texel;
        EXPECT_EQ(colorOnly.LinearColor[texel].z, full.LinearColor[texel].z) << "texel " << texel;
        EXPECT_FLOAT_EQ(colorOnly.MeanNormal[texel].Length(), 1.0f) << "texel " << texel;
        EXPECT_EQ(colorOnly.Roughness[texel], 1.0f) << "texel " << texel;
    }
}

// The luminance is what a frame shows: each texel with coverage above 0 counts by its coverage. The reference's
// texels at coverage 0 hold a bright color and count for nothing. Per row, the candidate has 8 texels of gray 0.2 at
// coverage 1 and 24 white texels at coverage 0.25: (8 x 0.2 + 24 x 0.25) / (8 + 24 x 0.25) = 7.6 / 14.
TEST(FarMatchCheck, TheLuminanceMeasureWeightsEachTexelByItsCoverage)
{
    constexpr float kGray = 0.2f;
    FarResolvedImage reference(kImageSize);
    FarResolvedImage candidate(kImageSize);
    for (uint32 texel = 0; texel < kImageSize * kImageSize; ++texel)
    {
        const uint32 x = texel % kImageSize;
        reference.Coverage[texel] = x < kImageSize / 2u ? 1.0f : 0.0f;
        reference.LinearColor[texel] = x < kImageSize / 2u ? Vector3(kGray, kGray, kGray) : Vector3(1.0f, 1.0f, 1.0f);
        candidate.Coverage[texel] = x < kImageSize / 4u ? 1.0f : 0.25f;
        candidate.LinearColor[texel] = x < kImageSize / 4u ? Vector3(kGray, kGray, kGray) : Vector3(1.0f, 1.0f, 1.0f);
    }
    const FarMatchScore score = ScoreFarMatch(reference, candidate);
    EXPECT_NEAR(score.ReferenceLuminance, kGray, 1.0e-6f);
    EXPECT_NEAR(score.CandidateLuminance, 7.6f / 14.0f, 1.0e-5f);
}

namespace
{

// The alpha byte of capture sample (x, y), in samples from the image's top left.
using SampleAlpha = uint8 (*)(uint32 x, uint32 y);

// A color-only capture of kImageSize x kImageSize texels at 2 x 2 samples, gray kDiscGray where `alphaAt` gives an
// alpha above 0, cleared elsewhere.
FarResolvedImage ResolveSamples(SampleAlpha alphaAt)
{
    const uint32 side = kImageSize * kFarCaptureSupersample;
    Vector<uint8> color(side * side * 4u, uint8(0));
    for (uint32 y = 0; y < side; ++y)
        for (uint32 x = 0; x < side; ++x)
        {
            const uint8 alpha = alphaAt(x, y);
            const std::size_t sample = (static_cast<std::size_t>(y) * side + x) * 4u;
            color[sample + 3u] = alpha;
            if (alpha > 0u)
                for (uint32 channel = 0; channel < 3u; ++channel)
                    color[sample + channel] = kDiscGray;
        }
    return ResolveFarCapture({color, {}, {}, side}, 0u, 0u, kImageSize, IdentityAxes());
}

// A square of texels 1 to 23 on both axes, its edges on texel edges, so no texel of it is thin.
bool InSquare(uint32 x, uint32 y)
{
    constexpr uint32 kFirstSample = 1u * kFarCaptureSupersample;
    constexpr uint32 kEndSample = 24u * kFarCaptureSupersample;
    return x >= kFirstSample && x < kEndSample && y >= kFirstSample && y < kEndSample;
}

// A trunk one sample wide, half a texel, under the square: column 12, texels 24 to 29. Each of its texels covers 0.5.
bool InTrunk(uint32 x, uint32 y)
{
    return x == 12u * kFarCaptureSupersample && y >= 24u * kFarCaptureSupersample && y < 30u * kFarCaptureSupersample;
}

uint8 SquareKept(uint32 x, uint32 y)
{
    return InSquare(x, y) ? uint8(255) : uint8(0);
}

uint8 SquareAndTrunkKept(uint32 x, uint32 y)
{
    return InSquare(x, y) || InTrunk(x, y) ? uint8(255) : uint8(0);
}

// The square with every other sample kept, as a canopy that covers half of each texel: coverage 0.5 everywhere in it.
uint8 SquareHalfKept(uint32 x, uint32 y)
{
    return InSquare(x, y) && (x + y) % 2u == 0u ? uint8(255) : uint8(0);
}

// The far quad's capture of a canopy denser than SquareHalfKept: alpha 140 of 255 on each sample of the square,
// 140 / 127.5 - 1 = 9.8 % more coverage.
uint8 SquareDenser(uint32 x, uint32 y)
{
    return InSquare(x, y) ? uint8(140) : uint8(0);
}

// The far quad's capture at alpha 128 of 255 on each sample of the square: expected coverage 128 / 255 per texel.
uint8 SquareAtHalfAlpha(uint32 x, uint32 y)
{
    return InSquare(x, y) ? uint8(128) : uint8(0);
}

// The far quad's capture one step under SquareAtHalfAlpha: expected coverage 127 / 255 per texel.
uint8 SquareUnderHalfAlpha(uint32 x, uint32 y)
{
    return InSquare(x, y) ? uint8(127) : uint8(0);
}

} // namespace

// A quad one step of 1/255 under or over half coverage, against a canopy of meshes at half coverage, in one color:
// the frame shows the same brightness, and the measure reads it.
TEST(FarMatchCheck, AQuadNearHalfCoverageReadsTheBrightnessOfAMeshAtHalfCoverage)
{
    const FarResolvedImage mesh = ResolveSamples(SquareHalfKept);
    for (const SampleAlpha quad : {SquareUnderHalfAlpha, SquareAtHalfAlpha})
        EXPECT_NEAR(ScoreFarMatch(mesh, ResolveSamples(quad)).LuminanceDifference(), 0.0f, 1.0e-5f);
}

// The same pair: the outline of the quad at 127 / 255 and at 128 / 255 is the outline of the meshes at 0.5.
TEST(FarMatchCheck, AQuadNearHalfCoverageHasTheOutlineOfAMeshAtHalfCoverage)
{
    const FarResolvedImage mesh = ResolveSamples(SquareHalfKept);
    for (const SampleAlpha quad : {SquareUnderHalfAlpha, SquareAtHalfAlpha})
    {
        const FarMatchScore score = ScoreFarMatch(mesh, ResolveSamples(quad));
        EXPECT_FLOAT_EQ(score.TolerantOverlap, 1.0f);
        EXPECT_FLOAT_EQ(score.Overlap, 1.0f);
    }
}

// A capture of meshes has the coverage steps of 2 x 2 samples. Its outline is the set of texels at 0.5 or more, as
// for a level of 0.5: a disc with a fringe at 0.25 and 0.75 counts the same texels.
TEST(FarMatchCheck, TheOutlineOfACaptureOfMeshesIsItsTexelsAtHalfCoverageOrMore)
{
    const FarResolvedImage disc = DiscCapture(1u, kDiscGray).Resolve();
    uint32 atHalfOrMore = 0, fringe = 0;
    for (const float coverage : disc.Coverage)
    {
        atHalfOrMore += coverage >= 0.5f ? 1u : 0u;
        fringe += coverage == 0.25f || coverage == 0.75f ? 1u : 0u;
    }
    ASSERT_GT(fringe, 0u) << "the disc has no fringe: the test shows nothing";
    const FarMatchScore score = ScoreFarMatch(disc, disc);
    EXPECT_EQ(score.ReferenceCovered, atHalfOrMore);
    EXPECT_EQ(score.CandidateCovered, atHalfOrMore);
}

// One texel of two samples of gray 200 at alpha 255 and two of gray 40 at alpha 64, beside one texel of the same two
// grays both at alpha 255: the first resolves to the mean weighted by alpha, the second (a capture of meshes) to the
// plain mean.
TEST(FarMatchCheck, ATexelOfTwoColorsResolvesTheMeanWeightedByAlpha)
{
    constexpr uint8 kLight = 200u;
    constexpr uint8 kDark = 40u;
    constexpr uint8 kQuarterAlpha = 64u;
    const uint32 side = kImageSize * kFarCaptureSupersample;
    Vector<uint8> color(side * side * 4u, uint8(0));
    // Texel (0, 0): light on sample row 0, dark at quarter alpha on sample row 1. Texel (1, 0): light, then dark.
    for (uint32 sx = 0; sx < 4u; ++sx)
        for (uint32 sy = 0; sy < 2u; ++sy)
        {
            const std::size_t sample = (static_cast<std::size_t>(sy) * side + sx) * 4u;
            const uint8 gray = sy == 0u ? kLight : kDark;
            for (uint32 channel = 0; channel < 3u; ++channel)
                color[sample + channel] = gray;
            color[sample + 3u] = sy == 0u || sx >= 2u ? uint8(255) : kQuarterAlpha;
        }
    const FarResolvedImage image = ResolveFarCapture({color, {}, {}, side}, 0u, 0u, kImageSize, IdentityAxes());
    const float light = ColorSRGB(kLight / 255.0f, 0.0f, 0.0f).ToLinear().r;
    const float dark = ColorSRGB(kDark / 255.0f, 0.0f, 0.0f).ToLinear().r;
    const float alpha = kQuarterAlpha / 255.0f;
    EXPECT_NEAR(image.LinearColor[0].x, (2.0f * light + 2.0f * alpha * dark) / (2.0f + 2.0f * alpha), 1.0e-6f);
    EXPECT_NEAR(image.Coverage[0], (2.0f + 2.0f * alpha) / 4.0f, 1.0e-6f);
    EXPECT_NEAR(image.LinearColor[1].x, (light + dark) / 2.0f, 1.0e-6f);
    EXPECT_FLOAT_EQ(image.Coverage[1], 1.0f);
}

// The far quad's capture writes its blended coverage as alpha: a texel's coverage is the mean alpha of its samples,
// the share of its pixels that the quad keeps, and its color is the color of its samples.
TEST(FarMatchCheck, ACandidateCaptureResolvesItsExpectedCoverage)
{
    const FarResolvedImage half = ResolveSamples(SquareAtHalfAlpha);
    const FarResolvedImage kept = ResolveSamples(SquareKept);
    const uint32 inside = 12u * kImageSize + 12u;
    EXPECT_NEAR(half.Coverage[inside], 128.0f / 255.0f, 1.0e-6f);
    EXPECT_FLOAT_EQ(kept.Coverage[inside], 1.0f);
    EXPECT_FLOAT_EQ(half.LinearColor[inside].x, kept.LinearColor[inside].x) << "the alpha weights the color";
    EXPECT_EQ(half.Coverage[0], 0.0f);
}

// A canopy drawn denser than its mesh keeps the same outline, so the outline measure passes it under every preset;
// the density measure sees the 9.8 %.
TEST(FarMatchCheck, ACandidateTenPercentDenserReadsItsDensity)
{
    const FarMatchScore score = ScoreFarMatch(ResolveSamples(SquareHalfKept), ResolveSamples(SquareDenser));
    EXPECT_FLOAT_EQ(score.TolerantOverlap, 1.0f) << "the outlines differ: the test shows nothing";
    EXPECT_GE(score.Density(), 0.09f);
    EXPECT_LE(score.Density(), 0.11f);
    const FarMatchScore same = ScoreFarMatch(ResolveSamples(SquareHalfKept), ResolveSamples(SquareHalfKept));
    EXPECT_FLOAT_EQ(same.Density(), 0.0f);
}

// A far form that drops a trunk half a texel wide keeps almost all of the outline, so it passes the Strict outline
// gate; the thin-parts measure sees that the trunk is gone. Only the trunk's texel beside the crown is kept, by the
// tolerance of one texel: 0.5 of 3.0.
TEST(FarMatchCheck, ACandidateThatDropsAHalfTexelTrunkFailsTheThinPartsGate)
{
    const FarResolvedImage reference = ResolveSamples(SquareAndTrunkKept);
    const FarMatchScore dropped = ScoreFarMatch(reference, ResolveSamples(SquareKept));
    EXPECT_GE(dropped.TolerantOverlap, 0.93f) << "the outline measure sees the trunk: the test shows nothing new";
    EXPECT_LE(dropped.ThinPartsKept, 0.20f);
    const FarMatchScore kept = ScoreFarMatch(reference, reference);
    EXPECT_GE(kept.ThinPartsKept, 0.99f);
    const FarMatchScore solid = ScoreFarMatch(ResolveSamples(SquareKept), ResolveSamples(SquareKept));
    EXPECT_FLOAT_EQ(solid.ThinPartsKept, 1.0f) << "a reference with no thin texel keeps all of none";
}

namespace
{

// A record of `sizes`, largest first, whose sizes pass the Default preset where `passes` is true. A size that
// fails does so on its outline.
FarMatchRecord RecordOf(float switchSizePx, const Vector<float>& sizes, const Vector<bool>& passes)
{
    FarMatchRecord record;
    record.SwitchSizePx = switchSizePx;
    for (std::size_t index = 0; index < sizes.size(); ++index)
    {
        FarMatchSizeRecord size;
        size.SizePx = sizes[index];
        size.TolerantOverlap = passes[index] ? 0.95f : 0.80f;
        size.Luminance = 0.01f;
        record.Sizes.push_back(size);
    }
    return record;
}

} // namespace

// The bench tree's anchor of 97.7 px (T = 1,874): eleven sizes from the Low tier's 138 px, two steps of 2^(1/4)
// above the anchor, down to the last size at or above the 24 px floor.
TEST(FarMatchCheck, TheLadderStartsAtTheLowTierBudgetAndStopsAtTheFloor)
{
    const float anchor = 97.7f;
    const Vector<float> ladder = FarMatchLadder(anchor, kFarMatchLadder);
    const float expected[] = {138.2f, 116.2f, 97.7f, 82.2f, 69.1f, 58.1f, 48.9f, 41.1f, 34.5f, 29.1f, 24.4f};
    ASSERT_EQ(ladder.size(), std::size(expected));
    for (std::size_t index = 0; index < ladder.size(); ++index)
        EXPECT_NEAR(ladder[index], expected[index], 0.1f) << "size " << index;
    EXPECT_EQ(ladder[2], anchor) << "the anchor is a size of the ladder";
    EXPECT_GE(ladder.back(), kFarMatchLadder.FloorPx);
    EXPECT_LT(ladder.back() * std::exp2(-0.25f), kFarMatchLadder.FloorPx) << "the next step is under the floor";
    EXPECT_TRUE(FarMatchLadder(10.0f, kFarMatchLadder).empty()) << "a ladder whose top is under the floor checks nothing";
    EXPECT_EQ(FarMatchDirections().size(), kFarMatchDirectionCount);
}

// A size that fails pulls the match under it, even when a smaller size passes again and a larger size passes.
TEST(FarMatchCheck, TheMatchSizeIsTheLargestSizeBelowWhichEverySizePasses)
{
    const Vector<float> sizes = {138.0f, 116.0f, 98.0f, 82.0f, 69.0f, 58.0f};
    const FarMatchThresholds thresholds = FarMatchThresholdsOf(FarMatchPreset::Default);

    const FarMatch every = EvaluateFarMatch(RecordOf(98.0f, sizes, {true, true, true, true, true, true}), thresholds);
    EXPECT_EQ(every.Result, FarMatch::Kind::Matched);
    EXPECT_EQ(every.SizePx, 98.0f) << "a match at the switch size changes nothing";

    const FarMatch aboveSwitch =
        EvaluateFarMatch(RecordOf(98.0f, sizes, {false, false, true, true, true, true}), thresholds);
    EXPECT_EQ(aboveSwitch.Result, FarMatch::Kind::Matched) << "a fail above the switch size never limits it";

    const FarMatch limited = EvaluateFarMatch(RecordOf(98.0f, sizes, {true, false, true, false, true, true}), thresholds);
    EXPECT_EQ(limited.Result, FarMatch::Kind::Limited);
    EXPECT_EQ(limited.SizePx, 69.0f) << "the fail at 82 px limits it, though 98 px and 138 px pass";
    EXPECT_EQ(limited.FailedSize, 3u);
}

// A switch size above the reference view's height is not in the ladder: a far form that passes every checked size
// is used below the largest checked size, never at its switch size.
TEST(FarMatchCheck, ASwitchSizeAboveTheLadderIsNeverReadAsAMatch)
{
    const float switchSizePx = 900.0f;
    const Vector<float> ladder = FarMatchLadder(switchSizePx, kFarMatchLadder);
    ASSERT_FALSE(ladder.empty());
    ASSERT_LT(ladder.front(), switchSizePx) << "the ladder holds the switch size: the test shows nothing";
    const FarMatch match = EvaluateFarMatch(RecordOf(switchSizePx, ladder, Vector<bool>(ladder.size(), true)),
                                            FarMatchThresholdsOf(FarMatchPreset::Default));
    EXPECT_EQ(match.Result, FarMatch::Kind::AboveLadder);
    EXPECT_EQ(match.SizePx, ladder.front());
}

// A switch size inside the ladder whose larger steps are above the reference view's height is checked: a far form
// that passes every checked size matches at its switch size.
TEST(FarMatchCheck, ASwitchSizeInsideTheLadderMatchesThoughItsTopIsCut)
{
    const float switchSizePx = 500.0f;
    const Vector<float> ladder = FarMatchLadder(switchSizePx, kFarMatchLadder);
    ASSERT_FALSE(ladder.empty());
    ASSERT_EQ(ladder.front(), switchSizePx * std::exp2(0.25f)) << "the ladder's top step is not cut";
    const FarMatch match = EvaluateFarMatch(RecordOf(switchSizePx, ladder, Vector<bool>(ladder.size(), true)),
                                            FarMatchThresholdsOf(FarMatchPreset::Default));
    EXPECT_EQ(match.Result, FarMatch::Kind::Matched);
    EXPECT_EQ(match.SizePx, switchSizePx);
}

TEST(FarMatchCheck, AFarFormThatFailsAtTheFloorMatchesAtNoSize)
{
    const Vector<float> sizes = {138.0f, 116.0f, 98.0f, 82.0f};
    const FarMatch match = EvaluateFarMatch(RecordOf(98.0f, sizes, {true, true, true, false}),
                                            FarMatchThresholdsOf(FarMatchPreset::Default));
    EXPECT_EQ(match.Result, FarMatch::Kind::NoSize);
    EXPECT_EQ(match.SizePx, 0.0f);
    EXPECT_EQ(match.FailedSize, 3u);
}

namespace
{

// A score of two images that each cover `covered` texels, with outline overlaps `tolerant` and `plain` and a
// candidate `luminance` brighter than the reference (a share; negative is darker).
FarMatchScore ScoreOf(uint32 covered, float tolerant, float plain, float luminance)
{
    FarMatchScore score;
    score.TolerantOverlap = tolerant;
    score.Overlap = plain;
    score.ReferenceLuminance = 0.2f;
    score.CandidateLuminance = 0.2f * (1.0f + luminance);
    score.ReferenceCovered = covered;
    score.CandidateCovered = covered;
    return score;
}

} // namespace

// The fold keeps, per measure, the worst scored direction: the lowest overlaps and the luminance difference of the
// largest magnitude, whatever its sign. A direction that covers too few texels in both images is counted and moves
// nothing.
TEST(FarMatchCheck, TheFoldKeepsTheWorstScoredDirectionOfEachMeasure)
{
    constexpr uint32 kCovered = 100u;
    FarMatchSizeRecord size;
    EXPECT_TRUE(FoldFarMatchScore(size, ScoreOf(kCovered, 0.97f, 0.91f, -0.02f), 3u));
    EXPECT_TRUE(FoldFarMatchScore(size, ScoreOf(kCovered, 0.93f, 0.95f, 0.05f), 7u));
    EXPECT_FALSE(FoldFarMatchScore(size, ScoreOf(kFarMatchScoredTexels - 1u, 0.10f, 0.10f, 0.50f), 9u));

    EXPECT_EQ(size.Unscored, 1u);
    EXPECT_NEAR(size.Luminance, 0.05f, 1.0e-5f);
    EXPECT_EQ(size.LuminanceDirection, 7u);
    EXPECT_FLOAT_EQ(size.TolerantOverlap, 0.93f);
    EXPECT_EQ(size.TolerantOverlapDirection, 7u);
    EXPECT_FLOAT_EQ(size.Overlap, 0.91f);
    EXPECT_EQ(size.OverlapDirection, 3u);
}

// The fold keeps the density of the largest magnitude, sparser or denser, and the lowest thin-parts share, each with
// its direction. An unscored direction moves neither. A later direction 8 % denser outweighs one 6 % sparser.
TEST(FarMatchCheck, TheFoldKeepsTheLargestDensityAndTheLowestThinShare)
{
    constexpr uint32 kCovered = 100u;
    FarMatchScore sparser = ScoreOf(kCovered, 1.0f, 1.0f, 0.0f);
    sparser.ReferenceCoverage = 100.0f;
    sparser.CandidateCoverage = 94.0f;
    sparser.ThinPartsKept = 0.9f;
    FarMatchScore denser = ScoreOf(kCovered, 1.0f, 1.0f, 0.0f);
    denser.ReferenceCoverage = 100.0f;
    denser.CandidateCoverage = 104.0f;
    denser.ThinPartsKept = 0.7f;
    FarMatchScore unscored = ScoreOf(kFarMatchScoredTexels - 1u, 1.0f, 1.0f, 0.0f);
    unscored.ReferenceCoverage = 10.0f;
    unscored.CandidateCoverage = 1.0f;
    unscored.ThinPartsKept = 0.0f;

    FarMatchSizeRecord size;
    EXPECT_TRUE(FoldFarMatchScore(size, sparser, 2u));
    EXPECT_TRUE(FoldFarMatchScore(size, denser, 5u));
    EXPECT_FALSE(FoldFarMatchScore(size, unscored, 6u));

    EXPECT_NEAR(size.Density, -0.06f, 1.0e-5f);
    EXPECT_EQ(size.DensityDirection, 2u);
    EXPECT_FLOAT_EQ(size.ThinPartsKept, 0.7f);
    EXPECT_EQ(size.ThinPartsKeptDirection, 5u);

    FarMatchScore muchDenser = ScoreOf(kCovered, 1.0f, 1.0f, 0.0f);
    muchDenser.ReferenceCoverage = 100.0f;
    muchDenser.CandidateCoverage = 108.0f;
    muchDenser.ThinPartsKept = 0.8f;
    EXPECT_TRUE(FoldFarMatchScore(size, muchDenser, 7u));
    EXPECT_NEAR(size.Density, 0.08f, 1.0e-5f);
    EXPECT_EQ(size.DensityDirection, 7u);
    EXPECT_EQ(size.ThinPartsKeptDirection, 5u);
}

// A check adds the scores of its passes in the order that their scoring jobs end. Two directions with the same scores
// tie on every measure: the record keeps the lower direction in either order, so two bakes write the same record.
TEST(FarMatchCheck, TheFoldKeepsTheLowerOfTwoTiedDirectionsInEitherOrder)
{
    constexpr uint32 kCovered = 100u;
    constexpr uint32 kLower = 2u;
    constexpr uint32 kHigher = 67u;
    FarMatchScore tied = ScoreOf(kCovered, 0.9f, 0.8f, 0.05f);
    tied.ReferenceCoverage = 100.0f;
    tied.CandidateCoverage = 94.0f;
    tied.ThinPartsKept = 0.7f;

    FarMatchSizeRecord lowerFirst;
    EXPECT_TRUE(FoldFarMatchScore(lowerFirst, tied, kLower));
    EXPECT_TRUE(FoldFarMatchScore(lowerFirst, tied, kHigher));
    FarMatchSizeRecord higherFirst;
    EXPECT_TRUE(FoldFarMatchScore(higherFirst, tied, kHigher));
    EXPECT_TRUE(FoldFarMatchScore(higherFirst, tied, kLower));

    EXPECT_EQ(lowerFirst, higherFirst) << "the record depends on the order of the folds";
    EXPECT_EQ(higherFirst.TolerantOverlapDirection, kLower);
    EXPECT_EQ(higherFirst.OverlapDirection, kLower);
    EXPECT_EQ(higherFirst.LuminanceDirection, kLower);
    EXPECT_EQ(higherFirst.DensityDirection, kLower);
    EXPECT_EQ(higherFirst.ThinPartsKeptDirection, kLower);
}

// M4 keeps the response of the largest magnitude. Two directions whose responses have the same magnitude and opposite
// signs tie: the lower direction and its sign stay in either order.
TEST(FarMatchCheck, TheNormalResponseFoldKeepsTheLowerOfTwoTiedDirectionsInEitherOrder)
{
    constexpr float kResponse = 0.04f;
    constexpr uint32 kLower = 5u;
    constexpr uint32 kHigher = 40u;
    FarMatchRecord lowerFirst;
    FoldFarMatchNormalResponse(lowerFirst, 0.01f, 1u);
    FoldFarMatchNormalResponse(lowerFirst, -kResponse, kLower);
    FoldFarMatchNormalResponse(lowerFirst, kResponse, kHigher);
    FarMatchRecord higherFirst;
    FoldFarMatchNormalResponse(higherFirst, kResponse, kHigher);
    FoldFarMatchNormalResponse(higherFirst, -kResponse, kLower);
    FoldFarMatchNormalResponse(higherFirst, 0.01f, 1u);

    EXPECT_EQ(lowerFirst.NormalResponse, -kResponse);
    EXPECT_EQ(lowerFirst.NormalResponseDirection, kLower);
    EXPECT_EQ(higherFirst.NormalResponse, -kResponse);
    EXPECT_EQ(higherFirst.NormalResponseDirection, kLower);
}

// One record, three presets: each looser preset reads a match size at least as large, with no bake.
TEST(FarMatchCheck, LooserThresholdsReadALargerMatchSizeFromOneRecord)
{
    FarMatchRecord record = RecordOf(98.0f, {138.0f, 116.0f, 98.0f, 82.0f, 69.0f}, {true, true, true, true, true});
    record.Sizes[2].TolerantOverlap = 0.88f; // fails Default and Strict, passes Loose
    record.Sizes[4].Luminance = -0.025f;     // fails Strict only
    const FarMatch strict = EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Strict));
    const FarMatch standard = EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Default));
    const FarMatch loose = EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Loose));
    EXPECT_EQ(strict.Result, FarMatch::Kind::NoSize);
    EXPECT_EQ(standard.Result, FarMatch::Kind::Limited);
    EXPECT_EQ(standard.SizePx, 82.0f);
    EXPECT_EQ(loose.Result, FarMatch::Kind::Matched);
    EXPECT_EQ(loose.SizePx, 98.0f);
}

// M4 is read at the anchor only. A normal response 0.12 apart, darker or brighter, fails the anchor under Default
// (0.10) and Strict (0.06): the far form is used below the next size. Loose (0.15) passes it.
TEST(FarMatchCheck, AnM4DifferenceAboveTheGateLimitsTheMatchBelowTheSwitchSize)
{
    for (const float response : {0.12f, -0.12f})
    {
        FarMatchRecord record = RecordOf(98.0f, {138.0f, 116.0f, 98.0f, 82.0f, 69.0f}, {true, true, true, true, true});
        record.NormalResponse = response;
        for (const FarMatchPreset preset : {FarMatchPreset::Strict, FarMatchPreset::Default})
        {
            const FarMatch match = EvaluateFarMatch(record, FarMatchThresholdsOf(preset));
            EXPECT_EQ(match.Result, FarMatch::Kind::Limited) << DisplayName(preset) << " at M4 " << response;
            EXPECT_EQ(match.SizePx, 82.0f) << DisplayName(preset);
            EXPECT_EQ(match.FailedSize, 2u) << DisplayName(preset);
        }
        const FarMatch loose = EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Loose));
        EXPECT_EQ(loose.Result, FarMatch::Kind::Matched) << "M4 " << response;
        EXPECT_EQ(loose.SizePx, 98.0f);
    }
}

namespace
{

// The square of SquareKept as the far quad captures it at one alpha on every sample: `kAlphaOfSquare` of 255.
template <uint8 kAlphaOfSquare>
uint8 SquareAtAlpha(uint32 x, uint32 y)
{
    return InSquare(x, y) ? kAlphaOfSquare : uint8(0);
}

// SquareAndTrunkKept with the trunk at 204 of 255, 80 % of the mesh's coverage.
uint8 SquareAndTrunkAtFourFifths(uint32 x, uint32 y)
{
    if (InSquare(x, y))
        return 255u;
    return InTrunk(x, y) ? uint8(204) : uint8(0);
}

// The presets under which a far form whose one checked size, its switch size, scores `score` matches there.
Vector<FarMatchPreset> PresetsThatPass(const FarMatchScore& score)
{
    FarMatchRecord record;
    record.SwitchSizePx = 98.0f;
    FarMatchSizeRecord size;
    size.SizePx = 98.0f;
    EXPECT_TRUE(FoldFarMatchScore(size, score, 0u));
    record.Sizes.push_back(size);
    Vector<FarMatchPreset> passing;
    for (const FarMatchPreset preset : kFarMatchPresets)
        if (EvaluateFarMatch(record, FarMatchThresholdsOf(preset)).Result == FarMatch::Kind::Matched)
            passing.push_back(preset);
    return passing;
}

} // namespace

// The density measure on known inputs: a perfect copy reads 0, a quad one alpha step under the mesh -1/255, and a
// canopy thinned to 245, 240 and 230 of 255 reads -3.9 %, -5.9 % and -9.8 %. The density refuses no far form: every
// preset matches each of them.
TEST(FarMatchCheck, TheDensityMeasureReadsKnownInputsAndRefusesNoFarForm)
{
    const FarResolvedImage mesh = ResolveSamples(SquareKept);
    const Vector<FarMatchPreset> all(kFarMatchPresets.begin(), kFarMatchPresets.end());
    EXPECT_FLOAT_EQ(ScoreFarMatch(mesh, mesh).Density(), 0.0f);
    EXPECT_EQ(PresetsThatPass(ScoreFarMatch(mesh, mesh)), all);
    const std::pair<SampleAlpha, uint8> thinned[] = {
        {SquareAtAlpha<254>, 254u}, {SquareAtAlpha<245>, 245u}, {SquareAtAlpha<240>, 240u}, {SquareAtAlpha<230>, 230u}};
    for (const auto& [alphaAt, alpha] : thinned)
    {
        const FarMatchScore score = ScoreFarMatch(mesh, ResolveSamples(alphaAt));
        EXPECT_NEAR(score.Density(), alpha / 255.0f - 1.0f, 1.0e-5f) << "alpha " << int(alpha);
        EXPECT_EQ(PresetsThatPass(score), all) << "alpha " << int(alpha);
    }
}

// The thin-parts limits from known inputs. A perfect copy passes every preset; a trunk half a texel wide kept at 80 % of
// its coverage (0.83 of the thin coverage) fails only Strict; the same trunk dropped (0.17) fails every preset.
TEST(FarMatchCheck, TheThinPartsLimitsFromKnownInputs)
{
    const FarResolvedImage mesh = ResolveSamples(SquareAndTrunkKept);
    const Vector<FarMatchPreset> all(kFarMatchPresets.begin(), kFarMatchPresets.end());
    EXPECT_EQ(PresetsThatPass(ScoreFarMatch(mesh, mesh)), all);
    EXPECT_EQ(PresetsThatPass(ScoreFarMatch(mesh, ResolveSamples(SquareAndTrunkAtFourFifths))),
              (Vector<FarMatchPreset>{FarMatchPreset::Default, FarMatchPreset::Loose}));
    EXPECT_TRUE(PresetsThatPass(ScoreFarMatch(mesh, ResolveSamples(SquareKept))).empty());
}

// A record whose density, denser or sparser, is far apart at every size matches at its switch size under every
// preset: the density is recorded and gates nothing.
TEST(FarMatchCheck, ARecordedDensityRefusesNoFarForm)
{
    for (const float density : {0.2f, -0.2f})
    {
        FarMatchRecord record = RecordOf(98.0f, {138.0f, 116.0f, 98.0f, 82.0f, 69.0f}, {true, true, true, true, true});
        for (FarMatchSizeRecord& size : record.Sizes)
            size.Density = density;
        for (const FarMatchPreset preset : kFarMatchPresets)
            EXPECT_EQ(EvaluateFarMatch(record, FarMatchThresholdsOf(preset)).Result, FarMatch::Kind::Matched)
                << DisplayName(preset) << " at density " << density;
    }
}

// A size that keeps less of the thin parts than a preset's limit fails it: under Default (75 %) a far form that keeps
// 70 % at 82 px is used below 69 px; under Loose (60 %) it matches at its switch size.
TEST(FarMatchCheck, AThinPartsShareUnderTheLimitLimitsTheMatch)
{
    FarMatchRecord record = RecordOf(98.0f, {138.0f, 116.0f, 98.0f, 82.0f, 69.0f}, {true, true, true, true, true});
    record.Sizes[3].ThinPartsKept = 0.70f;
    const FarMatch standard = EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Default));
    EXPECT_EQ(standard.Result, FarMatch::Kind::Limited);
    EXPECT_EQ(standard.SizePx, 69.0f);
    EXPECT_EQ(EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Loose)).Result, FarMatch::Kind::Matched);
}

namespace
{

// A twig one sample tall, half a texel, five texels below the square: texel row 29, columns 2 to 13. Each of its texels
// covers 0.5, and the square moved two texels down stays out of the twig's 3 x 3 neighborhood.
bool InTwig(uint32 x, uint32 y)
{
    return y == 29u * kFarCaptureSupersample && x >= 2u * kFarCaptureSupersample && x < 14u * kFarCaptureSupersample;
}

uint8 SquareAndTwigKept(uint32 x, uint32 y)
{
    return InSquare(x, y) || InTwig(x, y) ? uint8(255) : uint8(0);
}

// SquareAndTwigKept moved down by `kTexels` texels.
template <uint32 kTexels>
uint8 SquareAndTwigMovedDown(uint32 x, uint32 y)
{
    constexpr uint32 kSamples = kTexels * kFarCaptureSupersample;
    return y >= kSamples ? SquareAndTwigKept(x, y - kSamples) : uint8(0);
}

} // namespace

// The tolerance of one texel holds across rows as well as along them: a quad moved one texel down has the outline and
// keeps the thin twig of its mesh; moved two texels down it has neither.
TEST(FarMatchCheck, AMoveOfOneTexelDownIsForgivenAndOfTwoIsNot)
{
    const FarResolvedImage mesh = ResolveSamples(SquareAndTwigKept);
    const FarMatchScore oneDown = ScoreFarMatch(mesh, ResolveSamples(SquareAndTwigMovedDown<1>));
    EXPECT_FLOAT_EQ(oneDown.TolerantOverlap, 1.0f);
    EXPECT_FLOAT_EQ(oneDown.ThinPartsKept, 1.0f);
    const FarMatchScore twoDown = ScoreFarMatch(mesh, ResolveSamples(SquareAndTwigMovedDown<2>));
    EXPECT_LT(twoDown.TolerantOverlap, 1.0f);
    EXPECT_LT(twoDown.ThinPartsKept, 1.0f);
}

namespace
{

// The diffuse function may differ from the Monte Carlo mean of max(0, n . l) by this share of full light, at every
// light direction, for each distribution below. Set before the first run: the function's error on these families in
// a prototype (at most 0.026), the Monte Carlo noise of kDiffuseSamples (about 0.002), and margin.
constexpr float kDiffuseBound = 0.035f;
constexpr uint32 kDiffuseSamples = 200000u;
// Light directions every 5 degrees from the mean's axis (+Z) to its opposite, in the XZ and the YZ plane.
constexpr int kDiffuseStepDegrees = 5;

// A uniform value in [0, 1) from `random`.
float DiffuseUnit(std::mt19937& random)
{
    return static_cast<float>(static_cast<double>(random()) / (static_cast<double>(std::mt19937::max()) + 1.0));
}

// A unit normal at polar angle acos(cosTheta) from +Z and a uniform azimuth.
Vector3 AboutZ(float cosTheta, float azimuth)
{
    const float sinTheta = std::sqrt(std::max(0.0f, 1.0f - cosTheta * cosTheta));
    return Vector3(sinTheta * std::cos(azimuth), sinTheta * std::sin(azimuth), cosTheta);
}

// A von Mises-Fisher normal of concentration `kappa` about +Z.
Vector3 VonMisesFisher(std::mt19937& random, float kappa)
{
    const float u = DiffuseUnit(random);
    const float cosTheta = 1.0f + std::log(u + (1.0f - u) * std::exp(-2.0f * kappa)) / kappa;
    return AboutZ(std::clamp(cosTheta, -1.0f, 1.0f), DiffuseUnit(random) * 2.0f * Mathematics::Pi);
}

// A normal uniform over the cap of directions within acos(lowestCosine) of +Z: 0 is the hemisphere.
Vector3 UniformCap(std::mt19937& random, float lowestCosine)
{
    const float cosTheta = 1.0f - DiffuseUnit(random) * (1.0f - lowestCosine);
    return AboutZ(cosTheta, DiffuseUnit(random) * 2.0f * Mathematics::Pi);
}

// The largest difference, over the light directions, between FarNormalDistributionDiffuse of the normals' mean and
// the Monte Carlo mean of max(0, n . l) over `normals`. `meanLength` gets the length of the normals' mean.
float WorstDiffuseError(const Vector<Vector3>& normals, float& meanLength)
{
    Vector3 mean;
    for (const Vector3& normal : normals)
        mean = mean + normal;
    mean = mean * (1.0f / static_cast<float>(normals.size()));
    meanLength = mean.Length();
    float worst = 0.0f;
    for (int degrees = 0; degrees <= 180; degrees += kDiffuseStepDegrees)
        for (const bool yz : {false, true})
        {
            const float angle = static_cast<float>(degrees) * Mathematics::Pi / 180.0f;
            const Vector3 light = yz ? Vector3(0.0f, std::sin(angle), std::cos(angle))
                                     : Vector3(std::sin(angle), 0.0f, std::cos(angle));
            double clamped = 0.0;
            for (const Vector3& normal : normals)
                clamped += std::max(0.0f, Vector3::Dot(normal, light));
            const float expected = static_cast<float>(clamped / static_cast<double>(normals.size()));
            const float measured = FarNormalDistributionDiffuse(meanLength, Vector3::Dot(mean, light));
            worst = std::max(worst, std::fabs(measured - expected));
        }
    return worst;
}

} // namespace

// The diffuse function of a pixel whose normals spread, shared by the far form's shader and the match check, against a
// Monte Carlo mean of max(0, n . l) over three distributions of normals: von Mises-Fisher of concentration 8, the
// uniform hemisphere, and the uniform cap of 60 degrees. A point gives the clamped cosine exactly.
TEST(FarNormalDistributionDiffuse, MatchesTheMeanClampedCosineOfThreeDistributionsOfNormals)
{
    constexpr uint32 kSeed = 2026u;
    std::mt19937 random(kSeed);
    struct Distribution
    {
        const char* Name;
        Vector<Vector3> Normals;
    };
    Distribution distributions[3] = {{"VonMisesFisher8", {}}, {"Hemisphere", {}}, {"Cap60", {}}};
    for (uint32 sample = 0; sample < kDiffuseSamples; ++sample)
    {
        distributions[0].Normals.push_back(VonMisesFisher(random, 8.0f));
        distributions[1].Normals.push_back(UniformCap(random, 0.0f));
        distributions[2].Normals.push_back(UniformCap(random, 0.5f));
    }
    for (const Distribution& distribution : distributions)
    {
        float meanLength = 0.0f;
        const float worst = WorstDiffuseError(distribution.Normals, meanLength);
        RecordProperty(std::string("WorstError") + distribution.Name,
                       std::format("{:.4f} at a mean length of {:.3f}", worst, meanLength));
        EXPECT_LE(worst, kDiffuseBound) << distribution.Name;
    }
    for (const float cosine : {-0.7f, -0.1f, 0.0f, 0.3f, 1.0f})
        EXPECT_NEAR(FarNormalDistributionDiffuse(1.0f, cosine), std::max(0.0f, cosine), 1.0e-6f) << cosine;
}

namespace
{

// A capture of kImageSize x kImageSize texels at 2 x 2 samples, every sample covered, whose sample (x, y) holds the
// normal `normalOf(x)`: the normal-depth target holds it as it is, unit or not.
FarResolvedImage ResolveNormals(Vector3 (*normalOf)(uint32 x), bool normalDistribution)
{
    const uint32 side = kImageSize * kFarCaptureSupersample;
    Vector<uint8> color(side * side * 4u, uint8(255));
    Vector<uint8> normalDepth(side * side * 8u, uint8(0));
    Vector<uint8> surface(side * side * 4u, uint8(255));
    for (uint32 y = 0; y < side; ++y)
        for (uint32 x = 0; x < side; ++x)
        {
            const Vector3 normal = normalOf(x);
            const uint16_t halves[4] = {Mathematics::FloatToHalf(normal.x), Mathematics::FloatToHalf(normal.y),
                                        Mathematics::FloatToHalf(normal.z), Mathematics::FloatToHalf(0.5f)};
            std::memcpy(&normalDepth[(static_cast<std::size_t>(y) * side + x) * 8u], halves, sizeof(halves));
        }
    return ResolveFarCapture({color, normalDepth, surface, side, normalDistribution}, 0u, 0u, kImageSize,
                             IdentityAxes());
}

// Mesh samples: unit normals that lean right and left of +Y in turn, so their mean is +Y at length 0.6.
Vector3 LeaningNormal(uint32 x)
{
    return Vector3(x % 2u == 0u ? 0.8f : -0.8f, 0.6f, 0.0f);
}

// Far quad samples: the unnormalized mean normal of those leaning normals, +Y at length 0.6.
Vector3 SpreadMeanNormal(uint32)
{
    return Vector3(0.0f, 0.6f, 0.0f);
}

} // namespace

// The lighting measure (M4) reads the diffuse light share: for a capture of meshes, the mean of the clamped cosines of
// the samples' normals (a light from the side gives 0.4, not the 0 of their mean normal); for the far quad's capture,
// the shared diffuse function of each sample's unnormalized mean normal, whose length is the normals' spread.
TEST(FarMatchCheck, TheLightingMeasureReadsTheMeshsSamplesAndTheFarQuadsNormalSpread)
{
    const FarResolvedImage mesh = ResolveNormals(LeaningNormal, false);
    const FarResolvedImage farQuad = ResolveNormals(SpreadMeanNormal, true);
    constexpr float kHalfTolerance = 1.0e-3f;
    for (uint32 texel = 0; texel < kImageSize * kImageSize; ++texel)
    {
        EXPECT_NEAR(mesh.DiffuseShare[texel].Above, 0.6f, kHalfTolerance) << "texel " << texel;
        EXPECT_NEAR(mesh.DiffuseShare[texel].Side, 0.4f, kHalfTolerance) << "texel " << texel;
        EXPECT_NEAR(mesh.DiffuseShare[texel].Below, 0.0f, kHalfTolerance) << "texel " << texel;
        EXPECT_NEAR(farQuad.DiffuseShare[texel].Above, FarNormalDistributionDiffuse(0.6f, 0.6f), kHalfTolerance)
            << "texel " << texel;
        EXPECT_NEAR(farQuad.DiffuseShare[texel].Side, FarNormalDistributionDiffuse(0.6f, 0.0f), kHalfTolerance)
            << "texel " << texel;
        EXPECT_NEAR(farQuad.DiffuseShare[texel].Below, FarNormalDistributionDiffuse(0.6f, -0.6f), kHalfTolerance)
            << "texel " << texel;
    }
    const FarMatchScore score = ScoreFarMatch(mesh, farQuad);
    EXPECT_NEAR(score.ReferenceResponse.Side, 0.4f, kHalfTolerance);
    EXPECT_NEAR(score.CandidateResponse.Side, FarNormalDistributionDiffuse(0.6f, 0.0f), kHalfTolerance);
}

namespace
{

// Mesh samples whose unit normals lean right and left of the view axis, toward the eye (-Z of the capture).
Vector3 TowardEyeNormal(uint32 x)
{
    return Vector3(x % 2u == 0u ? 0.8f : -0.8f, 0.0f, -0.6f);
}

// The same normals turned away from the eye: the light from above, the side and below meets them as it meets the
// mesh's, and the light from the eye does not.
Vector3 AwayFromEyeNormal(uint32 x)
{
    return Vector3(x % 2u == 0u ? 0.8f : -0.8f, 0.0f, 0.6f);
}

} // namespace

// M4 reads a fourth light, from the image's eye along its view axis. A far form whose normals face away from the eye
// gets the mesh's diffuse share from above, the side and below, so three lights see no difference; the light from the
// eye sees 0.6 of full light, over every preset's limit.
TEST(FarMatchCheck, TheLightingMeasureSeesALightFromTheEye)
{
    const FarMatchScore score =
        ScoreFarMatch(ResolveNormals(TowardEyeNormal, false), ResolveNormals(AwayFromEyeNormal, false));
    constexpr float kHalfTolerance = 1.0e-3f;
    EXPECT_NEAR(score.CandidateResponse.Above - score.ReferenceResponse.Above, 0.0f, kHalfTolerance);
    EXPECT_NEAR(score.CandidateResponse.Side - score.ReferenceResponse.Side, 0.0f, kHalfTolerance);
    EXPECT_NEAR(score.CandidateResponse.Below - score.ReferenceResponse.Below, 0.0f, kHalfTolerance);
    EXPECT_NEAR(score.NormalResponseDifference(), -0.6f, kHalfTolerance);
    for (const FarMatchPreset preset : kFarMatchPresets)
        EXPECT_GT(std::fabs(score.NormalResponseDifference()), FarMatchThresholdsOf(preset).NormalResponse)
            << DisplayName(preset);
}
