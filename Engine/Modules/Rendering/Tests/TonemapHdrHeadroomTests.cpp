// HDR highlight-extension contract for tonemap.frag, measured on the real GPU path.
//
// THE REGRESSION THIS FILE EXISTS FOR
// -----------------------------------
// A tone mapper does two jobs: it compresses brightness AND it renders colour
// (desaturates highlights, holds hue, compresses out-of-gamut). Under HDR output
// the pass must extend the SELECTED operator's own display-referred result into
// the panel's headroom. It must never crossfade OUT of the operator toward a
// generic scene-derived roll, because that keeps the brightness compression and
// discards the colour rendering exactly where saturated sources live — and it
// makes every SDR-fit operator produce byte-identical pixels above the crossfade
// threshold, so the operator choice stops meaning anything.
//
// `OperatorsRemainDistinctAboveHeadroomThreshold` is that gate. It is the first
// test in the file because it is the reason the file exists.
//
// WHY A GPU TEST AND NOT A CPU MODEL
// ----------------------------------
// The claims are about what tonemap.frag computes, so the instrument is the
// compiled SPIR-V running through MaterialBuilder's pipeline, driven by the same
// push constants the render passes write. A CPU reimplementation would be a model
// of the shader and could agree with a broken shader. The render target is
// R32G32B32A32_FLOAT so values above paper white survive readback exactly; an
// 8-bit or FP16 target cannot represent what is being asserted.
//
// INSTRUMENT VERIFICATION (this suite is built to be able to fail)
// ---------------------------------------------------------------
//  * The push-constant writer is BY NAME off SPIR-V reflection and ASSERTs that
//    every name it needs was found. A renamed field fails loudly instead of
//    silently writing zeros into a field the shader then reads as "SDR".
//  * `HdrHeadroomIsActuallyAvailable` runs first and asserts the fixture's own
//    headroom premise, so a paper-white/max-nits plumbing change cannot make the
//    rest of the suite vacuously green.
//  * Every distinctness assertion carries a margin far above FP32 noise and is
//    stated pairwise with the operator names in the failure message.
//
// MUTATION TABLE — MEASURED, not predicted. Each mutation was applied to
// tonemap.frag, the .spv and the test exe deleted and confirmed absent, the
// shader recompiled, the .spv hash checked to differ from baseline (so a
// mutation that never reached the GPU could not masquerade as a weak test), and
// the suite re-run. Columns are the tests below, in file order:
//
//   0 HdrHeadroomIsActuallyAvailable        4 OperatorCeilingsMapOntoTheDisplay
//   1 OperatorsRemainDistinct...            5 DiffuseWhiteStaysAtOrBelowPaperWhite
//   2 SaturatedHighlightKeepsOperator...    6 HighlightsAboveKneeAreExtended
//   3 NeutralGainsHdrHeadroom               7 UnchangedPathsStayUnchanged
//
//   M1  restore the old scene-derived crossfade      RED: 1, 2, 4
//   M2  feed the extension `sceneLinear`             RED: 1, 2, 4, 5, 7
//   M3  route Neutral back to `return sdrTonemapped` RED: 1, 3, 4
//   M4  clamp the extended result to 1.0             RED: 1, 2, 3, 4
//   M5  knee 0.75 -> 0.70                            RED: 4, 5
//   M6  knee 0.75 -> 0.95                            RED: 1, 3, 4, 6
//   M7  drop the outEncoding guard (extend SDR too)  RED: 0, 3, 4, 6, 7
//
// Every test in the file goes RED under at least one mutation, including the
// instrument-premise test (M7 breaks it by extending Photographic's SDR
// output). M1 does NOT turn 3 red, because the historical defect was two
// separate faults — the crossfade AND Neutral's hard clamp — and M3 is the
// second one.
//
// M2 to M7 were measured on the three looks: each mutant applied to
// tonemap.frag, the .spv deleted, rebuilt (its hash differing from the
// baseline's) and the suite re-run, and each matched its row above. M1's row was
// measured on the eight-operator shader the looks replaced; the crossfade it
// restores is not reproduced on the looks. Filmic (ACES 2) is excluded from
// tests 2 and 7(b) by recorded decision (at those tests) and has its own
// contract test (8, outside the table).
//
// Numbers in the failure messages are shader units where 1.0 == paper white.
// At the fixture's 203-nit paper white / 1000-nit panel, outputMax == 4.9261.

#include "Source/Passes/TonemapAces2Tables.h"
#include "TonemapShaderRig.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::TonemapShaderRigTesting;

namespace
{

class TonemapHdrHeadroom : public TonemapRigTest
{
protected:
    static Rgb Hdr(const Rgb& scene, Mode mode)
    {
        TonemapParams p{};
        p.Look = mode;
        p.OutEncoding = kEncodingHdrLinear;
        return Rig().Run(scene, p);
    }

