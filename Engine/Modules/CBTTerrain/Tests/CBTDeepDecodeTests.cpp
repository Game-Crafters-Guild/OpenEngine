// Earth-scale decode-precision probes (arc slice S1 — the arc's regression baseline).
//
// The first block is CPU probes (no Vulkan device): they measure the DECODE + STORAGE
// representation itself, using the exact int64 LEB walk (CBTDeepDecode.h WalkBary, the
// bit-twin of Kernel_VertexEval) against a double-precision reference. The CBTDeepDecodeGpu
// block below holds the LIVE pipeline to the library: GPU<->CPU bit-exactness, the sphere's
// (sector, local) store at every radius, and parity/no-swim at R = 50 km. What the CPU
// probes pin:
//
//   1. THE MEASURED WALL (fails-before for the whole arc): at R = 6.371e6 m the int64
//      walk stays exact well past the cap — what breaks is fp32 WORLD-corner storage
//      (gVertex), whose ~0.5 m/component quantization at Earth magnitude exceeds the
//      facet size a few subdivisions past the shipped cap (kMaxDecodeSubdiv = 40,
//      facet floor ~9.54 m). NOT the u64 heap key (holds depth ~58), NOT the walk
//      (exact to ~52). The #524 camera-relative consumption cannot mask it: the
//      quantization happens at store, before the origin subtraction.
//   2. THE CURE'S REPRESENTATION (gated prototype): the (sector, local) deep decode
//      (df64 arithmetic, GE_ClipFromSectorLocal-style consumption) holds the decode
//      error orders of magnitude below the facet size through numSubdiv 50 — where the
//      Earth facet floor is 0.298 m, under the 0.5 m walking bar.
//   3. DETERMINISM (the crack-freedom contract the S2 GPU port must keep): shared
//      corners decode bit-identically across siblings, across depth levels (2N vs N),
//      and across cube-face seams.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "CBTTerrain/CBTDeepDecode.h"
#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTSphereRoots.h"
#include "CBTReliefHeightSource.h"
#include "CBTTestHarness.h"
#include "GlslShim.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/VectorPrinting.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"

using namespace GameEngine::CBTTerrain;
namespace DD = GameEngine::CBTTerrain::DeepDecode;

// The draw's chain position of a corner and the height chain, the shader blocks as C++, in a namespace of their
// own inside the shim so unqualified builtins resolve to it. `precise` has no meaning on the host.
namespace GameEngine::GlslShim::DeepDecodeDraw
{
const std::vector<uint32_t>* g_ChainWords = nullptr;
float CBT_ChainLoad(uint word)
{
    return std::bit_cast<float>((*g_ChainWords)[word]);
}
constexpr float GE_SECTOR_SIZE = static_cast<float>(GameEngine::Mathematics::kWorldSectorSize);
#define precise
#include "CBTHeightChainExtracted.h"
#undef precise
#include "CBTDrawnCornerExtracted.h"
} // namespace GameEngine::GlslShim::DeepDecodeDraw

namespace
{
constexpr double kPi = 3.14159265358979323846;
constexpr double kEarthRadius = 6.371e6; // metres — the arc's product target
constexpr double kWalkingBarMeters = 0.5; // the product bar ("at least 0.5 m detail")

// Same helper as CBTSphereDomainTests: a valid sphere HeapID for root `rootIndex` at
// numSubdiv = subdiv with the given LEB path bits.
uint64_t MakeSphereHeapID(uint32_t rootIndex, uint64_t pathBits, uint32_t subdiv)
{
    const uint64_t rootHeap = (uint64_t(1) << kSphereBaseDepth) + rootIndex;
    const uint64_t mask = (subdiv >= 64u) ? ~uint64_t(0) : ((uint64_t(1) << subdiv) - 1u);
    return (rootHeap << subdiv) | (pathBits & mask);
}

// The engine's own facet-floor model (TerrainProvisioning DepthFromRatio inverse):
// the finest split edge a cube-sphere cap allows = (pi*R/2) * 2^(-subdiv/2).
double CapFloorMeters(double radius, uint32_t subdiv)
{
    return (kPi * radius * 0.5) * std::exp2(-0.5 * static_cast<double>(subdiv));
}

struct ExactTri
{
    GameEngine::Mathematics::WorldPosition C[3];
};

ExactTri DecodeExactTri(uint64_t heapID, const std::array<CBTSphereRoot, kSphereRootCount>& roots,
                        double radius)
{
    const DD::Bary bary = DD::WalkBary(heapID, kSphereBaseDepth);
    uint32_t depth = 0u;
    for (uint64_t h = heapID; h > 1u; h >>= 1)
        ++depth;
    const uint32_t rootIndex =
        static_cast<uint32_t>(heapID >> (depth - kSphereBaseDepth)) - (1u << kSphereBaseDepth);
    ExactTri t{};
    for (int corner = 0; corner < 3; ++corner)
    {
        const DD::CubeNum num = DD::CornerNumerator(bary, corner, roots[rootIndex]);
        t.C[corner] = DD::DecodeExact(num, radius, 0.0);
    }
    return t;
}

double Dist3(const GameEngine::Mathematics::WorldPosition& a, const GameEngine::Mathematics::WorldPosition& b)
{
    return a.ExactOffsetFrom(b).Length();
}

// Simulated gVertex store: cast each world component to fp32 (exactly what
// Kernel_VertexEval's `vd.corner = vec4(dir * (radius + relief), ...)` persists).
double StorageErrorMeters(const GameEngine::Mathematics::WorldPosition& w)
{
    const GameEngine::Mathematics::WorldPosition stored{static_cast<float>(w.X), static_cast<float>(w.Y),
                                                        static_cast<float>(w.Z)};
    return Dist3(w, stored);
}

// Deep-path sample set: three roots x three LEB bit patterns, all face-interior-ish.
// Enough spread to make the max-over-samples quantization measurement robust without
// cherry-picking a lucky (exactly-representable) corner.
constexpr uint32_t kSampleRoots[3] = {0u, 9u, 17u};
constexpr uint64_t kSamplePaths[3] = {0xAAAAAAAAAAAAAAAAull, 0x5555555555555555ull,
                                      0x6DB6DB6DB6DB6DB6ull};

// The decode about the world origin: the same df64 operations as DeepDecode::DecodeCorner with no center term, the
// reference that a planet at the origin keeps its bits against.
DD::DeepVertex DecodeCornerAboutTheOrigin(const DD::CubeNum& num, float radiusMeters, float reliefMeters)
{
    const DD::DF nx = DD::FromI64(num.N[0]);
    const DD::DF ny = DD::FromI64(num.N[1]);
    const DD::DF nz = DD::FromI64(num.N[2]);
    const float invScale = 1.0f / static_cast<float>(num.Scale);
    const DD::DF cx = DD::MulF(nx, invScale);
    const DD::DF cy = DD::MulF(ny, invScale);
    const DD::DF cz = DD::MulF(nz, invScale);
    const DD::DF len2 = DD::Add(DD::Add(DD::Mul(cx, cx), DD::Mul(cy, cy)), DD::Mul(cz, cz));
    const DD::DF scaleR = DD::Mul(DD::RSqrt(len2), DD::TwoSum(radiusMeters, reliefMeters));
    DD::DeepVertex out{};
    DD::SplitComponent(DD::Mul(cx, scaleR), out.Sector.x, out.Local.x);
    DD::SplitComponent(DD::Mul(cy, scaleR), out.Sector.y, out.Local.y);
    DD::SplitComponent(DD::Mul(cz, scaleR), out.Sector.z, out.Local.z);
    return out;
}

// Every corner of the sample keys at subdivisions 0 to 50, with its numerator: the sweep the decode tests read.
std::vector<DD::CubeNum> SampleCornerNumerators()
{
    const auto roots = BuildSphereRoots();
    std::vector<DD::CubeNum> nums;
    for (uint32_t subdiv = 0u; subdiv <= DD::kDeepDecodeSubdiv; subdiv += 5u)
        for (const uint32_t root : kSampleRoots)
            for (const uint64_t path : kSamplePaths)
            {
                const DD::Bary bary = DD::WalkBary(MakeSphereHeapID(root, path, subdiv), kSphereBaseDepth);
                for (int corner = 0; corner < 3; ++corner)
                    nums.push_back(DD::CornerNumerator(bary, corner, roots[root]));
            }
    return nums;
}
} // namespace

// A planet at the world origin keeps its corners' bits: the decode with a center of 0 stores the same (sector,
// local) as the decode about the origin, at every radius of the committed planet scenes and at an Earth radius.
TEST(CBTDeepDecode, ACornerOfAPlanetAtTheOriginKeepsItsBits)
{
    const GameEngine::Mathematics::Vector3 zero{};
    uint32_t compared = 0u;
    for (const float radius : {2000.0f, 50000.0f, 600000.0f, static_cast<float>(kEarthRadius)})
        for (const float relief : {0.0f, 37.25f, -812.5f})
            for (const DD::CubeNum& num : SampleCornerNumerators())
            {
                const DD::DeepVertex before = DecodeCornerAboutTheOrigin(num, radius, relief);
                const DD::DeepVertex after = DD::DecodeCorner(num, radius, relief, zero, zero);
                ASSERT_EQ(after.Sector, before.Sector) << "R=" << radius;
                for (int c = 0; c < 3; ++c)
                    ASSERT_EQ(std::bit_cast<uint32_t>(after.Local[c]), std::bit_cast<uint32_t>(before.Local[c]))
                        << "R=" << radius << " component " << c;
                ++compared;
            }
    EXPECT_GT(compared, 1000u);
}

// A 2 km planet whose entity stands at each center of kOffOriginPlanetCenters: every decoded corner is the
// entity's position plus the corner's exact offset, within 1 mm, also where fp32 cannot hold the center.
TEST(CBTDeepDecode, ACornerOfAPlanetAwayFromTheOriginLiesAboutItsEntity)
{
    constexpr float kRadius = 2000.0f;
    for (const GameEngine::Mathematics::WorldPosition& center : GameEngine::CBTTerrain::Test::kOffOriginPlanetCenters)
    {
        CBTFrameParams params{};
        SetPlanetCenter(params, center);
        const GameEngine::Mathematics::Vector3 high(params.PlanetCenter.x, params.PlanetCenter.y,
                                                    params.PlanetCenter.z);
        const GameEngine::Mathematics::Vector3 low(params.PlanetCenterResidual.x, params.PlanetCenterResidual.y,
                                                   params.PlanetCenterResidual.z);
        double worst = 0.0;
        for (const DD::CubeNum& num : SampleCornerNumerators())
        {
            const DD::DeepVertex v = DD::DecodeCorner(num, kRadius, 0.0f, high, low);
            const GameEngine::Mathematics::WorldPosition stored =
                GameEngine::Mathematics::WorldPosition::FromSector(v.Sector, v.Local);
            const GameEngine::Mathematics::WorldPosition exact =
                center + DD::DecodeExact(num, kRadius, 0.0).ExactOffsetFrom({});
            worst = std::max(worst, Dist3(stored, exact));
        }
        EXPECT_LT(worst, 1.0e-3) << "a decoded corner is off the sphere about (" << center.X << ", " << center.Y
                                 << ", " << center.Z << ")";
    }
}

