// Blocker-search contract on shadow_sampling.glsl. PCSS derives its search
// radius from the light's angular size — searchWorld = tan(halfAngle) * a
// fraction of the cascade's depth span — and bounds it in TEXELS, because what
// the bounds govern is tap density, not physical size.
//
// The defect this pins shipped for a long time and was invisible to every other
// kind of test. The parameter is a dimensionless tangent, but it was clamped
// against world-space constants (0.01/0.08 m) as though it were a length. Two
// consequences, both measured on a 100 m, 4-cascade, 2048 fit:
//   * on the shipped 0.53 degree sun, clamp(0.005, 0.01, 0.08) pinned the radius
//     at the floor, so the authored value never reached the search at all;
//   * the radius came out SUB-TEXEL in every cascade — 0.73 texels in cascade 0
//     down to 0.09 in cascade 3 — so every Vogel tap resolved into one texel.
//     avgBlocker was a point sample rather than an average, and a point sample
//     that misses returns "fully lit". The far cascades rendered no penumbra at
//     all, not a thin one.
//
// A pixel comparison is poor evidence here (the failure looks like a plausible
// hard shadow), and the derivation lives in GLSL where a C++ arithmetic mirror
// would drift from the code it claims to pin. So the shape of the source is the
// artifact under test, following IblShaderContractTests.
//
// Reads the repo shader source via GE_RENDERER_REPO_ROOT (dev-only anchor): a
// staged copy only refreshes when its staging target rebuilds, which a
// shader-only edit does not trigger, so the repo file is the artifact and is
// never stale.

#include <gtest/gtest.h>

#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/ShadowMinMaxPyramid.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace
{

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open())
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Strip //-comments so prose describing the contract never satisfies it. Without
// this, a commented-out derivation would pass the presence assertions and a
// comment naming a deleted constant would fail the absence ones.
std::string StripLineComments(const std::string& source)
{
    std::string out;
    out.reserve(source.size());
    std::size_t pos = 0;
    while (pos < source.size())
    {
        const std::size_t comment = source.find("//", pos);
        const std::size_t lineEnd = source.find('\n', pos);
        if (comment == std::string::npos || (lineEnd != std::string::npos && comment > lineEnd))
        {
            if (lineEnd == std::string::npos)
            {
                out.append(source, pos, std::string::npos);
                break;
            }
            out.append(source, pos, lineEnd + 1 - pos);
            pos = lineEnd + 1;
            continue;
        }
        out.append(source, pos, comment - pos);
        if (lineEnd == std::string::npos)
            break;
        out.push_back('\n');
        pos = lineEnd + 1;
    }
    return out;
}

std::string ShadowSamplingSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl";
    return StripLineComments(ReadTextFile(path));
#endif
}

// The PCSS decisions shadow_sampling.glsl includes (penumbra clamp, search
// bound, lit proof).
std::string ShadowPcssDecisionsSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/Includes/shadow_pcss_decisions.glsl";
    return StripLineComments(ReadTextFile(path));
#endif
}

// The search a pixel quad shares, which shadow_sampling.glsl includes.
std::string ShadowQuadSearchSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/Includes/shadow_quad_search.glsl";
    return StripLineComments(ReadTextFile(path));
#endif
}

// The compute probe that checks the PCSS early-outs against the full filter.
std::string ShadowPcssProbeSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/shadow_pcss_probe.comp";
    return StripLineComments(ReadTextFile(path));
#endif
}

// The shared PCSS exit calls in `text` in order, each with its arguments and no
// whitespace. A pyramid read keeps only its radius, its last argument.
std::vector<std::string> PcssExitCalls(const std::string& text)
{
    const std::string flat = std::regex_replace(text, std::regex(R"(\s+)"), "");
    const std::regex call(R"((GE_PcssKernelCapTexels|GE_PcssQueryVerdict|GE_PcssPyramidMinMax|PyramidMinMax))"
                          R"(\(([^()]*)\))");
    std::vector<std::string> calls;
    for (auto it = std::sregex_iterator(flat.begin(), flat.end(), call); it != std::sregex_iterator(); ++it)
    {
        const std::string name = (*it)[1].str();
        const std::string args = (*it)[2].str();
        if (name.find("PyramidMinMax") != std::string::npos)
            calls.push_back("read(" + args.substr(args.rfind(',') + 1) + ")");
        else
            calls.push_back(name + "(" + args + ")");
    }
    return calls;
}

// The cross-cascade blend band every cascade lookup with a blend shares.
std::string ShadowCascadeBlendSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/Includes/shadow_cascade_blend.glsl";
    return StripLineComments(ReadTextFile(path));
#endif
}

// The local (area / spot / point) families live in a different file and use a
// different filter entirely — see the LocalShadowWorldRadiusContract tests.
std::string ClusteredLightingSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path =
        std::filesystem::path(GE_RENDERER_REPO_ROOT) /
        "Engine/Modules/Rendering/Shaders/Includes/clustered_lighting.glsl";
    return StripLineComments(ReadTextFile(path));
#endif
}

// Each run of white space becomes one space, so a copy of a block compares equal at another indent.
std::string CollapseWhiteSpace(const std::string& text)
{
    return std::regex_replace(text, std::regex("\\s+"), " ");
}

} // namespace

TEST(PhysicalPenumbraShaderContract, SearchRadiusScalesWithAngularDiameter)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    // The radius is the light's tangent times a searched depth range, so a
    // larger light searches proportionally wider. Matched on tokens rather than
    // whole formatted lines so reformatting the shader does not fail this.
    EXPECT_NE(src.find("tanHalfAngle * searchDepthWorld"), std::string::npos)
        << "search radius must be derived from the light's angular size";
    EXPECT_NE(src.find("depthSpanWorld * kPcssSearchDepthFraction"), std::string::npos)
        << "the searched depth range must scale with the cascade's depth span";

    // The world-space clamp constants are what made the tangent unreachable.
    // Their return would silently restore the sub-texel search.
    EXPECT_EQ(src.find("kPcssMinBlockerSearchWorld"), std::string::npos)
        << "the world-space search clamp must not return — it clamped a tangent as metres";
    EXPECT_EQ(src.find("kPcssMaxBlockerSearchWorld"), std::string::npos)
        << "the world-space search clamp must not return — it clamped a tangent as metres";
}

TEST(PhysicalPenumbraShaderContract, SearchRadiusIsBoundedInTexelsNotWorld)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    // Bounds govern tap density, so they apply to the texel count. Because the
    // searched depth is a fraction of the cascade's depth span, and depth span
    // and worldPerTexel both scale with cascade extent, the physical radius then
    // lands at a near-constant texel count on every cascade — the invariance the
    // old world-space clamp claimed and could not deliver.
    EXPECT_NE(src.find("kPcssMinSearchTexels"), std::string::npos);
    EXPECT_NE(src.find("kPcssSearchTexelsPerRootTap"), std::string::npos);
    // The clamp() wrapper is the load-bearing token. The bare division existed
    // before this change too, so matching only "searchWorld / max(worldPerTexel"
    // would pass against the defective source and prove nothing.
    EXPECT_NE(src.find("clamp(searchWorld / max(worldPerTexel"), std::string::npos)
        << "the clamp must be applied to the texel count, not to the world radius";

    // Below 2 texels every Vogel tap can resolve into one texel under bilinear
    // snapping, which is the point-sample failure this whole change removes.
    EXPECT_NE(src.find("kPcssMinSearchTexels = 2.0"), std::string::npos)
        << "the floor must keep avgBlocker an average rather than a point sample";

    // Resolution independence: the sampling math must come from textureSize()
    // and worldPerTexel, never a baked extent. Slice C (dynamic-resolution
    // shadow maps) drops in underneath this only while it holds.
    //
    // Unlike the assertions above, this one already held before the change — it
    // is a forward guard on slice C's precondition, not a driver of this one.
    EXPECT_EQ(src.find("2048"), std::string::npos)
        << "no literal shadow resolution may appear in the sampling math";
}