    static Rgb Sdr(const Rgb& scene, Mode mode)
    {
        TonemapParams p{};
        p.Look = mode;
        p.OutEncoding = kEncodingSdrLinear;
        return Rig().Run(scene, p);
    }
};

// The looks: every arm that renders colour. The no-look arm is excluded by
// design: it performs no colour rendering, so it keeps the scene-derived
// shoulder. Neutral was the opposite failure of the removed crossfade (hard
// clamp at paper white) and now extends like Photographic.
constexpr Mode kColourRenderingModes[] = {Mode::Neutral, Mode::Filmic, Mode::Photographic};

// --- 0. Instrument premise -------------------------------------------------
//
// Everything below is a claim about behaviour ABOVE paper white. If the fixture
// has no headroom, every one of those claims is vacuous. Assert the premise
// before trusting any reading taken with it.
TEST_F(TonemapHdrHeadroom, HdrHeadroomIsActuallyAvailable)
{
    ASSERT_GT(kOutputMax, 2.0f) << "fixture headroom too small to distinguish the shaders";

    // No look under HDR is the pass's own report of the headroom: it rolls the raw
    // scene value to at most outputMax. Its shoulder only APPROACHES outputMax, so
    // the probe has to be far above it.
    const Rgb veryBright = Hdr({4096.0f, 4096.0f, 4096.0f}, Mode::NoLook);
    EXPECT_NEAR(veryBright.Peak(), kOutputMax, 0.05f)
        << "NoLook/HDR should saturate at outputMax " << kOutputMax << ", got " << Fmt(veryBright)
        << " — the push constants are not reaching the shader, or paper-white plumbing changed";

    // And the SDR path must NOT have headroom, or the HDR assertions prove nothing.
    // Photographic, not Filmic: Filmic bypasses the highlight extension, so only an
    // extended look can show the SDR arm gaining headroom (mutant M7).
    const Rgb sdr = Sdr({64.0f, 64.0f, 64.0f}, Mode::Photographic);
    EXPECT_LE(sdr.Peak(), 1.0001f) << "SDR Photographic exceeded paper white: " << Fmt(sdr);
}

// --- 1. THE REGRESSION GATE ------------------------------------------------
//
// Above the old crossfade's upper edge (peak >= min(outputMax, 4)) the result was
// 100% a scene-derived shoulder and 0% the selected operator, so every operator
// returned the same pixel (3.515329 on every channel at scene 8.0, measured on
// the eight-operator shader the looks replaced).
TEST_F(TonemapHdrHeadroom, OperatorsRemainDistinctAboveHeadroomThreshold)
{
    const Rgb scene{8.0f, 8.0f, 8.0f};

    std::vector<std::pair<Mode, Rgb>> results;
    for (Mode m : kColourRenderingModes)
        results.emplace_back(m, Hdr(scene, m));

    for (const auto& [m, c] : results)
        EXPECT_GT(c.Peak(), 1.0f) << ModeName(m) << " produced no HDR highlight at scene 8.0: " << Fmt(c);

    // Pairwise distinctness. The collapse this gates makes the separation exactly
    // zero, so the margin only has to clear readback noise — the target is
    // R32G32B32A32_FLOAT, so that is ~1e-7. 0.002 (0.4 nits) is three orders above
    // it and far below the smallest true separation between the looks at this probe.
    constexpr float kMinSeparation = 0.002f;
    int collapsed = 0;
    for (size_t i = 0; i < results.size(); ++i)
        for (size_t j = i + 1; j < results.size(); ++j)
        {
            const float d = std::fabs(results[i].second.Peak() - results[j].second.Peak());
            if (d < kMinSeparation)
            {
                ++collapsed;
                ADD_FAILURE() << "operators collapsed onto one curve above the headroom threshold: "
                              << ModeName(results[i].first) << " " << Fmt(results[i].second) << " vs "
                              << ModeName(results[j].first) << " " << Fmt(results[j].second)
                              << " (separation " << d << " < " << kMinSeparation << ")";
            }
        }
    EXPECT_EQ(collapsed, 0) << "the HDR path is discarding the selected operator again";

    // Spread, stated separately from the pairwise check: a partial regression that
    // collapsed only some modes would still leave a spread, but a full one leaves none.
    float lo = results.front().second.Peak(), hi = lo;
    for (const auto& [m, c] : results)
    {
        lo = std::min(lo, c.Peak());
        hi = std::max(hi, c.Peak());
    }
    EXPECT_GT(hi - lo, 1.0f) << "the operators span only " << (hi - lo)
                             << " at scene 8.0 — they are rendering one curve, not three";
}

// --- 2. The colour rendering survives --------------------------------------
//
// The extension is a positive scalar on the operator's OWN output, so the HDR
// pixel's chromaticity must equal the operator's SDR chromaticity — the hue and
// highlight desaturation the operator computed. The old blend replaced it with
// the raw scene chromaticity instead. Probe: a saturated blue highlight, where
// the two differ most.
TEST_F(TonemapHdrHeadroom, SaturatedHighlightKeepsOperatorColourRendering)
{
    const Rgb scene{0.8f, 1.6f, 8.0f}; // saturated blue, bright enough to clear the old threshold

    auto normalize = [](const Rgb& c) -> Rgb
    {
        const float s = c.R + c.G + c.B;
        return (s > 1e-6f) ? Rgb{c.R / s, c.G / s, c.B / s} : Rgb{};
    };
    const Rgb sceneChroma = normalize(scene);

    // Filmic (ACES 2) is deliberately absent — RECORDED DECISION (2026-08-04): it
    // is peak-parameterised and bypasses the extension. Its HDR arm runs the
    // Academy output transform matched to the panel's headroom, which performs
    // its own colour rendering at that peak; the SDR arm's chromaticity is a
    // different peak's answer, not this contract. Its HDR behaviour is pinned
    // in Aces2PeakParameterisedContract instead.
    for (Mode m : {Mode::Photographic, Mode::Neutral})
    {
        const Rgb sdr = Sdr(scene, m);
        const Rgb hdr = Hdr(scene, m);
        const Rgb sdrChroma = normalize(sdr);
        const Rgb hdrChroma = normalize(hdr);

        const float dOperator = std::fabs(hdrChroma.R - sdrChroma.R) +
                                std::fabs(hdrChroma.G - sdrChroma.G) +
                                std::fabs(hdrChroma.B - sdrChroma.B);
        const float dScene = std::fabs(hdrChroma.R - sceneChroma.R) +
                             std::fabs(hdrChroma.G - sceneChroma.G) +
                             std::fabs(hdrChroma.B - sceneChroma.B);

        EXPECT_LT(dOperator, 0.02f)
            << ModeName(m) << ": HDR chromaticity " << Fmt(hdrChroma) << " drifted from the operator's own "
            << Fmt(sdrChroma) << " — the colour rendering was replaced, not extended";
        EXPECT_GT(dScene, dOperator)
            << ModeName(m) << ": HDR chromaticity " << Fmt(hdrChroma) << " is closer to the RAW SCENE "
            << Fmt(sceneChroma) << " than to the operator's " << Fmt(sdrChroma)
            << " — the operator's gamut/desaturation work was discarded";
    }
}

// --- 3. Neutral is no longer the opposite failure --------------------------
//
// Neutral took `default: return sdrTonemapped` and hard-clamped at paper white
// (~203 nits) on a 1000-nit panel. Pre-registered failure against the unmodified
// shader: peak == 0.869 at scene 8.0, i.e. below 1.0.
TEST_F(TonemapHdrHeadroom, NeutralGainsHdrHeadroom)
{
    const Rgb hdr = Hdr({8.0f, 8.0f, 8.0f}, Mode::Neutral);
    EXPECT_GT(hdr.Peak(), 1.25f)
        << "Neutral under HDR is still clamped at paper white: " << Fmt(hdr)
        << " (" << hdr.Peak() * kPaperWhiteNits << " nits on a " << kPanelPeakNits << "-nit panel)";

    const Rgb sdr = Sdr({8.0f, 8.0f, 8.0f}, Mode::Neutral);
    EXPECT_LE(sdr.Peak(), 1.0001f) << "Neutral must still clamp on SDR output: " << Fmt(sdr);
}

// --- 4. Each operator's own ceiling maps onto the display -------------------
//
// The extension maps operator output 1.0 exactly onto outputMax, so an operator
// that CLAMPS at 1.0 reaches the panel's peak on a saturating source — the "real
// HDR highlights" the removed blend existed to produce. An operator that only
// approaches 1.0 lands short, which is its own curve's answer and the correct one.
//
// Which looks are in which group is MEASURED here, not hardcoded: the SDR arm
// at the same scene value IS the look's ceiling, and the HDR arm must be that
// ceiling put through the extension (Filmic's tier ladder lands at the same
// place for a ceiling of 1.0). Measured ceilings at scene 4096:
//
//   Filmic (ACES 2)     1.000000 -> 4.9261 (1000 nits) — clamps (min(vec3(1.)))
//   Photographic (AgX)  0.997119 -> 4.2443 ( 862 nits) — does NOT reach 1.0; its
//            6th-order polynomial sigmoid tops out ~0.14% short, and near the top
//            the extension's slope is ((outputMax-knee)/(1-knee))^2 ~ 279, so that
//            0.3% shortfall costs 14% of peak luminance. Inherent to the
//            published fit, not an engine defect — but it is why Photographic's
//            brightest possible pixel is dimmer than Filmic's.
//   Neutral — asymptotic by construction, lands short by design.
TEST_F(TonemapHdrHeadroom, OperatorCeilingsMapOntoTheDisplay)
{
    // The contract the shader implements, stated independently here. This is not
    // a reimplementation of the operator — the operator's output is measured from
    // the shader — only of the scalar the extension is defined to apply to it.
    auto extensionRef = [](float ceiling, float outputMax)
    {
        constexpr float kKnee = 0.75f;
        constexpr float kOperatorHeadroom = 1.0f - kKnee;
        if (ceiling <= kKnee)
            return ceiling;
        const float excess = std::min(ceiling - kKnee, kOperatorHeadroom);
        const float c = 1.0f / kOperatorHeadroom - 1.0f / (outputMax - kKnee);
        return kKnee + excess / (1.0f - c * excess);
    };

    const Rgb scene{4096.0f, 4096.0f, 4096.0f};
    int reachedPanelPeak = 0;
    for (Mode m : kColourRenderingModes)
    {
        const float ceiling = Sdr(scene, m).Peak();
        const Rgb hdr = Hdr(scene, m);

        ASSERT_GT(ceiling, 0.75f) << ModeName(m) << ": saturating source did not clear the knee ("
                                  << ceiling << ") — this probe proves nothing";
        EXPECT_LE(hdr.Peak(), kOutputMax + 1e-3f)
            << ModeName(m) << " exceeded the display's max linear value: " << Fmt(hdr);
        EXPECT_NEAR(hdr.Peak(), extensionRef(ceiling, kOutputMax), 3e-3f)
            << ModeName(m) << ": ceiling " << ceiling << " landed at " << hdr.Peak() << " ("
            << hdr.Peak() * kPaperWhiteNits << " nits), not where the extension puts it";

        if (ceiling >= 0.9999f)
        {
            ++reachedPanelPeak;
            EXPECT_NEAR(hdr.Peak(), kOutputMax, 5e-3f)
                << ModeName(m) << " clamps at 1.0 but did not land on panel peak: " << Fmt(hdr)
                << " (" << hdr.Peak() * kPaperWhiteNits << " nits, expected " << kPanelPeakNits << ")";
        }
    }
    // Without this the clause above is vacuous if every look stopped clamping.
    EXPECT_GE(reachedPanelPeak, 1) << "no look reached the panel's peak luminance — Filmic "
                                   << "clamps at 1.0 and must land on it";
}

// --- 5. Knee pinned from below ---------------------------------------------
//
// The knee is the operator-output level where the extension starts. Set it too
// low and diffuse white — the operator's own rendering of scene 1.0 — is pushed
// above BT.2408 reference white, so the whole image glares. Neutral is the binding
// look: it renders scene 1.0 at 0.869, the highest of the looks (no look maps 1.0
// to 1.0). At knee 0.75 that lands at 196 nits; at knee 0.70 it lands at 214 nits
// and this test goes RED.
TEST_F(TonemapHdrHeadroom, DiffuseWhiteStaysAtOrBelowPaperWhite)
{
    for (Mode m : kColourRenderingModes)
    {
        const Rgb hdr = Hdr({1.0f, 1.0f, 1.0f}, m);
        EXPECT_LE(hdr.Peak(), 1.0f + 1e-3f)
            << ModeName(m) << " pushed diffuse white above paper white: " << Fmt(hdr) << " ("
            << hdr.Peak() * kPaperWhiteNits << " nits) — the extension knee is too low";
    }
}

// --- 6. Knee pinned from above ---------------------------------------------
//
// Set the knee too high and the extension only fires on pixels that already
// saturate the operator, so ordinary specular highlights get no headroom at all
// and the HDR display shows an SDR image. Photographic renders scene 4.0 above a
// 0.75 knee and below a 0.95 one (asserted below); Neutral renders it above 0.95,
// and Filmic bypasses the extension.
TEST_F(TonemapHdrHeadroom, HighlightsAboveKneeAreExtended)
{
    for (Mode m : {Mode::Photographic})
    {
        const Rgb sdr = Sdr({4.0f, 4.0f, 4.0f}, m);
        const Rgb hdr = Hdr({4.0f, 4.0f, 4.0f}, m);
        // Probe validity: this scene must land the operator strictly BETWEEN the
        // knee under test (0.75) and the mutation's knee (0.95), or the test cannot
        // tell the two apart and its green result would mean nothing.
        ASSERT_GT(sdr.Peak(), 0.75f) << ModeName(m) << ": probe is below the knee, "
                                     << Fmt(sdr) << " — it cannot discriminate";
        ASSERT_LT(sdr.Peak(), 0.95f) << ModeName(m) << ": probe is above a 0.95 knee, "
                                     << Fmt(sdr) << " — it cannot discriminate";
        EXPECT_GT(hdr.Peak(), sdr.Peak() * 1.05f)
            << ModeName(m) << ": a scene-4.0 highlight got no headroom — SDR " << Fmt(sdr) << " vs HDR "
            << Fmt(hdr) << " (" << hdr.Peak() * kPaperWhiteNits << " nits); the extension knee is too high";
        EXPECT_LE(hdr.Peak(), kOutputMax + 1e-3f)
            << ModeName(m) << " exceeded the display's max linear value: " << Fmt(hdr);
    }
}

// --- 7. Paths that must not move -------------------------------------------
//
// SDR output is byte-identical to the operator (no extension, no clamp change),
// no look keeps its scene-derived shoulder, and an HDR surface with no headroom
// (max nits == paper white) collapses to the SDR result.
TEST_F(TonemapHdrHeadroom, UnchangedPathsStayUnchanged)
{
    // (a) SDR: below the operator ceiling nothing may move, and nothing may exceed
    //     paper white regardless of how bright the source is.
    for (Mode m : kColourRenderingModes)
    {
        const Rgb dim = Sdr({0.18f, 0.18f, 0.18f}, m);
        EXPECT_GT(dim.Peak(), 0.0f) << ModeName(m) << ": SDR mid-grey was black";
        EXPECT_LT(dim.Peak(), 0.75f)
            << ModeName(m) << ": SDR mid-grey " << Fmt(dim) << " is at or above the extension knee — "
            << "this probe can no longer tell the SDR path apart from an extended one";
        const Rgb bright = Sdr({64.0f, 64.0f, 64.0f}, m);
        EXPECT_LE(bright.Peak(), 1.0001f)
            << ModeName(m) << ": the SDR path gained headroom: " << Fmt(bright);
    }

    // (b) Midtones below the knee are identical on both paths for the EXTENDED
    //     looks — the extension is strictly a highlight operation. Filmic (ACES 2)
    //     is deliberately absent — RECORDED DECISION (2026-08-04): peak-matched
    //     ACES 2 output transforms lift mid-grey by Academy design, and the
    //     paper-white-relative ladder
    //     gives this fixture's 203-nit-paper-white/1000-nit panel the ~493-nit
    //     curve, so its midtones legitimately move under HDR. The lift is
    //     bounded by Aces2PeakParameterisedContract.
    for (Mode m : kColourRenderingModes)
    {
        if (m == Mode::Filmic)
            continue;
        const Rgb sdr = Sdr({0.18f, 0.18f, 0.18f}, m);
        const Rgb hdr = Hdr({0.18f, 0.18f, 0.18f}, m);
        EXPECT_NEAR(hdr.R, sdr.R, 1e-5f) << ModeName(m) << ": midtone moved under HDR, " << Fmt(sdr)
                                         << " -> " << Fmt(hdr);
        EXPECT_NEAR(hdr.G, sdr.G, 1e-5f) << ModeName(m);
        EXPECT_NEAR(hdr.B, sdr.B, 1e-5f) << ModeName(m);
    }

    // (c) No look keeps the scene-derived shoulder: unlike the looks it never
    //     compressed anything, so there is nothing to preserve. Its scene-1.0
    //     output stays at 1.0 (the shoulder's start), which no extended look does.
    const Rgb noLook1 = Hdr({1.0f, 1.0f, 1.0f}, Mode::NoLook);
    EXPECT_NEAR(noLook1.Peak(), 1.0f, 1e-3f) << "NoLook/HDR at scene 1.0: " << Fmt(noLook1);
    const Rgb noLook4 = Hdr({4.0f, 4.0f, 4.0f}, Mode::NoLook);
    EXPECT_GT(noLook4.Peak(), 2.0f) << "NoLook/HDR lost its shoulder: " << Fmt(noLook4);

    // (d) An HDR surface with no headroom must equal the SDR result. Filmic is
    //     included: outputMax == 1.0 selects tier 0 at t = 0 exactly.
    for (Mode m : {Mode::Neutral, Mode::Photographic, Mode::Filmic})
    {
        TonemapParams p{};
        p.Look = m;
        p.OutEncoding = kEncodingHdrLinear;
        p.MaxOutputNits = kPaperWhiteNits; // outputMax == 1.0
        const Rgb flat = Rig().Run({8.0f, 8.0f, 8.0f}, p);
        EXPECT_LE(flat.Peak(), 1.0001f)
            << ModeName(m) << ": zero-headroom HDR surface produced " << Fmt(flat);
    }
}

// --- 8. ACES 2's peak-parameterised contract --------------------------------
//
// Filmic (ACES 2) bypasses the highlight extension: its tier ladder produces
// display-referred output for the panel's headroom directly, and the routing
// only clamps it. RECORDED DECISION (2026-08-04): mid-grey moves with peak by
// Academy design — the paper-white-relative ladder gives this fixture the
// ~493-nit curve — so
// the HDR arm is pinned against the OCIO-derived expectation at that effective
// peak, never against the SDR arm.
TEST_F(TonemapHdrHeadroom, Aces2PeakParameterisedContract)
{
    // SDR: tier 0 exactly — clamped at paper white, deterministic to the byte.
    const Rgb sdrMidA = Sdr({0.18f, 0.18f, 0.18f}, Mode::Filmic);
    const Rgb sdrMidB = Sdr({0.18f, 0.18f, 0.18f}, Mode::Filmic);
    EXPECT_EQ(sdrMidA.R, sdrMidB.R) << "SDR ACES2 is not deterministic";
    EXPECT_EQ(sdrMidA.G, sdrMidB.G) << "SDR ACES2 is not deterministic";
    EXPECT_EQ(sdrMidA.B, sdrMidB.B) << "SDR ACES2 is not deterministic";
    // Tier-0 mid-grey: the 100-nit transform maps scene 0.18 to 10 nits
    // (0.100 paper-white-relative) — the Academy's stated anchor.
    EXPECT_NEAR(sdrMidA.Peak(), 0.1000f, 2e-3f)
        << "SDR ACES2 mid-grey left the 100-nit tier: " << Fmt(sdrMidA);
    const Rgb sdrBright = Sdr({4096.0f, 4096.0f, 4096.0f}, Mode::Filmic);
    EXPECT_LE(sdrBright.Peak(), 1.0001f) << "SDR ACES2 gained headroom: " << Fmt(sdrBright);

    // HDR: output never exceeds the display's max linear value.
    const Rgb hdrBright = Hdr({4096.0f, 4096.0f, 4096.0f}, Mode::Filmic);
    EXPECT_LE(hdrBright.Peak(), kOutputMax + 1e-3f)
        << "HDR ACES2 exceeded outputMax: " << Fmt(hdrBright);

    // Mid-grey lift is BOUNDED and matches the peak-matched transform, not SDR.
    // Expectation derived from the OCIO reference via the tier validator
    // (tier_at(log2(4.9261)) at scene 0.18 -> 0.131735, +31.7% over tier 0;
    // Tools/ShaderGen/validate_aces2_tiers.py). GPU-vs-validator agreement
    // measured at <= 5e-5; the 2e-3 tolerance covers driver transcendental
    // variance without admitting the SDR value (0.100) or a runaway tier.
    constexpr float kMidGreyAtFixturePeak = 0.131735f;
    const Rgb hdrMid = Hdr({0.18f, 0.18f, 0.18f}, Mode::Filmic);
    EXPECT_NEAR(hdrMid.Peak(), kMidGreyAtFixturePeak, 2e-3f)
        << "ACES2 mid-grey is not the peak-matched transform's value: " << Fmt(hdrMid)
        << " (tier 0 would be 0.100; the " << kPanelPeakNits << "-nit fixture expects "
        << kMidGreyAtFixturePeak << ")";
    EXPECT_LT(hdrMid.Peak(), 0.75f)
        << "ACES2 mid-grey reached the extension knee — the tier selection is runaway: " << Fmt(hdrMid);

    // Zero headroom == the SDR result to the byte (tier 0, t = 0, same clamp).
    TonemapParams p{};
    p.Look = Mode::Filmic;
    p.OutEncoding = kEncodingHdrLinear;
    p.MaxOutputNits = kPaperWhiteNits;
    const Rgb flat = Rig().Run({0.18f, 0.18f, 0.18f}, p);
    EXPECT_EQ(flat.R, sdrMidA.R) << "zero-headroom HDR ACES2 != SDR: " << Fmt(flat);
    EXPECT_EQ(flat.G, sdrMidA.G);
    EXPECT_EQ(flat.B, sdrMidA.B);
}

// --- 9. The Cube LUT grades the look's output, before the HDR extension -----
//
// A LUT is authored for the display range [0, 1]. The pass samples it on the
// look's output and extends the result into the panel's headroom afterwards, so
// the LUT sees the range it was authored for and the headroom survives. The
// rig's half LUT maps every colour to half of itself: under HDR a scene-8.0
// highlight that Neutral renders at 0.97 becomes 0.48, below the knee, so the
// result equals the SDR answer; applying the LUT after the extension would give
// half of the extended 3.47 instead. Filmic's grey highlight above 1.0 is looked
// up divided by its own largest channel and scaled back: half of its HDR output.
TEST_F(TonemapHdrHeadroom, CubeLutGradesTheLooksOutputBeforeTheHdrExtension)
{
    const Rgb scene{8.0f, 8.0f, 8.0f};
    for (Mode m : {Mode::Neutral, Mode::Photographic})
    {
        TonemapParams sdr{}; sdr.Look = m; sdr.OutEncoding = kEncodingSdrLinear;
        TonemapParams sdrLut = sdr; sdrLut.Lut = RigLut::Half;
        TonemapParams hdrLut{}; hdrLut.Look = m; hdrLut.OutEncoding = kEncodingHdrLinear; hdrLut.Lut = RigLut::Half;
        const Rgb plain = Rig().Run(scene, sdr);
        const Rgb gradedSdr = Rig().Run(scene, sdrLut);
        const Rgb gradedHdr = Rig().Run(scene, hdrLut);
        EXPECT_NEAR(gradedSdr.Peak(), 0.5f * plain.Peak(), 2e-3f)
            << ModeName(m) << ": SDR " << Fmt(gradedSdr) << " is not half of " << Fmt(plain);
        EXPECT_NEAR(gradedHdr.Peak(), gradedSdr.Peak(), 2e-3f)
            << ModeName(m) << ": the LUT ran after the HDR extension: " << Fmt(gradedHdr) << " against SDR "
            << Fmt(gradedSdr);
    }

    TonemapParams filmic{}; filmic.Look = Mode::Filmic; filmic.OutEncoding = kEncodingHdrLinear;
    TonemapParams filmicLut = filmic; filmicLut.Lut = RigLut::Half;
    const Rgb hdr = Rig().Run(scene, filmic);
    const Rgb gradedFilmic = Rig().Run(scene, filmicLut);
    ASSERT_GT(hdr.Peak(), 1.5f) << "Filmic did not use the headroom: " << Fmt(hdr);
    EXPECT_NEAR(gradedFilmic.Peak(), 0.5f * hdr.Peak(), 5e-3f)
        << "Filmic's headroom did not survive the LUT: " << Fmt(gradedFilmic) << " against " << Fmt(hdr);

    // The no-look view shows the image without any grade.
    TonemapParams noLook{}; noLook.Look = Mode::NoLook; noLook.OutEncoding = kEncodingSdrLinear;
    TonemapParams noLookLut = noLook; noLookLut.Lut = RigLut::Half;
    const Rgb half = {0.5f, 0.5f, 0.5f};
    EXPECT_NEAR(Rig().Run(half, noLookLut).Peak(), Rig().Run(half, noLook).Peak(), 1e-5f);
}

// A LUT effect whose slot holds no usable LUT (none picked yet, or a file that failed to load)
// leaves the image exactly as no LUT effect would. The slot keeps the identity tables bound for
// valid descriptors, and the pass must not sample them: a 2-texel table filtered at 8-bit
// precision quantises dark values (0.0009 linear rendered as 0).
TEST_F(TonemapHdrHeadroom, ALutSlotWithNoUsableLutLeavesTheImageUntouched)
{
    std::vector<float> levels = {0.0009086f, 0.0020875f, 0.0031641f};
    for (int i = 0; i <= 96; ++i)
        levels.push_back(std::exp2(-12.0f + 14.0f * static_cast<float>(i) / 96.0f));
    for (Mode m : {Mode::Neutral, Mode::Filmic, Mode::Photographic})
    {
        TonemapParams plain{}; plain.Look = m; plain.OutEncoding = kEncodingSdrLinear;
        TonemapParams slot = plain; slot.Lut = RigLut::IdentityFallback;
        float worst = 0.0f;
        std::string where;
        for (float v : levels)
        {
            const Rgb scene{v, v, v};
            const Rgb a = Rig().Run(scene, plain);
            const Rgb b = Rig().Run(scene, slot);
            const float d = std::max({std::fabs(a.R - b.R), std::fabs(a.G - b.G), std::fabs(a.B - b.B)});
            if (d > worst)
            {
                worst = d;
                where = std::to_string(v) + ": " + Fmt(b) + " against " + Fmt(a);
            }
        }
        EXPECT_LE(worst, 1e-6f) << ModeName(m) << ": the empty LUT slot changed the image at scene " << where;
    }
}

// A LUT is authored for display values in [0, 1], so it grades each pixel at the value it shows:
// a pixel inside [0, 1] is looked up as it is, under SDR and under HDR alike, and a pixel above 1.0
// (Filmic's HDR highlights) is divided by its own largest channel for the lookup and scaled back.
// The square LUT therefore maps Filmic's mid-grey and 0.5 to the square of the look's output under
// both encodings, at any panel peak, and leaves a grey highlight above 1.0 as it is: above 1.0 the
// LUT grades a highlight's color, not its tone.
TEST_F(TonemapHdrHeadroom, FilmicUnderHdrGradesMidtonesAsInSdr)
{
    for (const int encoding : {kEncodingSdrLinear, kEncodingHdrLinear})
    {
        for (const float v : {0.18f, 0.5f})
        {
            const Rgb scene{v, v, v};
            TonemapParams filmic{}; filmic.Look = Mode::Filmic; filmic.OutEncoding = encoding;
            TonemapParams graded = filmic; graded.Lut = RigLut::Square;
            const Rgb out = Rig().Run(scene, filmic);
            const Rgb g = Rig().Run(scene, graded);
            ASSERT_LT(out.Peak(), 1.0f) << "scene " << v << " is not a midtone here: " << Fmt(out);
            EXPECT_NEAR(g.Peak(), out.Peak() * out.Peak(), 2e-3f)
                << (encoding == kEncodingHdrLinear ? "HDR" : "SDR") << " scene " << v << ": Filmic " << Fmt(out)
                << " graded to " << Fmt(g) << ", expected its square";
        }
    }

    const Rgb highlight{2.0f, 2.0f, 2.0f};
    TonemapParams filmic{}; filmic.Look = Mode::Filmic; filmic.OutEncoding = kEncodingHdrLinear;
    TonemapParams graded = filmic; graded.Lut = RigLut::Square;
    const Rgb out = Rig().Run(highlight, filmic);
    ASSERT_GT(out.Peak(), 1.0f) << "scene 2.0 does not reach the headroom: " << Fmt(out);
    EXPECT_NEAR(Rig().Run(highlight, graded).Peak(), out.Peak(), 5e-3f)
        << "a grey highlight above 1.0 keeps its tone: " << Fmt(out);
}

// --- 10. The MSAA resolve's curves follow each look on a grey ----------------
//
// The MSAA resolve's curves (Shaders/Includes/display_response.glsl; the values below are theirs) on a grey ramp
// from 1e-3 to 1e3 at the SDR tier: Neutral and Filmic (from tier 0 of the ACES 2 tables) within 0.5 sRGB-encoded
// 8-bit levels of the look, Photographic (a fit to AgX's sigmoid) within 2.8 levels.
float EncodedLevels(float light)
{
    const float v = std::clamp(light, 0.0f, 1.0f);
    return 255.0f * (v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
}

float NeutralResponse(float x)
{
    const float v = x < 0.08f ? 6.25f * x * x : x - 0.04f;
    return v < 0.76f ? v : 1.0f - 0.0576f / (v - 0.52f);
}

// The ACES 2 tonescale form: f = peak (x / (x + halfPoint))^power, y = min(f^2 / (f + toe), 1).
float TonescaleResponse(float x, float peak, float halfPoint, float power, float toe)
{
    const float f = peak * std::pow(x / (x + halfPoint), power);
    return std::min(f * f / (f + toe), 1.0f);
}

// The [6][12] tier scalars end the table; slot 0 is tsFScale and slot 1 is tsSDiv.
constexpr uint32_t kTier0ScalarsFirst = Passes::kAces2TablesFloatCount - 6u * 12u;

float ResolveCurve(Mode mode, float x)
{
    switch (mode)
    {
    case Mode::Filmic:
        return TonescaleResponse(x, Passes::kAces2Tables[kTier0ScalarsFirst],
                                 Passes::kAces2Tables[kTier0ScalarsFirst + 1u] * std::cbrt(2.0f), 1.15f, 0.04f);
    case Mode::Photographic:
        return TonescaleResponse(x, 1.05358f, 0.70724f, 0.91618f, 0.04284f);
    default:
        return NeutralResponse(x);
    }
}

TEST_F(TonemapHdrHeadroom, TheMsaaResolveCurvesFollowEachLookOnAGrey)
{
    constexpr int kSteps = 49;
    constexpr float kExactLevels = 0.5f;
    constexpr float kFittedLevels = 2.8f;
    for (const Mode mode : kColourRenderingModes)
    {
        const float tolerance = mode == Mode::Photographic ? kFittedLevels : kExactLevels;
        float worst = 0.0f;
        float worstAt = 0.0f;
        for (int step = 0; step < kSteps; ++step)
        {
            const float x = std::pow(10.0f, -3.0f + 6.0f * static_cast<float>(step) / (kSteps - 1));
            const float shown = EncodedLevels(Sdr({x, x, x}, mode).G);
            const float error = std::abs(EncodedLevels(ResolveCurve(mode, x)) - shown);
            if (error > worst)
            {
                worst = error;
                worstAt = x;
            }
        }
        EXPECT_LE(worst, tolerance) << ModeName(mode) << ": the resolve curve is " << worst
                                    << " levels from the look at scene " << worstAt;
    }
}

} // namespace