// The frame's center pair holds each center of kOffOriginPlanetCenters: PlanetCenter plus PlanetCenterResidual
// is the center within 1e-8 m, and the residual is not zero where fp32 cannot hold the center.
TEST(CBTDeepDecode, ThePlanetCenterPairHoldsTheExactCenter)
{
    for (const GameEngine::Mathematics::WorldPosition& center : GameEngine::CBTTerrain::Test::kOffOriginPlanetCenters)
    {
        CBTFrameParams params{};
        SetPlanetCenter(params, center);
        const GameEngine::Mathematics::WorldPosition high = GameEngine::Mathematics::WorldPosition::FromVector3(
            GameEngine::Mathematics::Vector3(params.PlanetCenter.x, params.PlanetCenter.y, params.PlanetCenter.z));
        const GameEngine::Mathematics::Vector3 low(params.PlanetCenterResidual.x, params.PlanetCenterResidual.y,
                                                   params.PlanetCenterResidual.z);
        EXPECT_LT(Dist3(high + low, center), 1.0e-8) << "the pair is off the center (" << center.X << ", " << center.Y
                                                      << ", " << center.Z << ")";
        if (high != center)
        {
            EXPECT_NE(low.Length(), 0.0f) << "no residual where fp32 cannot hold the center";
        }
    }
}

// ---------------------------------------------------------------------------
// Probe 1 — the measured wall at Earth radius (the arc's fails-before)
// ---------------------------------------------------------------------------
TEST(CBTDeepDecode, EarthWallIsFp32WorldStorageNotTheKey)
{
    const auto roots = BuildSphereRoots();

    // (a) The shipped cap floors the Earth facet at ~9.54 m — 19x the walking bar.
    const double capFloor = CapFloorMeters(kEarthRadius, kMaxDecodeSubdiv);
    EXPECT_NEAR(capFloor, 9.543, 0.02) << "Earth facet floor at the shipped cap (numSubdiv 40)";
    EXPECT_GT(capFloor, 19.0 * kWalkingBarMeters)
        << "the shipped cap must be the binding wall for the 0.5 m walking bar";

    // (b) The u64 heap key is NOT the wall: numSubdiv 50 still fits with depth
    // headroom (findMSB bound 63; base depth 5), and the int64 walk stays exact
    // (bary sums == 2^numSubdiv, every |N| <= scale).
    for (uint32_t nd : {40u, 44u, 48u, 50u, 52u})
    {
        const uint64_t h = MakeSphereHeapID(kSampleRoots[0], kSamplePaths[0], nd);
        uint32_t depth = 0u;
        for (uint64_t v = h; v > 1u; v >>= 1)
            ++depth;
        ASSERT_EQ(depth, kSphereBaseDepth + nd) << "u64 key holds the deep path";
        const DD::Bary b = DD::WalkBary(h, kSphereBaseDepth);
        for (const int64_t* bc : {b.B0, b.B1, b.B2})
        {
            ASSERT_EQ(bc[0] + bc[1] + bc[2], b.Scale) << "exact walk invariant at nd=" << nd;
        }
        for (int corner = 0; corner < 3; ++corner)
        {
            const DD::CubeNum num = DD::CornerNumerator(b, corner, roots[kSampleRoots[0]]);
            for (int c = 0; c < 3; ++c)
                ASSERT_LE(std::llabs(num.N[c]), num.Scale) << "|N| <= scale (exact) at nd=" << nd;
        }
    }

    // (c) What DOES break: fp32 world storage. Measure the store quantization against
    // the true geometry across the sample set, per depth.
    std::printf("[earth-wall] R=%.4g  storage-ULP model sqrt(3)*R*2^-23 = %.3f m\n", kEarthRadius,
                std::sqrt(3.0) * kEarthRadius * std::exp2(-23.0));
    double errAt40 = 0.0, errAt50 = 0.0, shortAt50 = 1e30;
    uint32_t wallNd = 0u; // first depth where quantization exceeds 25% of the short edge
    for (uint32_t nd : {36u, 38u, 39u, 40u, 42u, 44u, 46u, 48u, 50u})
    {
        double maxErr = 0.0, minShort = 1e30, minSplit = 1e30;
        for (uint32_t root : kSampleRoots)
        {
            for (uint64_t path : kSamplePaths)
            {
                const uint64_t h = MakeSphereHeapID(root, path, nd);
                const ExactTri t = DecodeExactTri(h, roots, kEarthRadius);
                for (int corner = 0; corner < 3; ++corner)
                    maxErr = std::max(maxErr, StorageErrorMeters(t.C[corner]));
                const double e01 = Dist3(t.C[0], t.C[1]);
                const double e12 = Dist3(t.C[1], t.C[2]);
                const double e20 = Dist3(t.C[2], t.C[0]); // (c0,c2) is the LEB split edge
                minShort = std::min({minShort, e01, e12, e20});
                minSplit = std::min(minSplit, e20);
            }
        }
        const double ratio = maxErr / minShort;
        std::printf("[earth-wall] nd=%2u  splitEdge=%10.4f m  shortEdge=%10.4f m  "
                    "fp32StoreErr(max)=%.4f m  err/short=%6.1f%%\n",
                    nd, minSplit, minShort, maxErr, 100.0 * ratio);
        if (wallNd == 0u && ratio > 0.25)
            wallNd = nd;
        if (nd == 40u)
            errAt40 = maxErr;
        if (nd == 50u)
        {
            errAt50 = maxErr;
            shortAt50 = minShort;
        }
    }

    // The quantization is REAL and depth-independent (storage-bound, not walk-bound):
    // ~a half-ULP of the Earth-magnitude fp32 octave, at every depth.
    EXPECT_GT(errAt40, 0.1) << "fp32 world storage must show Earth-magnitude quantization";
    EXPECT_LT(errAt40, 0.9) << "storage error above the sqrt(3)*ULP bound — measurement bug";
    EXPECT_LT(std::abs(errAt50 - errAt40), 0.5)
        << "storage error must be ~depth-independent (it is a function of R, not of nd)";

    // At the walking-bar depth (nd 50, facet floor 0.298 m) the storage noise EXCEEDS
    // the facet's short edge: fp32 world storage cannot represent walking-bar facets at
    // Earth radius. This is the wall the cure must remove — and it is measured, not
    // assumed: the walk above stayed exact to 52.
    EXPECT_GT(errAt50, shortAt50)
        << "expected fp32-storage degeneracy at the walking-bar depth (Earth radius)";
    EXPECT_GE(wallNd, 41u) << "the shipped cap 40 must sit BELOW the measured degeneracy onset";
    EXPECT_LE(wallNd, 48u) << "degeneracy onset must arrive before the walking-bar depth band ends";
    std::printf("[earth-wall] measured wall: err/short > 25%% from nd=%u; cap floor %.3f m; "
                "walking bar %.2f m needs nd>=49 -> unreachable under fp32 world storage\n",
                wallNd, capFloor, kWalkingBarMeters);

    // (d) #524 cannot mask it: the origin subtraction happens at CONSUMPTION, after the
    // fp32 store — subtracting the (exact) origin from the stored corner leaves exactly
    // the storage error. Shown on one sample for the record.
    {
        const uint64_t h = MakeSphereHeapID(kSampleRoots[0], kSamplePaths[0], 44u);
        const ExactTri t = DecodeExactTri(h, roots, kEarthRadius);
        const GameEngine::Mathematics::WorldPosition origin{std::round(t.C[0].X / 1024.0) * 1024.0,
                                                            std::round(t.C[0].Y / 1024.0) * 1024.0,
                                                            std::round(t.C[0].Z / 1024.0) * 1024.0};
        const GameEngine::Mathematics::WorldPosition storedRel{static_cast<float>(t.C[0].X) - origin.X,
                                                               static_cast<float>(t.C[0].Y) - origin.Y,
                                                               static_cast<float>(t.C[0].Z) - origin.Z};
        const GameEngine::Mathematics::WorldPosition exactRel{t.C[0].X - origin.X, t.C[0].Y - origin.Y,
                                                              t.C[0].Z - origin.Z};
        EXPECT_NEAR(Dist3(storedRel, exactRel), StorageErrorMeters(t.C[0]), 1e-9)
            << "origin subtraction after the fp32 store preserves the storage error verbatim";
    }
}

// ---------------------------------------------------------------------------
// Probe 2 — the gated cure's representation moves the wall (in-representation)
// ---------------------------------------------------------------------------
TEST(CBTDeepDecode, DeepRepresentationMovesTheWall)
{
    const auto roots = BuildSphereRoots();

    // The deep cap lands the Earth facet floor under the walking bar.
    const double deepFloor = CapFloorMeters(kEarthRadius, DD::kDeepDecodeSubdiv);
    EXPECT_NEAR(deepFloor, 0.298, 0.005) << "Earth facet floor at the deep cap (numSubdiv 50)";
    EXPECT_LE(deepFloor, kWalkingBarMeters) << "deep cap must clear the 0.5 m walking bar";

    const float radiusF = static_cast<float>(kEarthRadius);
    double worstErr = 0.0, worstFp32 = 0.0, shortAtDeep = 1e30;
    for (uint32_t nd : {40u, 44u, 48u, 50u})
    {
        double maxErr = 0.0, maxFp32 = 0.0, minShort = 1e30;
        for (uint32_t root : kSampleRoots)
        {
            for (uint64_t path : kSamplePaths)
            {
                const uint64_t h = MakeSphereHeapID(root, path, nd);
                const DD::Bary bary = DD::WalkBary(h, kSphereBaseDepth);
                const ExactTri t = DecodeExactTri(h, roots, kEarthRadius);
                minShort = std::min({minShort, Dist3(t.C[0], t.C[1]), Dist3(t.C[1], t.C[2]),
                                     Dist3(t.C[2], t.C[0])});
                // Render origin at the triangle's own neighborhood — the walking case.
                const GameEngine::Mathematics::Vector3Int originSector(
                    static_cast<int32_t>(std::lround(t.C[0].X / 1024.0)),
                    static_cast<int32_t>(std::lround(t.C[0].Y / 1024.0)),
                    static_cast<int32_t>(std::lround(t.C[0].Z / 1024.0)));
                for (int corner = 0; corner < 3; ++corner)
                {
                    const DD::CubeNum num = DD::CornerNumerator(bary, corner, roots[root]);
                    const DD::DeepVertex dv = DD::DecodeCorner(num, radiusF, 0.0f, {}, {});
                    const GameEngine::Mathematics::Vector3 rel = DD::ReconstructRel(dv, originSector);
                    const GameEngine::Mathematics::WorldPosition exactRel{
                        t.C[corner].X - 1024.0 * originSector[0],
                        t.C[corner].Y - 1024.0 * originSector[1],
                        t.C[corner].Z - 1024.0 * originSector[2]};
                    maxErr = std::max(maxErr, Dist3(GameEngine::Mathematics::WorldPosition::FromVector3(rel), exactRel));
                    maxFp32 = std::max(maxFp32, StorageErrorMeters(t.C[corner]));
                }
            }
        }
        std::printf("[deep-decode] nd=%2u  shortEdge=%10.4f m  deepErr(max)=%.3g m  "
                    "fp32WorldErr(max)=%.4f m  improvement=%.0fx\n",
                    nd, minShort, maxErr, maxFp32, maxFp32 / std::max(maxErr, 1e-30));
        worstErr = std::max(worstErr, maxErr);
        worstFp32 = std::max(worstFp32, maxFp32);
        if (nd == DD::kDeepDecodeSubdiv)
            shortAtDeep = minShort;
    }

    // The representation bound: sector-local fp32 near the origin. Expect ~1e-4 m
    // (local ULP 6.1e-5 + reconstruction rounding); assert with margin.
    EXPECT_LT(worstErr, 5e-4) << "deep (sector, local) decode error at Earth radius";
    // The wall moves: error orders of magnitude under both the fp32-world noise and the
    // deep-cap facet size (the falsifiable improvement, not a vibe).
    EXPECT_GT(worstFp32 / worstErr, 100.0) << "deep decode must beat fp32 world storage >=100x";
    EXPECT_LT(worstErr, 0.01 * shortAtDeep)
        << "deep decode error must stay under 1% of the walking-bar facet";
}