// ── Dither basis (ShadowDitherBasis) ──
//
// The rotation the Vogel disk is spun by can be keyed on screen position (the
// shipped behaviour — the noise field is nailed to the screen, so geometry
// slides under it and the grain swims) or on the shadow coordinate (welded to
// the shadow lattice). Neither wins outright, which is why the shader carries
// both and the choice is a uniform rather than a define.

TEST(ShadowDitherBasisShaderContract, RotationSelectsOnTheBasisUniform)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    // A uniform, not a #define: the basis is an A/B knob answered live at a
    // given camera range, and a compile-time switch cannot be A/B'd by eye.
    EXPECT_NE(src.find("ge_shadowFilterParams"), std::string::npos)
        << "the basis must come from the uniform block, not a compile-time define";

    // Every filter passes both keys. The uniform selects the rotation basis.
    EXPECT_NE(src.find("GE_PoissonRotation(vec2 screenPos, vec2 shadowUV, vec2 texSize)"),
              std::string::npos)
        << "call sites must not select the basis themselves";
}

TEST(ShadowDitherBasisShaderContract, ShadowSpaceKeyingIsContinuousNotFloored)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty());

    // Flooring collapses every screen pixel inside one shadow texel onto a
    // single rotation. Under magnification — which is exactly the far-range case
    // this slice exists for — that trades fine grain for texel-sized blocks, so
    // the continuous product is the whole value of the shadow-space basis.
    // clustered_lighting.glsl's local families DO floor; this must not copy them.
    EXPECT_NE(src.find("shadowUV * texSize"), std::string::npos)
        << "shadow-space keying must use the continuous product";
    EXPECT_EQ(src.find("floor(shadowUV"), std::string::npos)
        << "flooring the shadow coordinate blocks the noise under magnification";
}

// #3545: GE_PoissonRotation reads the CPU-gated phase in ge_shadowDebug.z
// directly rather than hiding it behind an undefined GE_TAA_ENABLED macro.
TEST(ShadowDitherBasisShaderContract, TemporalNoiseRotationIsCpuGatedNotDeadDefine)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_EQ(src.find("GE_TAA_ENABLED"), std::string::npos)
        << "GE_TAA_ENABLED is never defined; temporal rotation must be gated by CPU-uploaded ge_shadowDebug.z";
    EXPECT_NE(src.find("key += ge_shadowDebug.z * 5.083;"), std::string::npos)
        << "GE_PoissonRotation must advance the key by ge_shadowDebug.z * 5.083";
}

// ── Penumbra width in world units, not texels ──
//
// The defect these pin: every bound on the penumbra was a multiple of
// worldPerTexel, so halving shadow resolution DOUBLED the permitted penumbra in
// metres while the tap count stayed put. Measured on ShadowStress with the
// cascade fit held identical (half-extents 15/24/40/80 in both arms): median
// edge-width ratio 2.12 across 12 paired samples, 2048 vs 1024.
//
// The raw penumbra was always correct — depthDelta * tan(halfAngle) has no
// texel term. The disease was entirely in the clamps.

TEST(PenumbraWorldClampContract, CeilingIsNotProportionalToWorldPerTexel)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    // This exact product IS the defect. Its return would silently restore a
    // penumbra that changes size with the resolution slider.
    EXPECT_EQ(src.find("sqrt(float(GE_PcssTapCount())) * worldPerTexel"), std::string::npos)
        << "the penumbra ceiling must not scale with texel size";

    EXPECT_NE(src.find("kPcssMaxPenumbraWorldAuto"), std::string::npos)
        << "the auto ceiling must be a world constant, uniform across cascades";
}

// The floor stays at one texel and that is deliberate: a penumbra narrower than
// a texel IS a hard edge, which is a sampling limit rather than a bug. So the
// invariance this slice buys holds only ABOVE one texel of the coarsest family
// involved, and it degrades earlier at lower resolution. Pinned so the
// guarantee is not later read as stronger than it is.
TEST(PenumbraWorldClampContract, FloorRemainsOneTexel)
{
    const std::string src = ShadowPcssDecisionsSource();
    ASSERT_FALSE(src.empty());

    EXPECT_NE(src.find("clamp(penumbraWorld, worldPerTexel"), std::string::npos)
        << "the one-texel floor is a sampling limit and must stay";
}

TEST(ShadowDitherBasisShaderContract, ScreenBasisExpressionIsPreserved)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty());

    // Screen is the default, so an unconfigured project must render exactly what
    // it rendered before this slice. These are the interleaved-gradient-noise
    // constants (Jimenez 2014) that define that field; losing them would change
    // every existing scene silently.
    //
    // This one passes before the change as well as after — it is the dark-ship
    // guard, not a driver.
    EXPECT_NE(src.find("vec2(0.06711056, 0.00583715)"), std::string::npos)
        << "the IGN constants are the shipped screen-space field";
    EXPECT_NE(src.find("52.9829189"), std::string::npos);
}

// ── Local families: filter radius in resolution-free UV ──
//
// Area, spot and point do NOT share one filter, and the fix differs per family.
// Measured on the point atlas (T4): pinning a light's tier Low(256) vs
// High(1024) moved its shadow edge width 3.3x against a control that moved <1%,
// because every radius was written as a multiple of texelSize = 1/resolution.
//
// UV is resolution-independent by construction, so expressing the radius as a
// constant in UV removes the resolution dependence while KEEPING the
// distance-dependent behaviour these perspective lights want (worldPerTexel
// grows with receiver distance, which reads as a soft-with-distance edge).

TEST(LocalShadowWorldRadiusContract, SpotAndPointRadiusIsNotATexelMultiple)
{
    const std::string src = ClusteredLightingSource();
    ASSERT_FALSE(src.empty()) << "clustered_lighting.glsl not found via GE_RENDERER_REPO_ROOT";

    // These two products ARE the defect. Spot and point have no blocker search
    // and no penumbra — just a fixed 12-tap PCF whose radius was 1.5 texels, so
    // halving the map doubled the blur in world units.
    EXPECT_EQ(src.find("1.5 * texelSize"), std::string::npos)
        << "spot filter radius must not be a texel multiple";
    EXPECT_EQ(src.find("1.5 * tileTexel"), std::string::npos)
        << "point filter radius must not be a tile-texel multiple";

    EXPECT_NE(src.find("kLocalFilterRadiusUV"), std::string::npos)
        << "the radius must be a constant in UV, which is resolution-free";
}

TEST(LocalShadowWorldRadiusContract, AreaClampsAreNotTexelMultiples)
{
    const std::string src = ClusteredLightingSource();
    ASSERT_FALSE(src.empty());

    // Area DOES have a penumbra (blocker search + variable radius); only its
    // bounds were texel multiples. Deliberately NOT asserted for spot/point:
    // they never had these clamps, so such an assertion would pass today and
    // prove nothing.
    EXPECT_EQ(src.find("32.0 * texelSize"), std::string::npos)
        << "the area penumbra ceiling must not scale with texel size";
    EXPECT_EQ(src.find("1.25 * texelSize"), std::string::npos)
        << "the area penumbra floor must not scale with texel size";
}

// The reference resolution is what keeps this a pure de-coupling rather than a
// look change: the UV constants are chosen to equal the old texel-derived
// values at that resolution, so the default tier renders as it did and only
// the DEPENDENCE on resolution is removed.
TEST(LocalShadowWorldRadiusContract, ReferenceResolutionIsStated)
{
    const std::string src = ClusteredLightingSource();
    ASSERT_FALSE(src.empty());

    EXPECT_NE(src.find("kLocalReferenceRes"), std::string::npos)
        << "the UV constants must be derived from a named reference resolution";
}