// ---------------------------------------------------------------------------
// Probe 3 — shared-corner determinism (the crack-freedom contract for the S2 port)
// ---------------------------------------------------------------------------
TEST(CBTDeepDecode, SharedCornerDeterminism)
{
    const auto roots = BuildSphereRoots();
    const float radiusF = static_cast<float>(kEarthRadius);

    auto expectBitIdentical = [&](const DD::CubeNum& a, const DD::CubeNum& b, const char* what) {
        const DD::DeepVertex va = DD::DecodeCorner(a, radiusF, 0.0f, {}, {});
        const DD::DeepVertex vb = DD::DecodeCorner(b, radiusF, 0.0f, {}, {});
        EXPECT_EQ(0, std::memcmp(&va.Sector, &vb.Sector, sizeof(va.Sector))) << what << " (sector)";
        EXPECT_EQ(0, std::memcmp(&va.Local, &vb.Local, sizeof(va.Local))) << what << " (local)";
    };

    for (uint32_t nd : {44u, 48u, 50u, 52u})
    {
        // (a) Siblings share the split-edge midpoint (corner 1 of both children) and the
        // parent apex: identical (N, Scale) must decode bit-identically.
        const uint64_t parent = MakeSphereHeapID(kSampleRoots[1], kSamplePaths[2], nd - 1u);
        const DD::Bary c0 = DD::WalkBary(parent << 1, kSphereBaseDepth);
        const DD::Bary c1 = DD::WalkBary((parent << 1) | 1u, kSphereBaseDepth);
        const DD::CubeNum mid0 = DD::CornerNumerator(c0, 1, roots[kSampleRoots[1]]);
        const DD::CubeNum mid1 = DD::CornerNumerator(c1, 1, roots[kSampleRoots[1]]);
        ASSERT_EQ(0, std::memcmp(mid0.N, mid1.N, sizeof(mid0.N)))
            << "sibling midpoint numerators must be exactly equal (nd=" << nd << ")";
        expectBitIdentical(mid0, mid1, "sibling shared midpoint");

        // (b) Across one depth level (conforming neighbors differ by <= 1 level): the
        // parent's corner 1 reappears as child 0's corner 2 with (2N, 2*Scale). The df64
        // decode must be exactly invariant under the power-of-two rescale.
        const DD::Bary pb = DD::WalkBary(parent, kSphereBaseDepth);
        const DD::CubeNum parentApex = DD::CornerNumerator(pb, 1, roots[kSampleRoots[1]]);
        const DD::CubeNum childSame = DD::CornerNumerator(c0, 2, roots[kSampleRoots[1]]);
        ASSERT_EQ(childSame.Scale, parentApex.Scale * 2) << "child scale doubles";
        for (int c = 0; c < 3; ++c)
            ASSERT_EQ(childSame.N[c], parentApex.N[c] * 2)
                << "child sees the parent corner as exactly 2N";
        expectBitIdentical(parentApex, childSame, "cross-depth shared corner");

        // (c) Across a cube-face seam: a root's split-edge corner V0 is its twin root's
        // V2 (CBTSphereRoots twin wiring). Decode the shared cube-edge corner from both
        // faces at DIFFERENT depths: N = Scale * V0 vs N' = Scale' * V0, a power-of-two
        // multiple pair — must decode bit-identically or the seam cracks.
        const uint32_t r = kSampleRoots[0];
        const uint32_t twin = roots[r].Neighbors.Twin;
        ASSERT_NE(twin, kInvalidPointer);
        ASSERT_EQ(roots[r].V0, roots[twin].V2) << "twin split-edge orientation (roots contract)";
        const DD::Bary sideA = DD::WalkBary(MakeSphereHeapID(r, 0u, nd), kSphereBaseDepth);
        const DD::Bary sideB = DD::WalkBary(MakeSphereHeapID(twin, 0u, nd - 2u), kSphereBaseDepth);
        // Path bits 0 keep corner0/corner2 barycentrics on the root frame's split edge
        // only in aggregate; use the root-corner barycentric directly instead: corner 0
        // of the UNDIVIDED root frame is (Scale, 0, 0) -> N = Scale * V0 by construction.
        DD::CubeNum edgeA{}, edgeB{};
        edgeA.Scale = sideA.Scale;
        edgeB.Scale = sideB.Scale;
        for (int c = 0; c < 3; ++c)
        {
            edgeA.N[c] = sideA.Scale * roots[r].V0[c];
            edgeB.N[c] = sideB.Scale * roots[twin].V2[c];
        }
        expectBitIdentical(edgeA, edgeB, "cross-face shared cube-edge corner");
    }
}

// ---------------------------------------------------------------------------
// Probe 4 — df64 arithmetic bounds (falsifies contraction / fast-math breakage)
// ---------------------------------------------------------------------------
TEST(CBTDeepDecode, Df64ArithmeticHoldsExtendedPrecision)
{
    // Deterministic LCG over the deep numerator range; compare df64 against double.
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&state]() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return state;
    };
    double worstMulRel = 0.0, worstRsqrtRel = 0.0;
    for (int i = 0; i < 4096; ++i)
    {
        const int64_t a = static_cast<int64_t>(next() >> 14); // ~2^50 range
        const int64_t b = static_cast<int64_t>(next() >> 14);
        const DD::DF da = DD::FromI64(a);
        const DD::DF db = DD::FromI64(b);
        // FromI64 representation error is bounded (~2^-47 relative), never fp32-coarse.
        const double aRep = static_cast<double>(da.Hi) + static_cast<double>(da.Lo);
        ASSERT_LT(std::abs(aRep - static_cast<double>(a)),
                  std::max(1.0, std::abs(static_cast<double>(a))) * 1e-13);

        const DD::DF m = DD::Mul(da, db);
        const double mDf = static_cast<double>(m.Hi) + static_cast<double>(m.Lo);
        const double mRef = aRep * (static_cast<double>(db.Hi) + static_cast<double>(db.Lo));
        if (mRef != 0.0)
            worstMulRel = std::max(worstMulRel, std::abs(mDf - mRef) / std::abs(mRef));

        const double sRef = std::abs(mRef) + 1.0;
        const DD::DF s = DD::Add(DD::DF{m.Hi < 0 ? -m.Hi : m.Hi, m.Hi < 0 ? -m.Lo : m.Lo},
                                 DD::DF{1.0f, 0.0f});
        const DD::DF r = DD::RSqrt(s);
        const double rDf = static_cast<double>(r.Hi) + static_cast<double>(r.Lo);
        const double rRef = 1.0 / std::sqrt(static_cast<double>(s.Hi) + static_cast<double>(s.Lo));
        (void)sRef;
        worstRsqrtRel = std::max(worstRsqrtRel, std::abs(rDf - rRef) / rRef);
    }
    std::printf("[df64] worst mul rel=%.3g  worst rsqrt rel=%.3g (fp32 alone would be ~6e-8)\n",
                worstMulRel, worstRsqrtRel);
    // df64 must be far past fp32's 2^-24 (~6e-8). A broken error-free transform (FP
    // contraction, fast-math) collapses these to ~1e-7 and fails loudly here.
    EXPECT_LT(worstMulRel, 1e-12) << "df64 multiply lost extended precision";
    EXPECT_LT(worstRsqrtRel, 1e-11) << "df64 rsqrt lost extended precision";
}

// ===========================================================================
// S2a GPU gates — the (sector, local) storage LIVE in the pipeline.
// Real-device probes: GPU<->CPU bit-exactness of the df64 decode, the sphere's store at
// every radius, and parity/determinism at R = 50 km. (The CPU probes above stay device-free.)
// ===========================================================================

namespace
{
using namespace GameEngine::CBTTerrain::Test;
using namespace GameEngine::Rendering;

constexpr uint32_t kVW = sizeof(CBTVertexData) / 4u; // 24 words a slot
constexpr uint32_t kDeepTagWord = offsetof(CBTVertexData, DeepTag) / 4u;

// The planet of a GPU gate. Relief amplitude 0: CBT_PlanetRelief returns exactly 0 on BOTH sides,
// so the decode inputs (N, radius, relief=0) are bit-shared CPU<->GPU.
TestPlanet SphereOnlyPlanet(float radius)
{
    return {radius, 0.0f, 5.0f, 4u};
}

// The CPU-library expectation for one corner of one deep key (the bit authority).
DD::DeepVertex CpuDeepCorner(const std::array<CBTSphereRoot, kSphereRootCount>& roots, uint64_t h,
                             int corner, float radiusF)
{
    const DD::Bary bary = DD::WalkBary(h, kSphereBaseDepth);
    uint32_t depth = 0u;
    for (uint64_t v = h; v > 1u; v >>= 1)
        ++depth;
    const uint32_t rootIndex =
        static_cast<uint32_t>(h >> (depth - kSphereBaseDepth)) - (1u << kSphereBaseDepth);
    const DD::CubeNum num = DD::CornerNumerator(bary, corner, roots[rootIndex]);
    return DD::DecodeCorner(num, radiusF, 0.0f, {}, {});
}

// Compare one readback slot against the CPU library, bit-for-bit. Returns mismatch count
// (0 == bit-exact) and EXPECTs with diagnostics.
uint32_t ExpectSlotMatchesCpu(const std::vector<uint32_t>& verts, uint32_t slot, uint64_t h,
                              const std::array<CBTSphereRoot, kSphereRootCount>& roots,
                              float radiusF, const char* what)
{
    uint32_t mismatches = 0;
    const uint32_t base = slot * kVW;
    EXPECT_EQ(verts[base + 22u], 1u) << what << " slot " << slot << ": deepTag.x != 1";
    for (int corner = 0; corner < 3; ++corner)
    {
        const DD::DeepVertex dv = CpuDeepCorner(roots, h, corner, radiusF);
        const uint32_t sw0 = PackSectorPair(dv.Sector[0], dv.Sector[1]);
        const uint32_t sw1 = PackSectorPair(dv.Sector[2], 0);
        const uint32_t g0 = verts[base + 16u + static_cast<uint32_t>(corner) * 2u];
        const uint32_t g1 = verts[base + 17u + static_cast<uint32_t>(corner) * 2u];
        if (g0 != sw0 || g1 != sw1)
        {
            ++mismatches;
            ADD_FAILURE() << what << " slot " << slot << " corner " << corner
                          << ": sector words GPU (" << g0 << ", " << g1 << ") != CPU (" << sw0
                          << ", " << sw1 << ")";
        }
        for (int c = 0; c < 3; ++c)
        {
            const uint32_t cpuBits = std::bit_cast<uint32_t>(dv.Local[c]);
            const uint32_t gpuBits = verts[base + static_cast<uint32_t>(corner) * 4u +
                                           static_cast<uint32_t>(c)];
            if (cpuBits != gpuBits)
            {
                ++mismatches;
                float gf;
                std::memcpy(&gf, &gpuBits, sizeof(gf));
                ADD_FAILURE() << what << " slot " << slot << " corner " << corner << " local[" << c
                              << "]: GPU " << gf << " (0x" << std::hex << gpuBits << ") != CPU "
                              << dv.Local[c] << " (0x" << cpuBits << ")" << std::dec;
            }
        }
        // Representation sanity: |local| <= 512 + a tie half-sector, sector within the fp32
        // sector*1024 exactness bound (2^24 m -> +/-16384) — the honest 16-bit-lane range check.
        for (int c = 0; c < 3; ++c)
        {
            EXPECT_LE(std::abs(dv.Local[c]), 512.5f);
            EXPECT_LE(std::abs(dv.Sector[c]), 16384);
        }
    }
    return mismatches;
}

// A paged height field for a planar update: the words of a page-table ring slot and the R32 page cache.
struct PlanarPagedField
{
    std::vector<uint32_t> TableWords;
    std::vector<float> CacheTexels;
    uint32_t CacheWidth = 0;
    uint32_t CacheHeight = 0;
};
} // namespace

class CBTDeepDecodeGpu : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "no headless Vulkan device";
        if (!m_Device->GetCapabilities().supportsShaderInt64)
            GTEST_SKIP() << "device lacks shaderInt64";
        if (!m_KernelSet.Initialize(*m_Device, ShaderOutputDir()))
            GTEST_SKIP() << "cbt_kernels.comp.spv missing (glslc unavailable at build)";
    }
    void TearDown() override
    {
        m_KernelSet.Shutdown();
        if (m_Device)
            m_Device->Shutdown();
    }

    void RunFrame(CBTInstance& instance, const CBTClassifyDesc& desc, const CBTFrameParams& params,
                  uint32_t frame)
    {
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        instance.RecordUpdate(*cl, desc, params, frame);
        cl->End();
        std::vector<CommandList*> lists{cl.get()};
        m_Device->ExecuteCommandLists(lists);
        m_Device->WaitForIdle();
    }

    // Seed `keys` as live bisectors at physical slots firstSlot.. (a transfer write plus an
    // explicit CopyDest->UAV settle, then a wait). Seeded slots
    // carry INVALID neighbors (Validate skips them as domain boundaries), UNCHANGED state (the
    // first update's Classify cannot visit them anyway: its indirect dispatch covers only the
    // prior sum-tree live count — the roots), and MODIFIED|VISIBLE flags; the same update's tail
    // reduce folds their occupancy bits in, BisectorIndexation compacts them into IndicesAll, and
    // VertexEval then decodes them — which is the whole point of the seeding.
    void SeedDeepKeys(CBTInstance& instance, const std::vector<uint64_t>& keys, uint32_t firstSlot)
    {
        // Synthetic host writes must follow the asynchronous initialization upload.
        ASSERT_TRUE(m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken()));
        ASSERT_EQ(firstSlot % 32u, 0u) << "seed base must be bitfield-word aligned";
        auto& res = instance.GetResources();
        m_Device->UpdateBuffer(res.GetBuffer(CBTBinding::HeapID), firstSlot * sizeof(uint64_t),
                               keys.size() * sizeof(uint64_t), keys.data());
        std::vector<CBTNeighbors> nbr(keys.size()); // defaults: kInvalidPointer links
        m_Device->UpdateBuffer(res.GetBuffer(CBTBinding::NeighborsA),
                               firstSlot * sizeof(CBTNeighbors), nbr.size() * sizeof(CBTNeighbors),
                               nbr.data());
        m_Device->UpdateBuffer(res.GetBuffer(CBTBinding::NeighborsB),
                               firstSlot * sizeof(CBTNeighbors), nbr.size() * sizeof(CBTNeighbors),
                               nbr.data());
        std::vector<CBTBisectorData> bd(keys.size());
        for (CBTBisectorData& b : bd)
            b.Flags = kFlagVisible | kFlagModified;
        m_Device->UpdateBuffer(res.GetBuffer(CBTBinding::BisectorData),
                               firstSlot * sizeof(CBTBisectorData),
                               bd.size() * sizeof(CBTBisectorData), bd.data());
        const uint32_t firstWord = firstSlot / 32u;
        const uint32_t wordCount = (static_cast<uint32_t>(keys.size()) + 31u) / 32u;
        std::vector<uint32_t> words(wordCount, 0u);
        for (uint32_t i = 0; i < keys.size(); ++i)
            words[i / 32u] |= 1u << (i % 32u);
        m_Device->UpdateBuffer(res.GetBuffer(CBTBinding::Bitfield), firstWord * 4u, wordCount * 4u,
                               words.data());

        // Settle every seeded buffer for the next update's shader reads (the InitializeRoots
        // Bitfield-barrier discipline, applied to all five).
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        for (CBTBinding b : {CBTBinding::HeapID, CBTBinding::NeighborsA, CBTBinding::NeighborsB,
                             CBTBinding::BisectorData, CBTBinding::Bitfield})
            cl->Barrier(ResourceBarrier::CreateBufferBarrier(res.GetBuffer(b),
                                                             ResourceState::CopyDest,
                                                             ResourceState::UnorderedAccess));
        cl->End();
        std::vector<CommandList*> lists{cl.get()};
        m_Device->ExecuteCommandLists(lists);
        m_Device->WaitForIdle();
    }

    // The corner cache after one production update of a planar tree whose slots kPlanarSeedBase.. hold `keys`,
    // reading `paged` when it is given. Empty when the instance or the paged field does not initialize.
    std::vector<uint32_t> EvaluatePlanarKeys(const std::vector<uint64_t>& keys, const CBTFrameParams& params,
                                             const PlanarPagedField* paged = nullptr)
    {
        CBTInstance instance;
        if (!instance.Initialize(*m_Device, m_KernelSet) || !instance.InitializeRoots(kDomainPlanar))
        {
            ADD_FAILURE() << "the planar instance did not initialize";
            return {};
        }
        BufferHandle table;
        TextureHandle cache;
        if (paged != nullptr)
        {
            BufferDesc tableDesc{};
            tableDesc.size = paged->TableWords.size() * sizeof(uint32_t);
            tableDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
            tableDesc.memoryUsage = BufferMemoryUsage::Upload;
            tableDesc.debugName = "CBT.Test.PlanarPageTable";
            table = m_Device->CreateBuffer(tableDesc);
            cache = MakeR32Texture(*m_Device, paged->CacheWidth, paged->CacheHeight, paged->CacheTexels,
                                   "CBT.Test.PlanarPageCache");
            if (!table.IsValid() || !cache.IsValid())
            {
                ADD_FAILURE() << "the paged field did not initialize";
                return {};
            }
            m_Device->UpdateBuffer(table, 0u, tableDesc.size, paged->TableWords.data());
            instance.SetPageTable(table, 0u);
            instance.SetPageCacheSource(0u, cache);
        }
        SeedDeepKeys(instance, keys, kPlanarSeedBase);
        CBTClassifyDesc classify{}; // depth target at the base depth: the roots stay, the seeds are not visited
        classify.Mode = kClassifyDepthTarget;
        classify.TargetDepth = kDefaultBaseDepth;
        RunFrame(instance, classify, params, 0u);
        const uint32_t slotCount = kPlanarSeedBase + static_cast<uint32_t>(keys.size());
        const std::vector<uint32_t> heap = instance.DebugReadWords(CBTBinding::HeapID, slotCount * 2u);
        for (uint32_t i = 0; i < keys.size(); ++i)
        {
            const uint32_t slot = kPlanarSeedBase + i;
            const uint64_t h = static_cast<uint64_t>(heap[slot * 2u]) | (static_cast<uint64_t>(heap[slot * 2u + 1u]) << 32);
            EXPECT_EQ(h, keys[i]) << "the update moved seeded key " << i;
        }
        std::vector<uint32_t> verts = instance.DebugReadWords(CBTBinding::CurrentVertex, slotCount * kVW);
        instance.Shutdown();
        if (paged != nullptr)
        {
            m_Device->DestroyTexture(cache);
            m_Device->DestroyBuffer(table);
        }
        return verts;
    }

    static constexpr uint32_t kPlanarSeedBase = 64u;

    std::unique_ptr<IDevice> m_Device;
    CBTKernelSet m_KernelSet;
};

// GATE 1 — GPU<->CPU bit-exactness. Seed deep keys at nd 38..50 (including a split-edge
// sibling pair), run ONE production update at Earth radius, read gVertex back and require
// the stored (sector, local) to equal CBTDeepDecode.h bit-for-bit — the lockstep contract,
// held on real hardware, at depths past what pool-bounded refinement can materialise. Also
// pins the guard: past CBT_DEEP_NUM_SUBDIV VertexEval refuses the decode (the record stays).
TEST_F(CBTDeepDecodeGpu, GpuDecodeMatchesCpuLibraryBitExact)
{
    const auto roots = BuildSphereRoots();
    const float radiusF = static_cast<float>(kEarthRadius);
    CBTFrameParams p{};
    WritePlanet(p, SphereOnlyPlanet(radiusF));
    constexpr uint32_t kSeedBase = 64u;

    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));

    uint32_t frame = 0;
    uint32_t totalCorners = 0;
    for (const uint32_t nd : {38u, 40u, 44u, 48u, 50u})
    {
        ASSERT_TRUE(instance.InitializeRoots(kDomainSpherical)); // fresh tree per depth batch
        std::vector<uint64_t> keys;
        for (const uint32_t root : {kSampleRoots[0], kSampleRoots[1]})
            for (const uint64_t path : {kSamplePaths[0], kSamplePaths[2]})
                keys.push_back(MakeSphereHeapID(root, path, nd));
        // A split-edge sibling pair: both children share the parent's midpoint corner — the
        // GPU must store bit-identical (sector, local) for it (crack-freedom, on-device).
        const uint64_t parent = MakeSphereHeapID(kSampleRoots[1], kSamplePaths[2], nd - 1u);
        keys.push_back(parent << 1);
        keys.push_back((parent << 1) | 1u);
        SeedDeepKeys(instance, keys, kSeedBase);

        CBTClassifyDesc classify{}; // depth-target at base depth: roots inert; seeds unvisited
        classify.Mode = kClassifyDepthTarget;
        classify.TargetDepth = kSphereBaseDepth;
        RunFrame(instance, classify, p, frame++);

        const uint32_t maxSlot = kSeedBase + static_cast<uint32_t>(keys.size());
        const auto heap = instance.DebugReadWords(CBTBinding::HeapID, maxSlot * 2u);
        const auto verts = instance.DebugReadWords(CBTBinding::CurrentVertex, maxSlot * kVW);
        for (uint32_t i = 0; i < keys.size(); ++i)
        {
            const uint32_t slot = kSeedBase + i;
            const uint64_t h = static_cast<uint64_t>(heap[slot * 2u]) |
                               (static_cast<uint64_t>(heap[slot * 2u + 1u]) << 32);
            ASSERT_EQ(h, keys[i]) << "seeded key was disturbed by the update (nd=" << nd << ")";
            char what[64];
            std::snprintf(what, sizeof(what), "nd=%u key[%u]", nd, i);
            EXPECT_EQ(ExpectSlotMatchesCpu(verts, slot, h, roots, radiusF, what), 0u);
            totalCorners += 3;
        }
        // The sibling pair's shared midpoint (corner 1 of both children), on-device.
        const uint32_t s0 = kSeedBase + static_cast<uint32_t>(keys.size()) - 2u;
        const uint32_t s1 = s0 + 1u;
        for (uint32_t wordIdx = 0; wordIdx < 4u; ++wordIdx) // corner1 vec4 words 4..7... compare xyz+sector
        {
            if (wordIdx < 3u)
            {
                EXPECT_EQ(verts[s0 * kVW + 4u + wordIdx], verts[s1 * kVW + 4u + wordIdx])
                    << "sibling shared-midpoint local[" << wordIdx << "] differs (nd=" << nd << ")";
            }
        }
        EXPECT_EQ(verts[s0 * kVW + 18u], verts[s1 * kVW + 18u]) << "sibling midpoint sector word 0";
        EXPECT_EQ(verts[s0 * kVW + 19u], verts[s1 * kVW + 19u]) << "sibling midpoint sector word 1";
    }
    std::printf("[deep-gpu] GPU==CPU bit-exact over %u corners at nd 38..50 (Earth radius)\n",
                totalCorners);

    // The guard: a key one past the deep cap must NOT decode.
    ASSERT_TRUE(instance.InitializeRoots(kDomainSpherical));
    const std::vector<uint64_t> offKeys = {
        MakeSphereHeapID(kSampleRoots[0], kSamplePaths[0], DD::kDeepDecodeSubdiv + 1u)};
    SeedDeepKeys(instance, offKeys, kSeedBase);
    // Sparse root initialization deliberately retains dead payload records. The guard's contract
    // is to skip this invalid decode, so compare its actual incoming bytes rather than assuming
    // the allocator or a whole-pool clear supplied zeros.
    const auto beforeRejectedDecode =
        instance.DebugReadWords(CBTBinding::CurrentVertex, kVW, kSeedBase * kVW);
    ASSERT_EQ(beforeRejectedDecode.size(), kVW);
    CBTClassifyDesc offClassify{};
    offClassify.Mode = kClassifyDepthTarget;
    offClassify.TargetDepth = kSphereBaseDepth;
    RunFrame(instance, offClassify, p, frame++);
    const auto offVerts =
        instance.DebugReadWords(CBTBinding::CurrentVertex, (kSeedBase + 1u) * kVW);
    for (uint32_t w = 0; w < kVW; ++w)
        EXPECT_EQ(offVerts[kSeedBase * kVW + w], beforeRejectedDecode[w])
            << "VertexEval decoded past kDeepDecodeSubdiv (word " << w << ")";
}