// ── DPCF (Treyarch, Cold War) ──
//
// Contact hardening from ONE tap set. The occluder count and the occluder
// DISTANCE SUM come from the same gathered depths, so there is no
// blocker-search pass and no dependent texture read — that is the property the
// whole technique exists for, and the reason it fit a gen8 60 Hz budget where
// PCSS did not.
//
// The curve folds the occluded percentage about 0.5, applies a power there, and
// unfolds — pushing values AWAY from the midpoint by how close the average
// occluder is. Below 0.5 that reduces shadowing (which is what "naturally
// reduces acne" means: a surface self-shadowing at ~25% comes out at ~6%).

TEST(DpcfShaderContract, OccluderStatsComeFromTheSameTapsAsThePcf)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    // Both accumulators must exist, and they must be fed by one loop. A separate
    // GE_BlockerSearch call inside the DPCF path would reintroduce exactly the
    // dependent read the technique removes.
    EXPECT_NE(src.find("occluderDistSum"), std::string::npos)
        << "DPCF needs the occluder distance sum, not just the occluded count";
    EXPECT_NE(src.find("GE_DpcfCurve"), std::string::npos);
}

// The pyramid is currently gated on effective == PCSS, so it is OFF under DPCF
// and this property is not load-bearing today — it is the precondition for ever
// turning it on. The early-outs return exactly 1.0 for "no blockers in range"
// and 0.0 for "everything in range is a blocker", which DPCF reproduces only
// while its curve maps 0 -> 0 and 1 -> 1. Pinned now so that enabling the
// pyramid for DPCF later is a gate change rather than a silent correctness bug;
// the conservativeness of the fully-shadowed test would still need re-deriving,
// because DPCF does not use the PCF loop's per-tap reference bias.
TEST(DpcfShaderContract, CurvePreservesEndpointsSoThePyramidStaysExact)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty());

    // The fold is what guarantees it: 1 - |2p-1| is 0 at BOTH ends, any power of
    // 0 is 0, and the unfold puts it back on the endpoint it came from.
    EXPECT_NE(src.find("float GE_DpcfCurve("), std::string::npos);
    EXPECT_NE(src.find("sign("), std::string::npos)
        << "the fold about 0.5 needs the sign to unfold onto the correct side";
}

TEST(DpcfShaderContract, IsAdditionalToPcssRatherThanAReplacement)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty());

    // DPCF approximates contact hardening; PCSS derives a physical penumbra from
    // the light's angular size. They are different points on the cost/quality
    // curve, so the PCSS path must survive DPCF landing.
    EXPECT_NE(src.find("GE_BlockerSearch"), std::string::npos)
        << "PCSS keeps its blocker search — DPCF is an additional quality, not a replacement";
}

TEST(ShadowReceiverPlaneContract, CapturesDerivativesBeforeDivergentReceiverBranches)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty());
    const auto sampler = src.find("float GE_SampleSceneShadow(");
    const auto derivativeX = src.find("GE_DFDX(posWS)", sampler);
    const auto derivativeY = src.find("GE_DFDY(posWS)", sampler);
    const auto receiveGate = src.find("if (ge_ReceiveShadows", sampler);
    ASSERT_NE(derivativeX, std::string::npos);
    ASSERT_NE(derivativeY, std::string::npos);
    ASSERT_NE(receiveGate, std::string::npos);
    EXPECT_LT(derivativeX, receiveGate);
    EXPECT_LT(derivativeY, receiveGate);
    const auto cascade = src.find("float GE_SampleCascade(");
    ASSERT_NE(cascade, std::string::npos);
    EXPECT_EQ(src.substr(cascade, sampler - cascade).find("dFdx("), std::string::npos);
    EXPECT_EQ(src.substr(cascade, sampler - cascade).find("dFdy("), std::string::npos);
    EXPECT_EQ(src.substr(cascade, sampler - cascade).find("GE_DFDX("), std::string::npos);
    EXPECT_EQ(src.substr(cascade, sampler - cascade).find("GE_DFDY("), std::string::npos);
}

// A receiver with Receive Shadows off is lit in every mode: the gate returns before the split into the modes and
// before every read of the terrain's own term, so a terrain with Receive Shadows off shows no shadow, its own included.
TEST(ReceiveShadowsContract, OffReturnsLitBeforeTheTerrainsOwnShadow)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto sampler = src.find("float GE_SampleSceneShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const auto end = src.find("\n}\n", sampler);
    ASSERT_NE(end, std::string::npos);
    // Matched on tokens with the whitespace removed, so reformatting the shader does not fail this.
    const std::string body = std::regex_replace(src.substr(sampler, end - sampler), std::regex(R"(\s+)"), "");
    const auto gate = body.find("if(ge_ReceiveShadows<0.5)return1.0;");
    ASSERT_NE(gate, std::string::npos) << "the receive gate must return lit";
    const auto firstTerrainRead = body.find("GE_TerrainShadow(");
    ASSERT_NE(firstTerrainRead, std::string::npos);
    EXPECT_LT(gate, firstTerrainRead) << "Receive Shadows off must hide the terrain's own shadow too";
    const auto modeSplit = body.find("#ifdefGE_RT_SHADOW_MASK_ENABLED", gate);
    ASSERT_NE(modeSplit, std::string::npos) << "the gate must come before the split into the modes";
    EXPECT_EQ(body.substr(gate, modeSplit - gate).find('#'), std::string::npos)
        << "the gate must be outside every conditional block, so it covers every mode";
}

// PCSS leaves as lit only through the pyramid's proof that no tap of any kernel
// up to the cap is occluded. A blocker search that finds nothing sizes the
// minimum kernel and the filter decides; it is not a way out as lit.
TEST(PcssLitExitContract, LitOnlyFromTheKernelProof)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto pcss = src.find("if (quality == 3 && int(ge_shadowDebug.y) != 0)");
    ASSERT_NE(pcss, std::string::npos);
    const auto poisson = src.find("if (quality == 2)", pcss);
    ASSERT_NE(poisson, std::string::npos);
    const std::string block = src.substr(pcss, poisson - pcss);
    // Any spelling of a constant-one return: 1, 1.0, 1.0f, with any spacing.
    const std::regex litReturn(R"(return\s+1(\.0*)?f?\s*;)");
    std::vector<size_t> litReturns;
    for (auto it = std::sregex_iterator(block.begin(), block.end(), litReturn);
         it != std::sregex_iterator(); ++it)
        litReturns.push_back(static_cast<size_t>(it->position()));
    ASSERT_EQ(litReturns.size(), 1u) << "one lit return in the PCSS path";
    const auto litVerdict = block.rfind("if (verdict == kPcssQueryLit)", litReturns[0]);
    ASSERT_NE(litVerdict, std::string::npos) << "the lit return follows the pyramid's lit verdict";
    EXPECT_EQ(block.find("return", litVerdict), litReturns[0]);
    // The one shadowed return follows the pyramid's shadowed verdict.
    const std::regex zeroReturn(R"(return\s+0(\.0*)?f?\s*;)");
    std::smatch zero;
    ASSERT_TRUE(std::regex_search(block, zero, zeroReturn)) << "a shadowed return in the PCSS path";
    EXPECT_EQ(std::distance(std::sregex_iterator(block.begin(), block.end(), zeroReturn), std::sregex_iterator()), 1);
    const auto shadowed = block.rfind("if (verdict == kPcssQueryShadowed)", static_cast<size_t>(zero.position()));
    ASSERT_NE(shadowed, std::string::npos) << "the shadowed return follows the pyramid's shadowed verdict";
    EXPECT_EQ(block.find("return", shadowed), static_cast<size_t>(zero.position()));
    // The verdict comes only from the pyramid query.
    const std::regex assignment(R"(verdict\s*=\s*([A-Za-z_]+))");
    for (auto it = std::sregex_iterator(block.begin(), block.end(), assignment); it != std::sregex_iterator(); ++it)
        EXPECT_TRUE((*it)[1] == "kPcssQueryUndecided" || (*it)[1] == "GE_PcssQueryVerdict") << it->str();
    const auto search = block.find("GE_BlockerSearch(");
    ASSERT_NE(search, std::string::npos);
    EXPECT_GT(search, litReturns[0]) << "the search runs only once every proof failed";
    // The search a pixel quad shares runs where today's search runs: after both early returns.
    const auto quadSearch = block.find("GE_QuadSearchAverageBlocker(");
    ASSERT_NE(quadSearch, std::string::npos);
    EXPECT_GT(quadSearch, litReturns[0]) << "a lane with the lit verdict runs none of the shared search";
    EXPECT_GT(quadSearch, static_cast<size_t>(zero.position()))
        << "a lane with the shadowed verdict runs none of the shared search";

    // A query is lit only through the kernel proof.
    const std::string decisions = ShadowPcssDecisionsSource();
    const auto verdictStart = decisions.find("int GE_PcssQueryVerdict(");
    ASSERT_NE(verdictStart, std::string::npos);
    const std::string verdict = decisions.substr(verdictStart, decisions.find("\n}", verdictStart) - verdictStart);
    const auto proof = verdict.find("GE_PcssKernelProvesLit(");
    const auto lit = verdict.find("return kPcssQueryLit;");
    ASSERT_NE(proof, std::string::npos);
    ASSERT_NE(lit, std::string::npos);
    EXPECT_GT(lit, proof) << "the lit verdict follows the kernel proof";
    EXPECT_EQ(verdict.find("return kPcssQueryLit;", lit + 1), std::string::npos) << "one lit verdict";
}