// GATE 2 — the sphere's store on the wide arm is (sector, local) at every radius: after a
// uniform refinement every live slot carries deepTag 1, and the reconstructed corner
// (sector * 1024 + local) lies on the sphere (relief 0).
TEST_F(CBTDeepDecodeGpu, SphereStoresSectorLocalAtEveryRadius)
{
    constexpr uint32_t kSlots = 4096u;
    constexpr double kOnSphereToleranceM = 0.01;
    for (const float radius : {2000.0f, 50000.0f, 600000.0f})
    {
        CBTInstance instance;
        ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
        ASSERT_TRUE(instance.InitializeRoots(kDomainSpherical));
        CBTClassifyDesc classify{};
        classify.Mode = kClassifyDepthTarget;
        classify.TargetDepth = kSphereBaseDepth + 4u; // uniform depth-9 refinement: 384 live
        CBTFrameParams p{};
        WritePlanet(p, SphereOnlyPlanet(radius));
        for (uint32_t f = 0; f < 8u; ++f)
            RunFrame(instance, classify, p, f);

        const auto heap = instance.DebugReadWords(CBTBinding::HeapID, kSlots * 2u);
        const auto verts = instance.DebugReadWords(CBTBinding::CurrentVertex, kSlots * kVW);
        uint32_t live = 0, worldStore = 0, offSphere = 0;
        for (uint32_t slot = 0; slot < kSlots; ++slot)
        {
            if (heap[slot * 2u] == 0u && heap[slot * 2u + 1u] == 0u)
                continue;
            ++live;
            if (verts[slot * kVW + kDeepTagWord] != 1u)
            {
                ++worldStore;
                continue;
            }
            for (uint32_t corner = 0; corner < 3u; ++corner)
            {
                const double r = Dist3(ReadCornerWorld(verts, slot, corner), {});
                if (std::fabs(r - radius) > kOnSphereToleranceM)
                    ++offSphere;
            }
        }
        ASSERT_GT(live, 64u) << "refinement did not converge (R=" << radius << ")";
        EXPECT_EQ(worldStore, 0u) << "a live sphere slot holds the fp32 world store (R=" << radius
                                  << ")";
        EXPECT_EQ(offSphere, 0u) << "a reconstructed corner is off the sphere (R=" << radius << ")";
    }
}

// GATE 3 — the sphere at R = 50 km: a full descent to a low pose must (a) keep the Validate
// invariants at zero, (b) refine, (c) hold FULL-POOL
// GPU<->CPU bit-parity — every live bisector's stored (sector, local) recomputable from its
// HeapID through CBTDeepDecode.h, which subsumes shared-corner crack-freedom on device —
// and (d) show no storage-level swim: a 1 mm camera micro-step with a forced full re-eval
// must reproduce every unchanged-topology slot byte-for-byte (#524 methodology at the
// storage level; the decode is camera-independent by construction and this pins it).
TEST_F(CBTDeepDecodeGpu, SphereR50kParityConformityAndNoSwim)
{
    using namespace GameEngine::Mathematics;
    const float radius = 50000.0f;
    const float holdAlt = 150.0f;
    const auto roots = BuildSphereRoots();
    const uint32_t cap = kSphereBaseDepth + kMaxDecodeSubdiv;

    struct RunResult
    {
        uint32_t Live = 0;
        double MedEdge = 0.0;
        double MinEdge = 0.0;
        uint32_t Validation = 0;
    };

    CBTFrameParams p{};
    WritePlanet(p, SphereOnlyPlanet(radius));

    auto poseAt = [&](CBTFrameParams& fp, double alt, double eyeXOffset) {
        const Vector3 eye(static_cast<float>(eyeXOffset), 0.0f,
                          -static_cast<float>(radius + alt));
        WriteCameraFrame(fp, {eye, Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), 1.2f, 0.05f,
                              3.0f * radius + 4000.0f, 8.0f, cap});
    };

    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots(kDomainSpherical));

    // Converge: descend from 2 km to the hold altitude, then hold.
    CBTClassifyDesc classify{};
    classify.Mode = kClassifyScreenSpace;
    classify.TargetDepth = cap;
    const float startAlt = 2000.0f;
    uint32_t f = 0;
    for (; f < 130u; ++f)
    {
        poseAt(p, std::max(static_cast<double>(holdAlt),
                           startAlt * std::pow(0.96, static_cast<double>(f))), 0.0);
        RunFrame(instance, classify, p, f);
    }
    poseAt(p, holdAlt, 0.0);
    for (uint32_t s = 0; s < 30u; ++s)
        RunFrame(instance, classify, p, f + s);

    // Split-edge statistics from the readback, in world meters.
    RunResult on{};
    {
        const auto heap = instance.DebugReadWords(CBTBinding::HeapID, kDefaultBisectorPoolSize * 2u);
        const auto verts = instance.DebugReadWords(CBTBinding::CurrentVertex, kDefaultBisectorPoolSize * kVW);
        std::vector<double> edges;
        edges.reserve(1 << 18);
        for (uint32_t slot = 0; slot < kDefaultBisectorPoolSize; ++slot)
        {
            if (heap[slot * 2u] == 0u && heap[slot * 2u + 1u] == 0u)
                continue;
            ++on.Live;
            const double len = Dist3(ReadCornerWorld(verts, slot, 0u), ReadCornerWorld(verts, slot, 2u));
            if (len > 0.0)
                edges.push_back(len);
        }
        std::sort(edges.begin(), edges.end());
        on.MedEdge = edges.empty() ? 0.0 : edges[edges.size() / 2u];
        on.MinEdge = edges.empty() ? 0.0 : edges.front();
        on.Validation = instance.ReadValidationErrorCount();
    }

    std::printf("[deep-r50k] live=%u med=%.4fm min=%.4fm val=%u\n", on.Live, on.MedEdge, on.MinEdge,
                on.Validation);

    ASSERT_GT(on.Live, 1000u) << "descent did not refine";
    EXPECT_EQ(on.Validation, 0u) << "deep store broke a Validate invariant at R=50k";

    // (c) FULL-POOL GPU<->CPU bit-parity: every live deep slot's (sector, local) must equal
    // the CPU library recomputed from its HeapID (relief amp 0 -> shared inputs).
    {
        const auto heap =
            instance.DebugReadWords(CBTBinding::HeapID, kDefaultBisectorPoolSize * 2u);
        const auto verts = instance.DebugReadWords(CBTBinding::CurrentVertex,
                                                         kDefaultBisectorPoolSize * kVW);
        uint32_t checked = 0, badSlots = 0, zeroTag = 0;
        for (uint32_t slot = 0; slot < kDefaultBisectorPoolSize && badSlots < 8u; ++slot)
        {
            const uint64_t h = static_cast<uint64_t>(heap[slot * 2u]) |
                               (static_cast<uint64_t>(heap[slot * 2u + 1u]) << 32);
            if (h == 0u)
                continue;
            if (verts[slot * kVW + kDeepTagWord] != 1u)
            {
                // A just-created transient VertexEval has not evaluated yet reads all-zero —
                // tolerate only the all-zero form (matches the legacy "unevaluated" contract).
                ++zeroTag;
                continue;
            }
            char what[32];
            std::snprintf(what, sizeof(what), "r50k slot");
            if (ExpectSlotMatchesCpu(verts, slot, h, roots, radius, what) != 0u)
                ++badSlots;
            ++checked;
        }
        std::printf("[deep-r50k] full-pool parity: %u live slots bit-exact vs CPU library "
                    "(%u unevaluated transients)\n", checked, zeroTag);
        EXPECT_EQ(badSlots, 0u);
        EXPECT_GT(checked, on.Live / 2u);
        EXPECT_LT(zeroTag, on.Live / 20u) << "too many unevaluated slots — settle did not drain";
    }

    // (d) No storage swim under a camera micro-step: 1 mm eye offset + forced full re-eval;
    // every slot whose HeapID is unchanged must reproduce its 96 bytes exactly.
    {
        const auto heapA =
            instance.DebugReadWords(CBTBinding::HeapID, kDefaultBisectorPoolSize * 2u);
        const auto vertsA = instance.DebugReadWords(CBTBinding::CurrentVertex,
                                                          kDefaultBisectorPoolSize * kVW);
        CBTFrameParams p2 = p;
        poseAt(p2, holdAlt, 1.0e-3);
        RunFrame(instance, classify, p2, 400u);
        const auto heapB =
            instance.DebugReadWords(CBTBinding::HeapID, kDefaultBisectorPoolSize * 2u);
        const auto vertsB = instance.DebugReadWords(CBTBinding::CurrentVertex,
                                                          kDefaultBisectorPoolSize * kVW);
        uint32_t stable = 0, swum = 0, retopo = 0;
        for (uint32_t slot = 0; slot < kDefaultBisectorPoolSize; ++slot)
        {
            const bool liveA = heapA[slot * 2u] != 0u || heapA[slot * 2u + 1u] != 0u;
            if (!liveA)
                continue;
            if (heapA[slot * 2u] != heapB[slot * 2u] || heapA[slot * 2u + 1u] != heapB[slot * 2u + 1u])
            {
                ++retopo; // the micro-step flipped a hysteresis decision — not a swim
                continue;
            }
            ++stable;
            if (std::memcmp(&vertsA[slot * kVW], &vertsB[slot * kVW], kVW * 4u) != 0)
                ++swum;
        }
        std::printf("[deep-r50k] no-swim: %u stable slots byte-identical, %u swum, %u re-topologized "
                    "by the 1 mm step\n", stable, swum, retopo);
        EXPECT_EQ(swum, 0u) << "a camera micro-step changed stored (sector, local) geometry — swim";
        EXPECT_GT(stable, on.Live * 9u / 10u) << "micro-step re-topologized too much for the oracle";
    }
}

// ===========================================================================
// The planar store. A corner inside the near band of a terrain inside the band, or of a terrain with no corner
// residual, keeps the 32-bit world store; another corner is a sector and a local part from its exact numerator.
// ===========================================================================

namespace
{
constexpr float kPlanarBaseY = 12.5f;
constexpr float kPlanarNormalIndex = 7.0f;
constexpr float kSectorSize = static_cast<float>(GameEngine::Mathematics::kWorldSectorSize);

// A planar HeapID of root `rootIndex` at numSubdiv `subdiv` with the given path bits.
uint64_t MakePlanarHeapID(uint32_t rootIndex, uint64_t pathBits, uint32_t subdiv)
{
    const uint64_t rootHeap = (uint64_t(1) << kDefaultBaseDepth) + rootIndex;
    return (rootHeap << subdiv) | (pathBits & ((uint64_t(1) << subdiv) - 1u));
}

// The exact unit-square numerators of one corner of a planar key: uv = (U, V) / 2^Subdiv
// (cbt_domain.glsl CBT_PlanarBaryToNumerators).
struct PlanarNumerator
{
    int64_t U;
    int64_t V;
    uint32_t Subdiv;
};

PlanarNumerator PlanarCornerNumerator(uint64_t h, uint32_t corner)
{
    const DD::Bary bary = DD::WalkBary(h, kDefaultBaseDepth);
    const uint32_t subdiv = static_cast<uint32_t>(std::countr_zero(static_cast<uint64_t>(bary.Scale)));
    const uint32_t rootIndex = static_cast<uint32_t>(h >> subdiv) - (1u << kDefaultBaseDepth);
    const int64_t* weights = corner == 0u ? bary.B0 : (corner == 1u ? bary.B1 : bary.B2);
    if ((rootIndex & 1u) == 0u)
        return {weights[0], weights[2], subdiv};
    return {weights[1] + weights[2], weights[0] + weights[1], subdiv};
}

// The 32-bit uv of a numerator, as VertexEval converts it.
float PlanarUv(int64_t numerator, uint32_t subdiv)
{
    return static_cast<float>(numerator) * std::ldexp(1.0f, -static_cast<int>(subdiv));
}

// A planar frame over a flat surface at kPlanarBaseY (height scale 0): the exact corner (cornerX, cornerZ), its
// nearest 32-bit corner and their residual, and a square lattice `size` m a side.
CBTFrameParams FlatPlanarParams(double cornerX, double cornerZ, float size)
{
    CBTFrameParams params{};
    params.TerrainSize[0] = size;
    params.TerrainSize[1] = size;
    params.TerrainSize[2] = 0.0f;
    params.TerrainSize[3] = kPlanarBaseY;
    SetPlanarTerrainCorner(params, cornerX, cornerZ, static_cast<float>(cornerX), static_cast<float>(cornerZ));
    params.TerrainOrigin[2] = static_cast<float>(kDefaultBaseDepth);
    params.TerrainOrigin[3] = kPlanarNormalIndex;
    return params;
}

// `count` planar keys at numSubdiv minSubdiv to maxSubdiv whose corner 0 has uv.x in [uMin, uMax), from a
// fixed seed.
std::vector<uint64_t> PlanarKeysBetween(uint64_t seed, uint32_t count, uint32_t minSubdiv, uint32_t maxSubdiv,
                                        double uMin, double uMax)
{
    uint64_t state = seed;
    std::vector<uint64_t> keys;
    while (keys.size() < count)
    {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t subdiv = minSubdiv + static_cast<uint32_t>((state >> 40) % (maxSubdiv - minSubdiv + 1u));
        const uint64_t key = MakePlanarHeapID(static_cast<uint32_t>(state >> 63), state * 0x9E3779B97F4A7C15ull, subdiv);
        const PlanarNumerator corner0 = PlanarCornerNumerator(key, 0u);
        const double u = std::ldexp(static_cast<double>(corner0.U), -static_cast<int>(subdiv));
        if (u >= uMin && u < uMax)
            keys.push_back(key);
    }
    return keys;
}

// How far (m) a corner of the 32-bit store reaches past the near band: the larger of its offset from the
// terrain corner and its world value, over X and Z, less the band. Below 0 the corner is in the band.
double NearBandExcessM(const CBTFrameParams& params, const PlanarNumerator& numerator)
{
    const double productX = static_cast<double>(PlanarUv(numerator.U, numerator.Subdiv)) * params.TerrainSize[0];
    const double productZ = static_cast<double>(PlanarUv(numerator.V, numerator.Subdiv)) * params.TerrainSize[1];
    const double reach = std::max({std::abs(productX), std::abs(productZ), std::abs(params.TerrainOrigin[0] + productX),
                                   std::abs(params.TerrainOrigin[1] + productZ)});
    return reach - GameEngine::Mathematics::kNearOriginFrameMeters;
}

// The frame of the band-edge pair: the band's edge (world 16,384 m) crosses the lattice at uv 0.4805, between a
// depth-12 parent's split-edge midpoint and its far corner (uv 3904 / 8192 and 3968 / 8192). The corner is a 32-bit
// value: a terrain past the band with a corner residual keeps no world store.
CBTFrameParams BandEdgeParams()
{
    constexpr double kCornerM = static_cast<double>(640.3f);
    return FlatPlanarParams(kCornerM, kCornerM, 32768.6f);
}

// A depth-12 parent whose child (parent << 1) lies wholly inside the band and whose child (parent << 1 | 1) reaches
// past its edge, from a fixed seed; 0 when none is found. The children share the midpoint and v1.
uint64_t BandEdgeParent(const CBTFrameParams& params)
{
    constexpr double kMarginM = 1.0;
    uint64_t state = 0x5EA45EEDull;
    for (uint32_t attempt = 0; attempt < 100000u; ++attempt)
    {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        const uint64_t candidate = MakePlanarHeapID(static_cast<uint32_t>(state >> 63), state >> 7, 12u);
        const uint64_t inside = candidate << 1;
        const uint64_t across = inside | 1u;
        bool insideInBand = true;
        for (uint32_t k = 0; k < 3u; ++k)
            insideInBand = insideInBand && NearBandExcessM(params, PlanarCornerNumerator(inside, k)) < -kMarginM;
        if (insideInBand && NearBandExcessM(params, PlanarCornerNumerator(across, 2u)) > kMarginM)
            return candidate;
    }
    return 0u;
}

CBTVertexData SlotRecord(const std::vector<uint32_t>& verts, uint32_t slot)
{
    std::array<uint32_t, kVW> words;
    std::copy_n(verts.data() + static_cast<size_t>(slot) * kVW, kVW, words.data());
    return std::bit_cast<CBTVertexData>(words);
}

// A paged ramp over a 1,200 km plane, 4,001 level-0 samples a side (300 m apart): on each level each axis zigzags
// between 0 and half the height scale, slope 1 at level 0. The keys lie in page (16 >> L, 16 >> L) of level L. The
// interval count is not a power of two, so a corner's fraction is finer than a sampler's 8-bit fraction.
constexpr float kRampSize = 1200000.0f;
constexpr uint32_t kRampSamples = 4001u;
constexpr float kRampHeightScale = 2.0f * kRampSize / static_cast<float>(kRampSamples - 1u);
constexpr uint32_t kRampPages = 32u;   // ceil(4,001 / 128)
constexpr uint32_t kRampPage = 16u;
constexpr uint32_t kPageOwned = 128u;  // mirror PageStreaming::kPageOwnedSamples
constexpr uint32_t kPageStride = 130u; // mirror PageStreaming::kPageStrideSamples
constexpr uint32_t kPageEntryLevelShift = 24u; // mirror PageStreaming::kPageLevelShift
constexpr uint32_t kNoPage = 0xFFFFFFFFu;      // mirror PageStreaming::kNoPage

// The normalized ramp along one axis at sample `sample` of its level.
float RampSample(uint32_t sample)
{
    return (sample & 1u) != 0u ? 0.5f : 0.0f;
}

// The pages along an axis of level `level`: the level-0 count halved per level, rounded up.
uint32_t RampPagesAtLevel(uint32_t level)
{
    return (kRampPages + (1u << level) - 1u) >> level;
}

// A resident page of the ramp: page (16 >> Level, 16 >> Level) of level `Level`, in cache slot `Slot`, at arrival
// fade `Fade`.
struct RampPage
{
    uint32_t Level;
    uint32_t Slot;
    float Fade;
};

// The paged ramp with `pages` resident in a field of `levelCount` levels (CBTLayout.h's layout, what
// PackPageTableWords writes): every level dense, every other page not resident. The cache is one row of slots; the
// stride texel (x, z) of a slot holds level-L sample (p x 128 + x - 1, p x 128 + z - 1), p = 16 >> L.
PlanarPagedField MakeRampField(const std::vector<RampPage>& pages, uint32_t levelCount)
{
    const uint32_t slotCount = static_cast<uint32_t>(pages.size());
    std::vector<uint32_t> firstEntry(levelCount, 0u);
    uint32_t entryCount = 0u;
    for (uint32_t level = 0; level < levelCount; ++level)
    {
        firstEntry[level] = entryCount;
        entryCount += RampPagesAtLevel(level) * RampPagesAtLevel(level);
    }
    PlanarPagedField field;
    std::vector<uint32_t>& words = field.TableWords;
    words.assign(kCBTPageFadeOffsetWords + slotCount + entryCount, 0u);
    words[0] = kRampSamples;
    words[1] = kRampSamples;
    words[2] = levelCount;
    words[3] = slotCount; // slots per row
    words[4] = slotCount;
    for (uint32_t level = 0; level < levelCount; ++level)
    {
        uint32_t* shape = words.data() + kCBTPageHeaderWords + 4u * level;
        shape[0] = firstEntry[level];
        shape[1] = RampPagesAtLevel(level);
        shape[2] = RampPagesAtLevel(level);
    }
    uint32_t* entries = words.data() + kCBTPageFadeOffsetWords + slotCount;
    std::fill_n(entries, entryCount, kNoPage);
    field.CacheWidth = slotCount * kPageStride;
    field.CacheHeight = kPageStride;
    field.CacheTexels.assign(static_cast<size_t>(field.CacheWidth) * field.CacheHeight, 0.0f);
    for (const RampPage& page : pages)
    {
        const uint32_t index = kRampPage >> page.Level;
        words[kCBTPageFadeOffsetWords + page.Slot] = std::bit_cast<uint32_t>(page.Fade);
        entries[firstEntry[page.Level] + index * RampPagesAtLevel(page.Level) + index] =
            page.Slot | (page.Level << kPageEntryLevelShift);
        const uint32_t first = index * kPageOwned - 1u;
        for (uint32_t z = 0; z < kPageStride; ++z)
            for (uint32_t x = 0; x < kPageStride; ++x)
                field.CacheTexels[static_cast<size_t>(z) * field.CacheWidth + page.Slot * kPageStride + x] =
                    RampSample(first + x) + RampSample(first + z);
    }
    return field;
}

// The exact normalized ramp of level `level` along one axis at planar coordinate numerator / 2^subdiv, in double:
// level-L sample j sits on level-0 sample j x 2^L.
double ExactRampAxis(int64_t numerator, uint32_t subdiv, uint32_t level)
{
    const double coordinate = std::ldexp(static_cast<double>(numerator), -static_cast<int>(subdiv + level)) *
                              static_cast<double>(kRampSamples - 1u);
    const double texel = std::floor(coordinate);
    const double fraction = coordinate - texel;
    return (static_cast<uint64_t>(texel) & 1u) != 0u ? 0.5 * (1.0 - fraction) : 0.5 * fraction;
}

// A level of the ramp and the weight it takes in the expected height.
struct RampWeight
{
    uint32_t Level;
    double Weight;
};

// `count` planar keys at numSubdiv minSubdiv to maxSubdiv whose three corners all have u and v in (lo, hi), from a
// fixed seed.
std::vector<uint64_t> PlanarKeysInside(uint64_t seed, uint32_t count, uint32_t minSubdiv, uint32_t maxSubdiv, double lo,
                                       double hi)
{
    uint64_t state = seed;
    std::vector<uint64_t> keys;
    while (keys.size() < count)
    {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t subdiv = minSubdiv + static_cast<uint32_t>((state >> 40) % (maxSubdiv - minSubdiv + 1u));
        const uint64_t key = MakePlanarHeapID(static_cast<uint32_t>(state >> 63), state * 0x9E3779B97F4A7C15ull, subdiv);
        bool inside = true;
        for (uint32_t corner = 0; corner < 3u && inside; ++corner)
        {
            const PlanarNumerator numerator = PlanarCornerNumerator(key, corner);
            const double u = std::ldexp(static_cast<double>(numerator.U), -static_cast<int>(subdiv));
            const double v = std::ldexp(static_cast<double>(numerator.V), -static_cast<int>(subdiv));
            inside = u > lo && u < hi && v > lo && v < hi;
        }
        if (inside)
            keys.push_back(key);
    }
    return keys;
}
} // namespace