TEST(PcssLitExitContract, BlockerSetupFollowsBothExitsAndSharesTheFilterRotation)
{
    const std::string src = std::regex_replace(ShadowSamplingSource(), std::regex(R"(\s+)"), "");
    const auto cascade = src.find("floatGE_SampleCascade(");
    const auto quality = src.find("if(quality==4)", cascade);
    const auto pcss = src.find("if(quality==3&&", quality);
    const auto end = src.find("if(quality==2)", pcss);
    ASSERT_NE(end, std::string::npos);
    EXPECT_GE(src.find("GE_PoissonRotation(", cascade), quality);

    const std::string path = src.substr(pcss, end - pcss);
    const auto full = path.find("ge_lastPcssBranch=kPcssBranchFullPath;");
    ASSERT_NE(full, std::string::npos);
    const auto rotation = path.find("sc=GE_PoissonRotation(screenPos,shadowUV,vec2(shadowSize))");
    ASSERT_NE(rotation, std::string::npos);
    EXPECT_GT(rotation, full);
    const auto searchDepth = path.find("floatsearchDepthWorld=");
    ASSERT_NE(searchDepth, std::string::npos);
    EXPECT_GT(searchDepth, full);
    EXPECT_EQ(path.find("GE_PoissonRotation("), path.rfind("GE_PoissonRotation("));
    EXPECT_NE(path.find("GE_BlockerSearch(shadowUV,refDepth,rpBias,rawSource,sc,shadowSize,", rotation),
              std::string::npos);
    const auto lanes = path.find("uintlanes=GE_QuadSearchLanes(uint(cascadeIdx));", rotation);
    ASSERT_NE(lanes, std::string::npos);
    EXPECT_NE(path.find("searchTexels<=pcfCapTexels+(kPcssPyramidQueryMargin-1.0)"), std::string::npos);
    EXPECT_NE(path.find("boolminimum=GE_QuadSearchAtMinimum(lanes,covered,mmKernel.y,refDepth,depthSpanWorld,"
                        "tanHalfAngle,worldPerTexel,effectiveCapWorld);"
                        "floatavgBlocker=GE_QuadSearchAverageBlocker(lanes,sc,rawSource,shadowSize,shadowUV,"
                        "refDepth,rpBias,searchTexels,minimum?0:searchTaps);", lanes),
              std::string::npos);
    EXPECT_NE(path.find("GE_VogelDisk(i,filterTaps,sc)", rotation), std::string::npos);
}

// The shared search reads the same raw depth as the per-pixel path and includes only active lanes on its cascade.
TEST(PcssLitExitContract, QuadSearchSharesOnlyOneCascadeAtThePcssRotation)
{
    const std::regex space(R"(\s+)");
    const std::string src = std::regex_replace(ShadowSamplingSource(), space, "");
    const std::string quad = std::regex_replace(ShadowQuadSearchSource(), space, "");
    ASSERT_FALSE(quad.empty());
    EXPECT_NE(src.find("GE_QuadSearchDepth(intdepthSource,ivec2texel){returnGE_PcssRawDepth(depthSource,texel);}"),
              std::string::npos);
    EXPECT_NE(quad.find("GE_QuadSearchLanes(uintsearchKey){"
                        "returnGE_QuadSearchLanesAmong(searchKey,GE_QuadActiveLanes());}"),
              std::string::npos);
}

// ShadowPcssDecisionTest checks the early-out against the full filter through
// the probe, so the probe makes the PCSS branch's own exit calls: the same shared
// decisions, in the same order, with the same arguments.
TEST(PcssLitExitContract, ProbeMakesTheSameExitCallsAsTheBranch)
{
    const std::string src = ShadowSamplingSource();
    const std::string probe = ShadowPcssProbeSource();
    ASSERT_FALSE(src.empty());
    ASSERT_FALSE(probe.empty());
    const auto pcss = src.find("if (quality == 3 && int(ge_shadowDebug.y) != 0)");
    ASSERT_NE(pcss, std::string::npos);
    const auto search = src.find("GE_BlockerSearch(", pcss);
    ASSERT_NE(search, std::string::npos);
    const auto earlyOut = probe.find("int EarlyOut(");
    ASSERT_NE(earlyOut, std::string::npos);
    // The probe's query margin is a field parameter; the branch's is the constant.
    const std::string probeExits = std::regex_replace(probe.substr(earlyOut, probe.find("\n}", earlyOut) - earlyOut),
                                                      std::regex(R"(f\.queryMargin)"), "kPcssPyramidQueryMargin");
    const std::vector<std::string> branchCalls = PcssExitCalls(src.substr(pcss, search - pcss));
    EXPECT_EQ(PcssExitCalls(probeExits), branchCalls);
    EXPECT_EQ(std::count_if(branchCalls.begin(), branchCalls.end(),
                            [](const std::string& c) { return c.rfind("GE_PcssQueryVerdict(", 0) == 0; }),
              1)
        << "one pyramid query, one verdict";
}

// The lit proof is safe only over the widest kernel the filter can pick, so the
// pyramid is queried at the kernel cap, not at the (possibly narrower) bounded
// search radius.
TEST(PcssLitExitContract, PyramidIsQueriedAtTheKernelCap)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty());
    const std::string flat = std::regex_replace(src, std::regex(R"(\s+)"), " ");
    EXPECT_NE(flat.find("GE_PcssPyramidMinMax(shadowUV, shadowSize, pyramidIdx, pyramidLevels, "
                        "pyramidBaseShift, pcfCapTexels)"),
              std::string::npos);
    EXPECT_EQ(flat.find("pyramidBaseShift, searchTexels)"), std::string::npos)
        << "the pyramid queried at the search radius proves nothing about the kernel";
}