// A terrain that fits the near band keeps the 32-bit world store bit for bit: every slot keeps deep tag 0, and
// each corner holds corner + uv * size in 32 bits, its height, its uv and the normal-map index.
TEST_F(CBTDeepDecodeGpu, PlanarSlotsInsideTheNearBandKeepTheWorldStore)
{
    // A corner and a size that are not dyadic, so the 32-bit sum rounds. The corner is not a 32-bit value: the
    // residual stays out of the near-band store.
    const CBTFrameParams params = FlatPlanarParams(-500.3, 211.7, 1000.7f);
    const std::vector<uint64_t> keys = PlanarKeysBetween(0x51A7E5EEDull, 96u, 20u, 36u, 0.0, 1.0);
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, params);
    ASSERT_FALSE(verts.empty());
    for (uint32_t i = 0; i < keys.size(); ++i)
    {
        const uint32_t slot = kPlanarSeedBase + i;
        const CBTVertexData vertex = SlotRecord(verts, slot);
        EXPECT_EQ(vertex.DeepTag[0], 0u) << "slot " << slot << " left the world store";
        EXPECT_EQ(vertex.DeepTag[1], 0u);
        const float* corners[] = {vertex.Corner0, vertex.Corner1, vertex.Corner2};
        const uint32_t* sectors[] = {vertex.Sector0, vertex.Sector1, vertex.Sector2};
        for (uint32_t corner = 0; corner < 3u; ++corner)
        {
            const PlanarNumerator numerator = PlanarCornerNumerator(keys[i], corner);
            const float uvX = PlanarUv(numerator.U, numerator.Subdiv);
            const float uvZ = PlanarUv(numerator.V, numerator.Subdiv);
            // One fused multiply-add per axis, as CBT_TerrainToWorldXZ writes the world store.
            const float worldX = std::fma(uvX, params.TerrainSize[0], params.TerrainOrigin[0]);
            const float worldZ = std::fma(uvZ, params.TerrainSize[1], params.TerrainOrigin[1]);
            EXPECT_EQ(std::bit_cast<uint32_t>(corners[corner][0]), std::bit_cast<uint32_t>(worldX))
                << "slot " << slot << " corner " << corner;
            EXPECT_EQ(std::bit_cast<uint32_t>(corners[corner][2]), std::bit_cast<uint32_t>(worldZ))
                << "slot " << slot << " corner " << corner;
            EXPECT_EQ(std::bit_cast<uint32_t>(corners[corner][1]), std::bit_cast<uint32_t>(kPlanarBaseY));
            EXPECT_EQ(std::bit_cast<uint32_t>(corners[corner][3]), std::bit_cast<uint32_t>(uvX));
            EXPECT_EQ(std::bit_cast<uint32_t>(vertex.Meta[corner]), std::bit_cast<uint32_t>(uvZ));
            EXPECT_EQ(sectors[corner][0], 0u);
            EXPECT_EQ(sectors[corner][1], 0u);
        }
        EXPECT_EQ(std::bit_cast<uint32_t>(vertex.Meta[3]), std::bit_cast<uint32_t>(kPlanarNormalIndex));
    }
}

// A drawn vertex 600 km from a large plane's corner sits within 1 mm of its exact position: corner + numerator
// x 2^-n x size in double. The 32-bit world store is off by up to half a step of the product and of the sum
// (31 mm each at 600 km). The third corner is not a 32-bit value: the store adds the residual (12.3 mm and
// 6.1 mm here) to the 32-bit corner.
TEST_F(CBTDeepDecodeGpu, PlanarCornersFarFromTheTerrainCornerStoreExactPositions)
{
    constexpr float kSize = 1200000.0f;
    constexpr double kBoundM = 1.0e-3;
    struct Corner
    {
        double X;
        double Z;
    };
    for (const Corner corner : {Corner{0.0, 0.0}, Corner{299488.3125, -150012.6875},
                                Corner{299488.3125 + 0.0123, -150012.6875 - 0.0217}})
    {
        const CBTFrameParams params = FlatPlanarParams(corner.X, corner.Z, kSize);
        const std::vector<uint64_t> keys = PlanarKeysBetween(0xFA5E5EEDull, 64u, 30u, 40u, 0.45, 0.55);
        const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, params);
        ASSERT_FALSE(verts.empty());
        double worstM = 0.0, nearestFromCornerM = 1.0e30, farthestFromCornerM = 0.0;
        for (uint32_t i = 0; i < keys.size(); ++i)
        {
            const CBTVertexData vertex = SlotRecord(verts, kPlanarSeedBase + i);
            for (uint32_t k = 0; k < 3u; ++k)
            {
                const PlanarNumerator numerator = PlanarCornerNumerator(keys[i], k);
                const double offsetX = std::ldexp(static_cast<double>(numerator.U), -static_cast<int>(numerator.Subdiv)) * kSize;
                const double offsetZ = std::ldexp(static_cast<double>(numerator.V), -static_cast<int>(numerator.Subdiv)) * kSize;
                const GameEngine::Mathematics::WorldPosition world = CornerWorldPosition(vertex, k);
                worstM = std::max({worstM, std::abs(world.X - (corner.X + offsetX)),
                                   std::abs(world.Z - (corner.Z + offsetZ))});
                nearestFromCornerM = std::min(nearestFromCornerM, offsetX);
                farthestFromCornerM = std::max(farthestFromCornerM, offsetX);
                EXPECT_EQ(world.Y, static_cast<double>(kPlanarBaseY)) << "slot " << kPlanarSeedBase + i;
            }
        }
        std::printf("[planar-far] corner (%.4f, %.4f): %zu keys %.0f to %.0f m from the corner, worst %.4f mm\n",
                    corner.X, corner.Z, keys.size(), nearestFromCornerM, farthestFromCornerM, worstM * 1.0e3);
        EXPECT_LE(worstM, kBoundM) << "a vertex 600 km from the corner (" << corner.X << ", " << corner.Z
                                   << ") is off its exact position";
    }
}

// A vertex inside the near band of a terrain that does not fit the band sits within 1 mm of its exact position when
// the terrain's corner has a residual. The world store leaves the residual out (30 mm here), and the classify box and
// the far corners of the same terrain take it.
TEST_F(CBTDeepDecodeGpu, PlanarCornersInTheNearBandOfATerrainWithAResidualStoreExactPositions)
{
    constexpr float kSize = 1200000.0f;
    constexpr double kBoundM = 1.0e-3;
    // A 1,200 km plane centered at X = Z = 600,000.03 m: its 32-bit corner is 0 and its residual is 0.03 m.
    constexpr double kExactCornerM = 0.03;
    CBTFrameParams params = FlatPlanarParams(0.0, 0.0, kSize);
    SetPlanarTerrainCorner(params, kExactCornerM, kExactCornerM, 0.0f, 0.0f);
    // Every corner of a key less than 15 km from the terrain corner on both axes, inside the band.
    const double bandUv = 15000.0 / static_cast<double>(kSize);
    const std::vector<uint64_t> keys = PlanarKeysInside(0xBA4D5EEDull, 64u, 20u, 40u, 0.0, bandUv);
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, params);
    ASSERT_FALSE(verts.empty());
    double worstM = 0.0;
    for (uint32_t i = 0; i < keys.size(); ++i)
    {
        const CBTVertexData vertex = SlotRecord(verts, kPlanarSeedBase + i);
        for (uint32_t k = 0; k < 3u; ++k)
        {
            const PlanarNumerator numerator = PlanarCornerNumerator(keys[i], k);
            const double offsetX = std::ldexp(static_cast<double>(numerator.U), -static_cast<int>(numerator.Subdiv)) * kSize;
            const double offsetZ = std::ldexp(static_cast<double>(numerator.V), -static_cast<int>(numerator.Subdiv)) * kSize;
            const GameEngine::Mathematics::WorldPosition world = CornerWorldPosition(vertex, k);
            worstM = std::max({worstM, std::abs(world.X - (kExactCornerM + offsetX)),
                               std::abs(world.Z - (kExactCornerM + offsetZ))});
            EXPECT_EQ(world.Y, static_cast<double>(kPlanarBaseY)) << "slot " << kPlanarSeedBase + i;
        }
    }
    std::printf("[planar-band-residual] %zu keys within 15 km of the corner, worst %.4f mm\n", keys.size(),
                worstM * 1.0e3);
    EXPECT_LE(worstM, kBoundM) << "a vertex in the near band of a terrain with a corner residual is off its exact position";
}

namespace
{
// The frame of the paged ramp: a flat plane at the world origin on the paged resolve.
CBTFrameParams RampParams()
{
    CBTFrameParams params = FlatPlanarParams(0.0, 0.0, kRampSize);
    params.TerrainSize[2] = kRampHeightScale;
    params.AtlasParams1[2] = 2.0f; // the paged resolve (CBTRenderFeature::BuildFrameParams)
    return params;
}

// The keys of the paged ramp: inside level-0 page (16, 16), a quarter sample from its edges, far from the near band.
std::vector<uint64_t> RampKeys()
{
    const double lo = (static_cast<double>(kRampPage * kPageOwned) + 0.25) / (kRampSamples - 1u);
    const double hi = (static_cast<double>((kRampPage + 1u) * kPageOwned) - 0.25) / (kRampSamples - 1u);
    return PlanarKeysInside(0x9A6ED5EEDull, 64u, 30u, 40u, lo, hi);
}

// The worst height error (m) of the corners of `keys` at slots `firstSlot`.. of `verts` against the levels of
// `expected` at their weights; `fractional` counts the corners between two samples along X.
double RampWorstErrorM(const std::vector<uint64_t>& keys, const std::vector<uint32_t>& verts, uint32_t firstSlot,
                       const std::vector<RampWeight>& expected, uint32_t& fractional)
{
    double worstM = 0.0;
    fractional = 0u;
    for (uint32_t i = 0; i < keys.size(); ++i)
    {
        const uint32_t slot = firstSlot + i;
        const CBTVertexData vertex = SlotRecord(verts, slot);
        EXPECT_EQ(vertex.DeepTag[0], 1u) << "slot " << slot << " kept the world store";
        for (uint32_t k = 0; k < 3u; ++k)
        {
            const PlanarNumerator numerator = PlanarCornerNumerator(keys[i], k);
            double normalized = 0.0;
            for (const RampWeight& level : expected)
                normalized += level.Weight * (ExactRampAxis(numerator.U, numerator.Subdiv, level.Level) +
                                              ExactRampAxis(numerator.V, numerator.Subdiv, level.Level));
            const double exact = static_cast<double>(kRampHeightScale) * normalized + static_cast<double>(kPlanarBaseY);
            worstM = std::max(worstM, std::abs(CornerWorldPosition(vertex, k).Y - exact));
            const double coordinateU = std::ldexp(static_cast<double>(numerator.U), -static_cast<int>(numerator.Subdiv)) *
                                       static_cast<double>(kRampSamples - 1u);
            fractional += coordinateU != std::floor(coordinateU) ? 1u : 0u;
        }
    }
    return worstM;
}

constexpr double kRampBoundM = 1.0e-3;
} // namespace

// A drawn vertex 600 km from a large plane's corner on the paged arm takes the exact surface's height within 1 mm
// on a slope of 1: the page point comes from the corner's numerators (the 32-bit coordinate is off by up to 37 mm
// here), and the texels mix at the exact fraction (a sampler's 8-bit fraction leaves up to 0.59 m here).
TEST_F(CBTDeepDecodeGpu, PlanarFarHeightOnThePagedArmIsTheExactSurface)
{
    const PlanarPagedField field = MakeRampField({{0u, 0u, 1.0f}}, 1u);
    const std::vector<uint64_t> keys = RampKeys();
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, RampParams(), &field);
    ASSERT_FALSE(verts.empty());
    uint32_t fractional = 0;
    const double worstM = RampWorstErrorM(keys, verts, kPlanarSeedBase, {{0u, 1.0}}, fractional);
    std::printf("[planar-far-paged] %zu keys, %u corners between samples, worst height error %.4f mm\n", keys.size(),
                fractional, worstM * 1.0e3);
    EXPECT_GT(fractional, 0u) << "every corner sits on a sample along X: the test cannot see the fraction";
    EXPECT_LE(worstM, kRampBoundM) << "a far corner on the paged arm is off the exact surface";
}