// The pyramid's level count is sized on the CPU from the kernel cap and the
// query margin, so the shader's constants and the CPU's must agree or the lit
// proof's query can outgrow the pyramid.
TEST(PcssLitExitContract, CpuMirrorsOfTheQueryConstantsMatchTheShader)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty());
    const auto constant = [&src](const char* name) -> double
    {
        std::smatch m;
        const std::regex re(std::string("const float ") + name + R"(\s*=\s*([0-9.]+)\s*;)");
        if (!std::regex_search(src, m, re))
            return -1.0;
        return std::stod(m[1].str());
    };
    EXPECT_DOUBLE_EQ(constant("kPcssPyramidQueryMargin"),
                     static_cast<double>(GameEngine::Engine::Renderer::ShadowMinMaxPyramid::kQueryMarginTexels));
    EXPECT_DOUBLE_EQ(constant("kPcssMaxPenumbraWorldAuto"),
                     static_cast<double>(GameEngine::Engine::Renderer::kPcssMaxPenumbraWorldAuto));
}

// ── Distance fade (MaxShadowDistance) ──
//
// ShadowSettingsEffect promises that directional shadows fade out at
// MaxShadowDistance. Every directional term goes through one band,
// GE_ShadowDistanceFade, whose falloff
// ShadowFilterComputeTest.DistanceFadeEndsShadowsSmoothlyAtMaxShadowDistance
// pins on the GPU. A cascade term that skips it returns its full value up to the
// distance and fully lit past it: coverage then ends on a hard line that moves
// with the camera, and only the contact term fades.

TEST(ShadowDistanceFadeContract, CascadeTermFadesBeforeMaxShadowDistance)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto sampler = src.find("float GE_SampleSceneShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const auto cascadePath = src.find("int numCascades = int(ge_shadowParams.z);", sampler);
    ASSERT_NE(cascadePath, std::string::npos);
    const auto contact =
        src.find("shadow = GE_ScreenSpaceShadow(shadow, linearDepth, screenPos);", cascadePath);
    ASSERT_NE(contact, std::string::npos);
    const std::string cascade = src.substr(cascadePath, contact - cascadePath);

    const auto fade = cascade.find("GE_ShadowDistanceFade(linearDepth, ge_shadowParams.w, ge_shadowFilterParams.y)");
    EXPECT_NE(fade, std::string::npos) << "the cascade term must fade before MaxShadowDistance";
    // The cascade factor reaches the fade through the join with the terrain's
    // term (GE_JoinTerrainAfterFade, pinned on the GPU by
    // ShadowFilterComputeTest.DistanceFadeEndsTheCascadeTermAndLeavesTheTerrainTerm).
    const auto join = cascade.find(
        "shadow = GE_JoinTerrainAfterFade(shadow, GE_TerrainShadow(posWS, maxPenumbraWorld), linearDepth, ge_shadowParams.w, ge_shadowFilterParams.y)");
    EXPECT_NE(join, std::string::npos) << "the fade must reach the cascade shadow factor";
    // After the cross-cascade blend, so the fade applies to the blended value
    // when the band reaches back into the previous cascade.
    const auto blend = cascade.find("mix(nextShadow, shadow, cascadeWeight)");
    ASSERT_NE(blend, std::string::npos);
    EXPECT_LT(blend, fade);
    EXPECT_LT(blend, join);
    // Glass transmittance is directional shadowing too; it must not outlive the
    // occlusion it tints.
    EXPECT_NE(cascade.find("mix(tintSample.rgb, vec3(1.0), distanceFade)"), std::string::npos)
        << "the glass tint must fade with the cascade term";
    EXPECT_NE(cascade.find("tintSample.a * (1.0 - distanceFade)"), std::string::npos)
        << "the caustic dapple's glass presence must fade with the cascade term";
}

TEST(ShadowDistanceFadeContract, ContactTermSharesTheCascadeBand)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto contact = src.find("float GE_ScreenSpaceShadow(");
    const auto sampler = src.find("float GE_SampleSceneShadow(");
    ASSERT_NE(contact, std::string::npos);
    ASSERT_NE(sampler, std::string::npos);
    ASSERT_LT(contact, sampler);
    const std::string contactTerm = src.substr(contact, sampler - contact);
    EXPECT_NE(contactTerm.find("GE_ShadowDistanceFade(linearDepth, ge_shadowParams.w, ge_shadowFilterParams.y)"),
              std::string::npos)
        << "the contact term must fade over the same band as the cascades";
    // The fade must reach the stored result, not only be computed.
    EXPECT_NE(contactTerm.find("ge_lastContactShadowResult = mix(visibility, 1.0, fade)"),
              std::string::npos)
        << "the contact term's stored result must fade with the cascades";
    // One definition of the band: a second literal drifts from the first.
    EXPECT_EQ(src.find("ge_shadowParams.w * 0.9"), std::string::npos)
        << "the fade band must come from GE_ShadowDistanceFade only";
}

// ── The receive inputs of a surface lit along the view ray ──
//
// A move along the view ray and a lift toward the light move only the point that reads the cascades and the tint.
// Both default to 0 and are read only under `#ifdef GE_LIT_ALONG_RAY`.

namespace
{
std::string AdapterForwardSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/Adapters/adapter_forward.glsl";
    return StripLineComments(ReadTextFile(path));
#endif
}

// The innermost preprocessor condition that holds at `offset` in `source`, prefixed with "#else " in an else branch.
std::string InnermostCondition(const std::string& source, std::size_t offset)
{
    std::vector<std::string> conditions;
    std::istringstream lines(source.substr(0, offset));
    std::string line;
    while (std::getline(lines, line))
    {
        const std::size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] != '#')
            continue;
        std::string directive = line.substr(first);
        directive.erase(directive.find_last_not_of(" \t\r") + 1);
        if (directive.rfind("#if", 0) == 0)
            conditions.push_back(directive);
        else if (directive.rfind("#el", 0) == 0 && !conditions.empty())
            conditions.back() = "#else " + conditions.back();
        else if (directive.rfind("#endif", 0) == 0 && !conditions.empty())
            conditions.pop_back();
    }
    return conditions.empty() ? std::string{} : conditions.back();
}
} // namespace

TEST(ShadowReceiveInputsContract, OnlySurfacesLitAlongTheRayReadTheInputsAndTheirDefaultsAreNeutral)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(src.find("float ge_shadowReceiverLift = 0.0;"), std::string::npos) << "the default is no lift";
    EXPECT_NE(src.find("vec3 ge_shadowReceiverOffset = vec3(0.0);"), std::string::npos) << "the default is no move";
    EXPECT_NE(src.find("float ge_shadowReceiverDepthScale = 1.0;"), std::string::npos)
        << "the default reads at the shaded point's depth";
    EXPECT_EQ(src.find("ge_shadowReceiverSelf"), std::string::npos) << "the shared receive has no self term";
    EXPECT_EQ(src.find("GE_JoinSelfAndTerrainAfterFade"), std::string::npos) << "the shared receive has no self join";
    const std::regex input(R"(ge_shadowReceiver(Lift|Offset|DepthScale)\b)");
    std::size_t reads = 0;
    for (auto it = std::sregex_iterator(src.begin(), src.end(), input); it != std::sregex_iterator(); ++it, ++reads)
    {
        const std::size_t at = static_cast<std::size_t>(it->position());
        const std::size_t lineStart = src.rfind('\n', at) + 1;
        EXPECT_EQ(InnermostCondition(src, at), "#ifdef GE_LIT_ALONG_RAY")
            << src.substr(lineStart, src.find('\n', at) - lineStart);
    }
    EXPECT_GE(reads, 7u) << "three declarations, the lift's two reads, the move's one and the depth scale's one";
}

// The forward adapter hands the surface's receiver to the shadow receive after it moves vPosRel to the shaded point: the
// lift as it is, the move along the view ray as a world offset away from the eye (viewDirWS points to the eye) and the
// moved point's view depth as a ratio to the shaded point's.
TEST(ShadowReceiveInputsContract, TheForwardAdapterHandsTheSurfacesReceiverToTheShadowReceive)
{
    const std::string adapter = AdapterForwardSource();
    ASSERT_FALSE(adapter.empty()) << "adapter_forward.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto shaded = adapter.find("vPosRel -= si.viewDirWS * so.depthOffset;");
    const auto lift = adapter.find("ge_shadowReceiverLift = so.shadowReceiverLift;");
    const auto offset = adapter.find("ge_shadowReceiverOffset = -si.viewDirWS * so.shadowReceiverAlongRay;");
    // View depth is linear along a ray from the eye: the moved receiver's depth is the shaded point's times this ratio.
    const auto depthScale = adapter.find("ge_shadowReceiverDepthScale = 1.0 + so.shadowReceiverAlongRay / "
                                         "max(length(eyeRel - vPosRel), 1e-4);");
    ASSERT_NE(shaded, std::string::npos);
    ASSERT_NE(lift, std::string::npos) << "the adapter does not hand the lift over";
    ASSERT_NE(offset, std::string::npos) << "the adapter does not hand the move along the view ray over";
    ASSERT_NE(depthScale, std::string::npos) << "the adapter does not hand the moved receiver's depth over";
    for (const std::size_t at : {lift, offset, depthScale})
    {
        EXPECT_LT(shaded, at);
        EXPECT_EQ(InnermostCondition(adapter, at), "#ifdef HAS_SHADOWS");
    }
}

// Every pass takes the sun's shadow from GE_SampleShadow, so the volumetric clouds' shadow multiplies there, at the
// shaded point. A receiver that takes no shadow takes the clouds' neither.
TEST(CloudShadowContract, TheSunsShadowTakesTheCloudsAtTheShadedPoint)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto sampler = src.find("float GE_SampleShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const std::string body = src.substr(sampler, src.find("\n}\n", sampler) - sampler);
    EXPECT_NE(body.find("bool receives = ge_ReceiveShadows >= 0.5"), std::string::npos);
    EXPECT_NE(body.find("receives ? GE_CloudShadow(posWS) : 1.0;"), std::string::npos);
    EXPECT_NE(body.find("return ge_lastSceneShadowResult * ge_lastCloudShadow;"), std::string::npos);
}

TEST(ShadowReceiveInputsContract, TheMovedAndLiftedReceiverReadsTheCascadesAndTheShadedPointKeepsTheRest)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto sampler = src.find("float GE_SampleSceneShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const std::string body = src.substr(sampler, src.find("bool GE_GetShadowDebugColor(", sampler) - sampler);
    const auto at = [&body](const char* text)
    {
        const auto position = body.find(text);
        EXPECT_NE(position, std::string::npos) << text;
        return position;
    };

    // The lifted receiver offsets along the light; the receiver then moves along the view ray and along the light. The
    // cascades and the tint read there.
    const auto liftedNormal = at("if (ge_shadowReceiverLift > 0.0)\n        normalWS = lightDirWS;");
    const auto normalBias = at("float normalBias = GE_ShadowNormalBiasWorld(");
    const auto offset = at("vec3 biasedPos = posWS + normalWS * normalBias;");
    const auto moved = at("biasedPos = GE_ShadowLiftAlongLight(biasedPos + ge_shadowReceiverOffset, lightDirWS, "
                          "ge_shadowReceiverLift);");
    EXPECT_LT(liftedNormal, normalBias);
    EXPECT_LT(offset, moved);
    EXPECT_LT(moved, at("GE_SampleCascade(biasedPos, cascadeIdx, screenPos, receiverDx, receiverDy)"));
    EXPECT_LT(moved, at("GE_SampleCascadeTint(biasedPos, cascadeIdx)"));

    // The moved receiver's view depth selects the cascade and its blend, as a mesh fragment's own depth does: it reads
    // inside the slice that the cascade's caster cull keeps. The fade and the terrain term keep the shaded point.
    const auto readDepth = at("float readDepth = linearDepth;\n#ifdef GE_LIT_ALONG_RAY\n    readDepth *= "
                              "ge_shadowReceiverDepthScale;\n#endif");
    const auto selection = at("int cascadeIdx = GE_ShadowCascadeAtDepth(readDepth, ge_shadowSplits, numCascades);");
    EXPECT_LT(readDepth, selection);
    EXPECT_LT(selection, at("float distToSplit = splitDist - readDepth;"));
    EXPECT_LT(at("cascadeWeight = smoothstep(0.0, 1.0, distToSplit / blendBand);"), moved);
    EXPECT_NE(body.find("float distanceFade = GE_ShadowDistanceFade(linearDepth, ge_shadowParams.w, "
                        "ge_shadowFilterParams.y);"),
              std::string::npos);
    EXPECT_EQ(body.find("GE_TerrainShadow(biasedPos"), std::string::npos) << "the terrain term reads at posWS";
    EXPECT_EQ(body.find("ge_shadowReceiverOffset", body.find('\n', moved)), std::string::npos)
        << "only the cascade read and the tint read take the moved receiver";
    EXPECT_EQ(body.find("ge_shadowReceiverOffset"), body.find("ge_shadowReceiverOffset", moved))
        << "nothing before the cascade read takes the moved receiver";

    // Every surface joins the terrain after the fade in one way, after the cascade blend and before the contact term.
    const auto blend = at("mix(nextShadow, shadow, cascadeWeight)");
    const auto gate = at("if (shadow > 0.0 || distanceFade > 0.0)");
    const auto join = at("shadow = GE_JoinTerrainAfterFade(shadow, GE_TerrainShadow(posWS, maxPenumbraWorld), "
                         "linearDepth, ge_shadowParams.w, ge_shadowFilterParams.y);");
    EXPECT_LT(blend, gate);
    EXPECT_LT(gate, join);
    EXPECT_EQ(body.find("GE_JoinTerrainAfterFade(", body.find('\n', join)), std::string::npos)
        << "one join for every surface";
    EXPECT_LT(join, at("shadow = GE_ScreenSpaceShadow(shadow, linearDepth, screenPos);"));
}

// The sun's shadow where light enters a thin surface keeps a copy of the front's cascade choice and blend, and of the
// front's gate on the terrain read. The copies must stay equal to the front's text.
TEST(SubsurfaceShadowContract, WhereLightEntersChoosesAndBlendsTheCascadesAndGatesTheTerrainAsTheFrontDoes)
{
    const std::string src = ShadowSamplingSource();
    ASSERT_FALSE(src.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    const auto bodyOf = [&src](const char* signature)
    {
        const auto start = src.find(signature);
        return start == std::string::npos ? std::string() : src.substr(start, src.find("\n}\n", start) - start);
    };
    // The copy sits one block deeper than the front, so both compare with white space collapsed.
    const std::string front = CollapseWhiteSpace(bodyOf("float GE_SampleSceneShadow("));
    const std::string enter = CollapseWhiteSpace(bodyOf("float GE_SampleShadowWhereLightEnters("));
    ASSERT_FALSE(front.empty());
    ASSERT_FALSE(enter.empty());

    // From the blend flag to the end of the blend band's block.
    const auto blendBlock = [](const std::string& body)
    {
        const auto start = body.find("bool inBlendZone = false;");
        const auto end = body.find("cascadeWeight); } }", start);
        return start == std::string::npos || end == std::string::npos ? std::string() : body.substr(start, end - start);
    };
    EXPECT_FALSE(blendBlock(front).empty());
    EXPECT_EQ(blendBlock(enter), blendBlock(front));

    const char* const shared[] = {
        "float readDepth = linearDepth;",
        "int cascadeIdx = GE_ShadowCascadeAtDepth(readDepth, ge_shadowSplits, numCascades);",
        "shadow = mix(nextShadow, shadow, cascadeWeight);",
        "distanceFade = GE_ShadowDistanceFade(linearDepth, ge_shadowParams.w, ge_shadowFilterParams.y);",
        "if (shadow > 0.0 || distanceFade > 0.0)",
        "GE_JoinTerrainAfterFade(shadow, ",
    };
    std::size_t previous = 0;
    for (const char* line : shared)
    {
        EXPECT_NE(front.find(line), std::string::npos) << "the front: " << line;
        const auto at = enter.find(line);
        EXPECT_NE(at, std::string::npos) << "the copy: " << line;
        if (at != std::string::npos)
        {
            EXPECT_LE(previous, at) << "the copy's order: " << line;
            previous = at;
        }
    }
}

// Point and spot lights read the light through at the entry point, with the normal toward the light. A far form takes
// each light's front shadow and reads no entry point.
TEST(SubsurfaceShadowContract, PointAndSpotLightsReadWhereLightEntersAndAFarFormTakesTheFrontsShadow)
{
    const std::string clustered = CollapseWhiteSpace(ClusteredLightingSource());
    const std::string adapter = CollapseWhiteSpace(AdapterForwardSource());
    ASSERT_FALSE(clustered.empty() || adapter.empty());
    for (const char* line : {"vec3 enterPos = GE_WhereLightEnters(posRel, so.geometricNormalWS);",
                             "through *= GE_SamplePointShadow(lp, lightIdx, enterPos, -so.geometricNormalWS);",
                             "through *= GE_SampleSpotShadow(lp, lightIdx, enterPos, -so.geometricNormalWS);",
                             "through *= localShadow;", "dirThrough *= ge_lastSceneShadowResult;"})
        EXPECT_NE(clustered.find(line), std::string::npos) << line;
    EXPECT_NE(adapter.find("sunThrough *= ge_lastSceneShadowResult;"), std::string::npos);
}

// An area light reads the light through, summed over its samples, at the entry point with the normal toward the light.
// A far form takes the light's front shadow and reads no entry point.
TEST(SubsurfaceShadowContract, AreaLightsReadWhereLightEntersAndAFarFormTakesTheFrontsShadow)
{
    const std::string clustered = CollapseWhiteSpace(ClusteredLightingSource());
    ASSERT_FALSE(clustered.empty());
    for (const char* line : {"vec3 areaThrough = ge_lastAreaLightThrough;",
                             "areaThrough *= GE_SampleAreaShadow(lp, lightIdx, enterPos, -so.geometricNormalWS);",
                             "areaThrough *= areaShadow;", "totalLight += areaThrough;"})
        EXPECT_NE(clustered.find(line), std::string::npos) << line;
}

// ── Cross-cascade blend band ──
//
// A receiver this close before its cascade's far split also samples the next
// cascade. A band with a world-unit floor (3 m) outgrew every cascade at viewer
// scale, where SDSM fits cascades a few tenths of a metre deep: the finer
// cascade never won and most of the screen evaluated the filter twice. The
// band is a fraction of each cascade's own range, on the GPU and in the
// receiver fit's CPU mirror alike.

TEST(CascadeBlendBandContract, BandIsTheShaderFractionOfEachCascadeRangeWithNoFloor)
{
    const std::string blend = ShadowCascadeBlendSource();
    ASSERT_FALSE(blend.empty()) << "shadow_cascade_blend.glsl not found via GE_RENDERER_REPO_ROOT";
    std::smatch m;
    ASSERT_TRUE(std::regex_search(blend, m, std::regex(R"(const float kCascadeBlendFraction\s*=\s*([0-9.]+)\s*;)")));
    const float fraction = std::stof(m[1].str());
    ASSERT_GT(fraction, 0.0f);
    ASSERT_LT(fraction, 1.0f) << "a band as long as the cascade leaves the finer cascade nothing";
    EXPECT_NE(blend.find("return cascadeRange * kCascadeBlendFraction;"), std::string::npos);
    const std::string sampling = ShadowSamplingSource();
    EXPECT_NE(sampling.find("float blendBand = GE_CascadeBlendBand(cascadeRange);"), std::string::npos)
        << "the cascade lookup must take its band from GE_CascadeBlendBand";

    // SDSM splits at a viewer-scale pose (a scene a few metres across seen
    // from about 2 m) and the fitted splits without SDSM at the same pose.
    using GameEngine::Engine::Renderer::CascadeFrameData;
    using GameEngine::Engine::Renderer::ShadowMapRenderFeature;
    for (const auto& splits : {std::vector<float>{1.231f, 1.474f, 1.751f, 2.068f},
                               std::vector<float>{0.456f, 1.026f, 2.230f, 6.650f}})
    {
        CascadeFrameData frame{};
        frame.NumCascades = 4;
        for (uint32_t c = 0; c < 4; ++c)
            frame.SplitDistances[c] = splits[c];
        for (uint32_t c = 0; c < 3; ++c)
        {
            const float range = splits[c] - (c == 0 ? 0.0f : splits[c - 1]);
            EXPECT_FLOAT_EQ(ShadowMapRenderFeature::CascadeBlendBand(frame, c), range * fraction)
                << "cascade " << c << " of " << splits[3] << " m";
        }
        EXPECT_EQ(ShadowMapRenderFeature::CascadeBlendBand(frame, 3), 0.0f) << "the last cascade blends into nothing";
    }
}

namespace
{

std::string ReadRepoShaderSource(const char* relativePath)
{
#ifndef GE_RENDERER_REPO_ROOT
    (void)relativePath;
    return {};
#else
    return StripLineComments(ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) / relativePath));
#endif
}

} // namespace