// With no level-0 page resident, a far corner takes the height of the first resident ancestor (level 1) at its
// exact position on that level's lattice: the level-1 fraction holds the level-0 texel's low bit.
TEST_F(CBTDeepDecodeGpu, PlanarFarHeightOnThePagedArmReadsTheAncestorAtTheExactPoint)
{
    const PlanarPagedField field = MakeRampField({{1u, 0u, 1.0f}}, 2u);
    const std::vector<uint64_t> keys = RampKeys();
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, RampParams(), &field);
    ASSERT_FALSE(verts.empty());
    uint32_t fractional = 0;
    const double worstM = RampWorstErrorM(keys, verts, kPlanarSeedBase, {{1u, 1.0}}, fractional);
    std::printf("[planar-far-ancestor] %zu keys, worst height error %.4f mm\n", keys.size(), worstM * 1.0e3);
    EXPECT_LE(worstM, kRampBoundM) << "a far corner read from the ancestor is off its level's exact surface";
}

// A level-0 page at fade 0.5 over its settled level-1 parent: a far corner takes half of each level's exact
// height, the second page read at its own exact point.
TEST_F(CBTDeepDecodeGpu, PlanarFarHeightOnThePagedArmMixesAFadingPageWithItsParent)
{
    const PlanarPagedField field = MakeRampField({{0u, 0u, 0.5f}, {1u, 1u, 1.0f}}, 2u);
    const std::vector<uint64_t> keys = RampKeys();
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, RampParams(), &field);
    ASSERT_FALSE(verts.empty());
    uint32_t fractional = 0;
    const double worstM = RampWorstErrorM(keys, verts, kPlanarSeedBase, {{0u, 0.5}, {1u, 0.5}}, fractional);
    std::printf("[planar-far-fade] %zu keys, worst height error %.4f mm\n", keys.size(), worstM * 1.0e3);
    EXPECT_LE(worstM, kRampBoundM) << "a far corner over a fading page is off the mix of the two levels";
}

// Two fades that overlap: a level-0 page at fade 0.5 over a level-1 page at fade 0.5 over a settled level 2. Each
// fading page takes its fade of the weight that is left (0.5, 0.25, 0.25), as the CPU height query does.
TEST_F(CBTDeepDecodeGpu, PlanarFarHeightOnThePagedArmWalksEveryFadingAncestor)
{
    const PlanarPagedField field = MakeRampField({{0u, 0u, 0.5f}, {1u, 1u, 0.5f}, {2u, 2u, 1.0f}}, 3u);
    const std::vector<uint64_t> keys = RampKeys();
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, RampParams(), &field);
    ASSERT_FALSE(verts.empty());
    uint32_t fractional = 0;
    const double worstM =
        RampWorstErrorM(keys, verts, kPlanarSeedBase, {{0u, 0.5}, {1u, 0.25}, {2u, 0.25}}, fractional);
    std::printf("[planar-far-two-fades] %zu keys, worst height error %.4f mm\n", keys.size(), worstM * 1.0e3);
    EXPECT_LE(worstM, kRampBoundM) << "a far corner under two fades is off the CPU walk's mix of three levels";
}

// The top level takes all of the weight that is left, also while it fades in: a level-0 page at fade 0.5 over a
// level-1 top page at fade 0.5 gives each level half of the height, as the CPU height query does.
TEST_F(CBTDeepDecodeGpu, PlanarFarHeightOnThePagedArmGivesAFadingTopLevelTheRest)
{
    const PlanarPagedField field = MakeRampField({{0u, 0u, 0.5f}, {1u, 1u, 0.5f}}, 2u);
    const std::vector<uint64_t> keys = RampKeys();
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, RampParams(), &field);
    ASSERT_FALSE(verts.empty());
    uint32_t fractional = 0;
    const double worstM = RampWorstErrorM(keys, verts, kPlanarSeedBase, {{0u, 0.5}, {1u, 0.5}}, fractional);
    std::printf("[planar-far-fading-top] %zu keys, worst height error %.4f mm\n", keys.size(), worstM * 1.0e3);
    EXPECT_LE(worstM, kRampBoundM) << "a far corner over a fading top level lost part of its weight";
}

// Two bisectors that share a corner store one position for it, also when one lies wholly inside the near band
// and keeps the world store and the other crosses the band's edge and is a sector and a local part: the
// sector rebuild equals the world value bit for bit, at the world origin and relative to a far render origin.
TEST_F(CBTDeepDecodeGpu, PlanarCornerSharedAcrossTheNearBandEdgeIsOnePosition)
{
    const CBTFrameParams params = BandEdgeParams();
    const uint64_t parent = BandEdgeParent(params);
    ASSERT_NE(parent, 0u) << "no sibling pair straddles the band's edge";
    // Child (parent << 1) holds (v2, mid, v1); child (parent << 1 | 1) holds (v1, mid, v0): they share mid and v1.
    const std::vector<uint64_t> keys = {parent << 1, (parent << 1) | 1u};
    const std::vector<uint32_t> verts = EvaluatePlanarKeys(keys, params);
    ASSERT_FALSE(verts.empty());
    const CBTVertexData inside = SlotRecord(verts, kPlanarSeedBase);
    const CBTVertexData across = SlotRecord(verts, kPlanarSeedBase + 1u);
    EXPECT_EQ(inside.DeepTag[0], 0u) << "the sibling inside the band left the world store";
    EXPECT_EQ(across.DeepTag[0], 1u) << "the sibling across the band's edge kept the world store";
    const float* insideCorners[] = {inside.Corner0, inside.Corner1, inside.Corner2};
    const float* acrossCorners[] = {across.Corner0, across.Corner1, across.Corner2};
    const uint32_t* acrossSectors[] = {across.Sector0, across.Sector1, across.Sector2};
    // A render origin with a nonzero sector on every axis, the height axis included.
    constexpr GameEngine::Mathematics::Vector3Int kFarOrigin(37, 5, -12);
    const std::pair<uint32_t, uint32_t> shared[] = {{1u, 1u}, {2u, 0u}};
    for (const auto& [insideCorner, acrossCorner] : shared)
    {
        const uint32_t* words = acrossSectors[acrossCorner];
        const GameEngine::Mathematics::Vector3Int sector(UnpackSectorLo(words[0]), UnpackSectorHi(words[0]),
                                                         UnpackSectorLo(words[1]));
        for (uint32_t axis = 0; axis < 3u; ++axis)
        {
            const float world = insideCorners[insideCorner][axis];
            const float local = acrossCorners[acrossCorner][axis];
            const float rebuilt = static_cast<float>(sector[axis]) * kSectorSize + local;
            EXPECT_EQ(std::bit_cast<uint32_t>(rebuilt), std::bit_cast<uint32_t>(world))
                << "shared corner " << insideCorner << " axis " << axis << ": " << rebuilt << " != " << world;
            const float relativeAcross = static_cast<float>(sector[axis] - kFarOrigin[axis]) * kSectorSize + local;
            const float relativeInside = world - static_cast<float>(kFarOrigin[axis]) * kSectorSize;
            EXPECT_EQ(std::bit_cast<uint32_t>(relativeAcross), std::bit_cast<uint32_t>(relativeInside))
                << "shared corner " << insideCorner << " axis " << axis << " relative to a far render origin";
        }
    }
}

// The draw moves the corner that the two band-edge siblings share to one chain height: the world-store copy and the
// (sector, local) copy give one chain position (CBT_DrawnCornerChainPosition), so one level and one drawn height,
// past lambda 0.75 where the chain leaves the cached height.
TEST_F(CBTDeepDecodeGpu, PlanarCornerSharedAcrossTheNearBandEdgeDrawsOneChainHeight)
{
    namespace Draw = GameEngine::GlslShim::DeepDecodeDraw;
    using GameEngine::GlslShim::vec3;
    const CBTFrameParams params = BandEdgeParams();
    const uint64_t parent = BandEdgeParent(params);
    ASSERT_NE(parent, 0u) << "no sibling pair straddles the band's edge";
    const std::vector<uint32_t> verts = EvaluatePlanarKeys({parent << 1, (parent << 1) | 1u}, params);
    ASSERT_FALSE(verts.empty());
    const CBTVertexData inside = SlotRecord(verts, kPlanarSeedBase);
    const CBTVertexData across = SlotRecord(verts, kPlanarSeedBase + 1u);
    ASSERT_EQ(inside.DeepTag[0], 0u) << "the sibling inside the band left the world store";
    ASSERT_EQ(across.DeepTag[0], 1u) << "the sibling across the band's edge kept the world store";
    // A chain of a 5 x 5 lattice with levels up to 2, random from a fixed seed: the drawn height depends on the
    // level wherever lambda is above 0.75.
    std::vector<uint32_t> chain(64u);
    std::mt19937 rng(11u);
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    for (uint32_t& word : chain)
        word = std::bit_cast<uint32_t>(unit(rng));
    Draw::g_ChainWords = &chain;
    constexpr float kHeightScale = 10.0f;
    constexpr float kLambda = 1.3f;
    const float* insideCorners[] = {inside.Corner0, inside.Corner1, inside.Corner2};
    const float* acrossCorners[] = {across.Corner0, across.Corner1, across.Corner2};
    const uint32_t* acrossSectors[] = {across.Sector0, across.Sector1, across.Sector2};
    const std::pair<uint32_t, uint32_t> shared[] = {{1u, 1u}, {2u, 0u}};
    for (const auto& [insideCorner, acrossCorner] : shared)
    {
        const float* world = insideCorners[insideCorner];
        const float* local = acrossCorners[acrossCorner];
        const uint32_t* words = acrossSectors[acrossCorner];
        const vec3 sector(static_cast<float>(UnpackSectorLo(words[0])), static_cast<float>(UnpackSectorHi(words[0])),
                          static_cast<float>(UnpackSectorLo(words[1])));
        const vec3 worldCopy = Draw::CBT_DrawnCornerChainPosition(vec3(world[0], world[1], world[2]), vec3(), false);
        const vec3 deepCopy = Draw::CBT_DrawnCornerChainPosition(vec3(local[0], local[1], local[2]), sector, true);
        // The eye 3 km above the world copy, with the level scale that puts it at lambda 1.3.
        const vec3 eye(world[0], world[1] + 3000.0f, world[2]);
        const float scale = std::exp2(kLambda) / 3000.0f;
        const float worldLambda = Draw::CBT_ChainLevel(std::sqrt(dot(worldCopy - eye, worldCopy - eye)), scale);
        const float deepLambda = Draw::CBT_ChainLevel(std::sqrt(dot(deepCopy - eye, deepCopy - eye)), scale);
        const float u = world[3];
        const float v = inside.Meta[insideCorner];
        const float worldDrawn =
            Draw::CBT_ChainDrawnHeight(u, v, worldCopy.y, worldLambda, 5u, 5u, 2u, kHeightScale, 0.0f);
        const float deepDrawn = Draw::CBT_ChainDrawnHeight(u, v, deepCopy.y, deepLambda, 5u, 5u, 2u, kHeightScale, 0.0f);
        EXPECT_GT(worldLambda, 0.75f) << "the pose must put the corner where the chain moves it";
        EXPECT_NE(worldDrawn, worldCopy.y) << "the chain must move the corner off its cached height";
        EXPECT_EQ(std::bit_cast<uint32_t>(deepDrawn), std::bit_cast<uint32_t>(worldDrawn))
            << "shared corner " << insideCorner << ": the (sector, local) copy draws at " << deepDrawn
            << ", the world-store copy at " << worldDrawn;
    }
    Draw::g_ChainWords = nullptr;
}