// Directional shadow bias uses the unperturbed geometric normal so normal maps cannot skew the sample offset.
// Diffuse, specular, and caustic lighting keep so.normalWS.
TEST(ShadowGeometricNormalContract, DirectionalShadowBiasUsesGeometricNormal)
{
    const std::string surfaceIo = ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/surface_io.glsl");
    const std::string adapter = ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Adapters/adapter_forward.glsl");
    const std::string clustered =
        ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/clustered_lighting.glsl");
    const std::string terrain = ReadRepoShaderSource("Engine/Modules/CBTTerrain/Shaders/CBT/cbt_surface.glsl");
    const std::string water = ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Water/water_shading.glsl");
    const std::string grass =
        ReadRepoShaderSource("Engine/Modules/TerrainGrass/Shaders/TerrainGrass/terrain_grass_surface.glsl");
    ASSERT_FALSE(surfaceIo.empty()) << "surface_io.glsl missing";
    ASSERT_FALSE(adapter.empty()) << "adapter_forward.glsl missing";
    ASSERT_FALSE(clustered.empty()) << "clustered_lighting.glsl missing";
    ASSERT_FALSE(terrain.empty()) << "cbt_surface.glsl missing";
    ASSERT_FALSE(water.empty()) << "water_shading.glsl missing";
    ASSERT_FALSE(grass.empty()) << "terrain_grass_surface.glsl missing";

    EXPECT_NE(surfaceIo.find("vec3 geometricNormalWS;"), std::string::npos)
        << "SurfaceOutput must declare geometricNormalWS";
    EXPECT_NE(surfaceIo.find("o.geometricNormalWS = ge_InterpolatedNormalWS;"), std::string::npos)
        << "DefaultSurfaceOutput must initialize geometricNormalWS from ge_InterpolatedNormalWS";

    EXPECT_NE(adapter.find("dot(so.geometricNormalWS, so.geometricNormalWS) > 1e-12"), std::string::npos)
        << "adapter_forward.glsl must guard zero-length geometricNormalWS before normalizing";
    EXPECT_NE(adapter.find("normalize(so.geometricNormalWS)"), std::string::npos)
        << "adapter_forward.glsl must normalize geometricNormalWS on the shading path";
    EXPECT_NE(adapter.find(": so.normalWS;"), std::string::npos)
        << "adapter_forward.glsl must fall back to so.normalWS when geometricNormalWS is zero-length";
    EXPECT_NE(adapter.find("so.geometricNormalWS = -so.geometricNormalWS;"), std::string::npos)
        << "adapter_forward.glsl must flip geometricNormalWS on back faces";
    EXPECT_EQ(adapter.find("GE_SampleShadow(vPosRel, so.normalWS,"), std::string::npos)
        << "adapter_forward.glsl must not pass so.normalWS into GE_SampleShadow";
    EXPECT_NE(adapter.find("GE_SampleShadow(vPosRel, so.geometricNormalWS, viewZ, L, gl_FragCoord.xy)"),
              std::string::npos);
    EXPECT_NE(adapter.find("GE_SampleShadow(vPosRel, so.geometricNormalWS, linearDepthRs, Lrs, gl_FragCoord.xy)"),
              std::string::npos);
    EXPECT_NE(adapter.find("GE_SampleShadow(vPosRel, so.geometricNormalWS, viewZRs, Lrs, gl_FragCoord.xy)"),
              std::string::npos);
    EXPECT_NE(adapter.find("GE_GlassCaustic(vPosRel, so.normalWS,"), std::string::npos)
        << "lighting caustic evaluation must keep so.normalWS";

    EXPECT_EQ(clustered.find("GE_SampleShadow(posRel, so.normalWS,"), std::string::npos)
        << "clustered_lighting.glsl must not pass so.normalWS into GE_SampleShadow";
    EXPECT_NE(clustered.find("GE_SampleShadow(posRel, so.geometricNormalWS, linearDepth, dirL, screenPos)"),
              std::string::npos);
    EXPECT_NE(clustered.find("max(dot(so.normalWS, V), 0.0)"), std::string::npos)
        << "clustered lighting BRDF must keep so.normalWS";
    EXPECT_NE(clustered.find("GE_GlassCaustic(posRel, so.normalWS,"), std::string::npos)
        << "clustered lighting caustic evaluation must keep so.normalWS";

    // Surfaces that compute their macro geometric normal in the fragment stage publish it explicitly.
    EXPECT_NE(terrain.find("o.geometricNormalWS = normalWS;"), std::string::npos)
        << "cbt_surface.glsl must set geometricNormalWS to the unperturbed terrain normal";
    EXPECT_NE(water.find("o.geometricNormalWS = NmacroTop;"), std::string::npos)
        << "water_shading.glsl must set geometricNormalWS to the wave normal";
    EXPECT_NE(grass.find("o.geometricNormalWS = grassNormal;"), std::string::npos)
        << "terrain_grass_surface.glsl must set geometricNormalWS to the pre-normal-map grass normal";
}

// ── One cascade selection ──
//
// The cascade cull keeps each cascade's casters for the view depths that select it
// (ShadowMapRenderFeature::CascadeReaderDepthRange). A reader that selects by another rule reads
// casters that the cull drops, so every reader selects with GE_ShadowCascadeAtDepth.

namespace
{

// True when `source` compares a depth against a split of its own: a selection rule of its own.
bool ComparesASplit(const std::string& source)
{
    return std::regex_search(source, std::regex(R"(<\s*[A-Za-z_.]*[sS]hadowSplits\s*\[)"));
}

} // namespace

TEST(CascadeSelectionContract, TheSurfaceTheGodRaysAndTheScreenSpaceMatchSelectByViewDepth)
{
    const std::string blend = ShadowCascadeBlendSource();
    const std::string sampling = ShadowSamplingSource();
    const std::string godRays = ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Ocean/ocean_god_ray_shadow.glsl");
    const std::string match =
        ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/ScreenSpaceShadows/screen_space_shadow_match.comp");
    ASSERT_FALSE(blend.empty()) << "shadow_cascade_blend.glsl missing";
    ASSERT_FALSE(sampling.empty()) << "shadow_sampling.glsl missing";
    ASSERT_FALSE(godRays.empty()) << "ocean_god_ray_shadow.glsl missing";
    ASSERT_FALSE(match.empty()) << "screen_space_shadow_match.comp missing";

    EXPECT_NE(blend.find("int GE_ShadowCascadeAtDepth(float linearDepth, vec4 splits, int count)"), std::string::npos);
    EXPECT_NE(blend.find("if (linearDepth < splits[i])"), std::string::npos);
    EXPECT_NE(sampling.find("int cascadeIdx = GE_ShadowCascadeAtDepth("), std::string::npos);
    EXPECT_NE(godRays.find("GE_ShadowCascadeAtDepth(linearDepth, ge_shadowSplits, numCascades)"), std::string::npos);
    EXPECT_NE(match.find("GE_ShadowCascadeAtDepth(linearDepth, Shadow.shadowSplits, cascades)"), std::string::npos);
    EXPECT_FALSE(ComparesASplit(sampling)) << "shadow_sampling.glsl selects by a rule of its own";
    EXPECT_FALSE(ComparesASplit(godRays)) << "ocean_god_ray_shadow.glsl selects by a rule of its own";
    EXPECT_FALSE(ComparesASplit(match)) << "screen_space_shadow_match.comp selects by a rule of its own";
}

TEST(CascadeSelectionContract, TheSprayLightsADropletFromTheCascadeThatItsViewDepthSelects)
{
    // The ocean's sun visibility starts at the cascade that the view depth selects. Only a point outside that
    // cascade's box, which lies outside the view, reads a later cascade whose box holds it.
    const std::string visibility = ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Ocean/ocean_sun_shadow.glsl");
    const std::string spray = ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Ocean/ocean_spray_gpu_sim.comp");
    ASSERT_FALSE(visibility.empty()) << "ocean_sun_shadow.glsl missing";
    ASSERT_FALSE(spray.empty()) << "ocean_spray_gpu_sim.comp missing";
    EXPECT_NE(visibility.find("float OceanSunVisibility(vec3 world, float linearDepth)"), std::string::npos);
    EXPECT_NE(visibility.find("for (int c = max(GE_ShadowCascadeAtDepth(linearDepth, shadowSplits, count), 0); "
                              "c < count; ++c)"),
              std::string::npos);
    EXPECT_FALSE(ComparesASplit(visibility)) << "ocean_sun_shadow.glsl selects by a rule of its own";
    EXPECT_NE(spray.find("OceanSunVisibility(world, (viewMatrix * vec4(world, 1)).z)"), std::string::npos)
        << "a droplet takes its view depth from the camera's view matrix";
}

TEST(CascadeSelectionContract, TheWaterShadowFieldReadsTheCascadeThatItsViewDepthSelects)
{
    // The field's parameter block carries the view depth after its frame row, on the GPU and on the CPU.
    const std::string field = ReadRepoShaderSource("Engine/Modules/Rendering/Shaders/Ocean/ocean_shadow_sim.comp");
    const std::string sim = ReadRepoShaderSource("Engine/Modules/Ocean/Source/OceanShadowSim.cpp");
    ASSERT_FALSE(field.empty()) << "ocean_shadow_sim.comp missing";
    ASSERT_FALSE(sim.empty()) << "OceanShadowSim.cpp missing";
    EXPECT_NE(field.find("OceanSunVisibility(world, dot(viewDepth.xyz, world) + viewDepth.w)"), std::string::npos);
    const size_t gpuFrame = field.find("vec4 frame;");
    const size_t gpuDepth = field.find("vec4 viewDepth;");
    const size_t gpuInputs = field.find("ShadowInput inputs[64];");
    ASSERT_NE(gpuDepth, std::string::npos);
    EXPECT_LT(gpuFrame, gpuDepth);
    EXPECT_LT(gpuDepth, gpuInputs);
    const size_t cpuFrame = sim.find("Mathematics::Vector4 Frame;");
    const size_t cpuDepth = sim.find("Mathematics::Vector4 ViewDepth;");
    const size_t cpuInputs = sim.find("ShadowInputGPU Inputs[64]");
    ASSERT_NE(cpuDepth, std::string::npos);
    EXPECT_LT(cpuFrame, cpuDepth);
    EXPECT_LT(cpuDepth, cpuInputs);
    EXPECT_NE(sim.find("u.ViewDepth = "), std::string::npos);
}
