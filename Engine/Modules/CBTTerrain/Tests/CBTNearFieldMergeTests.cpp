// Near-field merge direction, in BOTH domains.
//
// Kernel_Classify's near-field paths (the behind-eye / straddling force-split branches, one shared
// by both domains and one spherical-only apex test) force-split toward a world facet target. They
// must also decide the MERGE direction, or their facets can never carry CBT_STATE_SIMPLIFY and a
// facet that has become far finer than the target — because the target was raised, or the pose
// moved — stays pinned at its old size for as long as it remains on that branch.
//
// The branch is shared, so it is tested in both domains here rather than in either domain's
// demand-gate file.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "CBTTerrain/CBTDemandTuning.h"
#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTSphereRoots.h" // kSphereBaseDepth
#include "CBTReliefHeightSource.h"
#include "CBTTestHarness.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Core/CommandList.h"

using namespace GameEngine::CBTTerrain;
using namespace GameEngine::CBTTerrain::Test;
using namespace GameEngine::Rendering;
using GameEngine::Mathematics::Vector3;

namespace
{
constexpr uint32_t kVertexWordsPerSlot = sizeof(CBTVertexData) / 4u;
constexpr float kScreenW = 1600.0f;
constexpr float kScreenH = 900.0f;
constexpr float kSplitPx = 8.0f;
constexpr float kMergePx = 4.0f;
// 16x the converged facet, so a coarsening near field has ~4 LEB levels to give back.
constexpr float kRaisedNearFieldTargetM = 8.0f;
constexpr float kOneLebLevel = 1.41421356f;

struct Proj
{
    float Px = 0.0f, Py = 0.0f;
    bool InFront = false;
};

// CPU mirror of CBT_ProjectPixels (cbt_layout.glsl): column-major clip = M * (x,y,z,1); InFront is
// false when the point is at/behind the near plane (clip.w <= 1e-5).
Proj ProjectPix(const float* m, const Vector3& p)
{
    Proj r;
    const float w = m[3] * p.x + m[7] * p.y + m[11] * p.z + m[15];
    if (w <= 1e-5f)
        return r;
    const float cx = m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12];
    const float cy = m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13];
    r.Px = (cx / w * 0.5f + 0.5f) * kScreenW;
    r.Py = (cy / w * 0.5f + 0.5f) * kScreenH;
    r.InFront = true;
    return r;
}

// Steady-state readings over a settled tail: what the frame ASKS for versus what it SERVES, plus
// how much the topology actually moves. Separates a starved fixed point (served 0, live frozen)
// from churn (served > 0, live oscillating) — the probe the demand counters alone cannot settle.
struct TailReading
{
    int32_t SplitDemand = 0, SplitServed = 0, MergeDemand = 0, MergeServed = 0;
    int32_t SplitServedMax = 0, MergeServedMax = 0;
    int64_t RefusedNeed = 0; // the refused split need summed over the tail (kWQSplitRefusedNeed)
    uint32_t LiveMin = 0xFFFFFFFFu, LiveMax = 0;
};
} // namespace

class CBTNearFieldMerge : public ::testing::Test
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

    void RunFrame(CBTInstance& inst, const CBTClassifyDesc& desc, const CBTFrameParams& params,
                  uint32_t frame)
    {
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        inst.RecordUpdate(*cl, desc, params, frame);
        cl->End();
        std::vector<CommandList*> lists{cl.get()};
        m_Device->ExecuteCommandLists(lists);
        m_Device->WaitForIdle();
    }

    uint32_t ValidationErrors(CBTInstance& inst) { return inst.ReadValidationErrorCount(); }

    std::vector<uint64_t> ReadHeap(CBTInstance& inst)
    {
        const auto w = inst.DebugReadWords(CBTBinding::HeapID, kDefaultBisectorPoolSize * 2u);
        std::vector<uint64_t> h(kDefaultBisectorPoolSize);
        for (uint32_t i = 0; i < kDefaultBisectorPoolSize; ++i)
            h[i] = static_cast<uint64_t>(w[i * 2u]) | (static_cast<uint64_t>(w[i * 2u + 1u]) << 32);
        return h;
    }

    // Live facets on the apex-behind-eye branch (the shader's v0In && v2In && !v1In).
    uint64_t CountApexBehindEye(CBTInstance& inst, const CBTFrameParams& p)
    {
        const std::vector<uint64_t> heap = ReadHeap(inst);
        const std::vector<float> verts = VertexFloatsWithWorldCorners(inst.DebugReadWords(
            CBTBinding::CurrentVertex, kDefaultBisectorPoolSize * kVertexWordsPerSlot));
        uint64_t apexBehindCount = 0;
        for (uint32_t slot = 0; slot < kDefaultBisectorPoolSize; ++slot)
        {
            if (heap[slot] == 0u)
                continue;
            const uint32_t base = slot * kVertexWordsPerSlot;
            const Vector3 c0(verts[base + 0u], verts[base + 1u], verts[base + 2u]);
            const Vector3 c1(verts[base + 4u], verts[base + 5u], verts[base + 6u]);
            const Vector3 c2(verts[base + 8u], verts[base + 9u], verts[base + 10u]);
            if (ProjectPix(p.ViewProjRel, c0).InFront && ProjectPix(p.ViewProjRel, c2).InFront &&
                !ProjectPix(p.ViewProjRel, c1).InFront)
                ++apexBehindCount;
        }
        return apexBehindCount;
    }

    void RunSlopedNearFieldTail(const Vector3& forward, bool apexBehindPose);

    // Live facets that take a near-field branch (the shader's !v0In || !v2In split-edge test) AND
    // whose world split edge sits below `mergeBelowM`: the set the near-field merge rule drains.
    // A planar facet wholly behind the eye takes the mirrored area metric instead, so it is not counted.
    uint64_t CountNearFieldBelow(CBTInstance& inst, const CBTFrameParams& p, float mergeBelowM, bool planar)
    {
        const std::vector<uint64_t> heap = ReadHeap(inst);
        const std::vector<float> verts = VertexFloatsWithWorldCorners(inst.DebugReadWords(
            CBTBinding::CurrentVertex, kDefaultBisectorPoolSize * kVertexWordsPerSlot));
        uint64_t n = 0;
        for (uint32_t s = 0; s < kDefaultBisectorPoolSize; ++s)
        {
            if (heap[s] == 0u)
                continue;
            const uint32_t base = s * kVertexWordsPerSlot;
            const Vector3 c0(verts[base + 0u], verts[base + 1u], verts[base + 2u]);
            const Vector3 c1(verts[base + 4u], verts[base + 5u], verts[base + 6u]);
            const Vector3 c2(verts[base + 8u], verts[base + 9u], verts[base + 10u]);
            const bool c0InFront = ProjectPix(p.ViewProjRel, c0).InFront;
            const bool c2InFront = ProjectPix(p.ViewProjRel, c2).InFront;
            if (c0InFront && c2InFront)
                continue;
            if (planar && !c0InFront && !c2InFront && !ProjectPix(p.ViewProjRel, c1).InFront)
                continue;
            if ((c0 - c2).Length() < mergeBelowM)
                ++n;
        }
        return n;
    }

    TailReading RunTail(CBTInstance& inst, const CBTClassifyDesc& descIn, const CBTFrameParams& p,
                        uint32_t& frame, uint32_t frames)
    {
        TailReading t;
        CBTClassifyDesc desc = descIn;
        for (uint32_t i = 0; i < frames; ++i, ++frame)
        {
            desc.GateVertexEval = 1u;
            RunFrame(inst, desc, p, frame);
            const CBTTessellationStats s = inst.ReadTessellationStats();
            t.SplitServedMax = std::max(t.SplitServedMax, s.SplitServed);
            t.MergeServedMax = std::max(t.MergeServedMax, s.MergeServed);
            t.LiveMin = std::min(t.LiveMin, s.LiveCount);
            t.LiveMax = std::max(t.LiveMax, s.LiveCount);
            t.RefusedNeed += s.RefusedSplitNeed;
        }
        const CBTTessellationStats f = inst.ReadTessellationStats();
        t.SplitDemand = f.SplitDemand;
        t.SplitServed = f.SplitServed;
        t.MergeDemand = f.MergeDemand;
        t.MergeServed = f.MergeServed;
        return t;
    }

    std::unique_ptr<IDevice> m_Device;
    CBTKernelSet m_KernelSet;
};

namespace
{
// A planar terrain the pool can comfortably serve, walked at eye height.
constexpr float kPlanarSizeM = 128.0f;
constexpr uint32_t kPlanarMaxDepth = 19u;
constexpr float kPlanarAltM = 2.0f;

// The shipped planet (kShippedTestPlanet) walked at 5 m — the altitude at which the near-field
// merge is load-bearing, and the pose the runtime look is aimed at.
constexpr float kWalkAltM = 5.0f;
constexpr uint32_t kDescendFrames = 160u;
constexpr uint32_t kSettleFrames = 60u;

void BuildPlanarWalkParams(CBTFrameParams& p, uint32_t maxDepth)
{
    using namespace GameEngine::Mathematics;
    p = CBTFrameParams{};
    p.Screen[0] = kScreenW;
    p.Screen[1] = kScreenH;
    p.Screen[2] = kSplitPx;
    p.Screen[3] = kMergePx;
    p.TerrainSize[0] = kPlanarSizeM;
    p.TerrainSize[1] = kPlanarSizeM;
    p.TerrainOrigin[2] = static_cast<float>(maxDepth);

    const Vector3 eye(kPlanarSizeM * 0.5f, kPlanarAltM, kPlanarSizeM * 0.5f);
    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(1.05f, kScreenW / kScreenH, 0.5f, 20000.0f);
    const Matrix4x4 vp = proj * MakeLookAtLH(eye, eye + Vector3(0, 0, 1), Vector3(0, 1, 0));
    std::memcpy(p.ViewProjRel, &vp.GetGLM()[0][0], sizeof(p.ViewProjRel));
    p.CameraPos[0] = eye.x;
    p.CameraPos[1] = eye.y;
    p.CameraPos[2] = eye.z;
    p.CameraPos[3] = 1.0f;
    p.DemandTuning[0] = kNearFieldFacetTargetM;
}

// The shipped planet with only the near-field facet target of the shipped demand shaping.
void BuildPlanetParams(CBTFrameParams& p)
{
    p = CBTFrameParams{};
    WritePlanet(p, kShippedTestPlanet);
    p.DemandTuning[0] = kNearFieldFacetTargetM;
}

// The camera `alt` m above the planet on -Z, looking at its centre.
void PlanetPoseAt(CBTFrameParams& p, uint32_t cap, float alt)
{
    using namespace GameEngine::Mathematics;
    WriteCameraFrame(p, {Vector3(0.0f, 0.0f, -(kShippedTestPlanet.RadiusM + alt)), Vector3(0, 0, 0), Vector3(0, 1, 0),
                         1.2f, 0.05f, 20000.0f, kSplitPx, cap});
}
} // namespace

// Red-green in the PLANAR domain: converge with a fine near-field target so the near field refines
// to it, then raise the target well above the converged facet size and keep running. With the merge
// direction decided the near field coarsens toward the new target; without it those facets never
// move — measured byte-identical live and near-field counts across the raise.
TEST_F(CBTNearFieldMerge, PlanarNearFieldCoarsensWhenItsTargetRises)
{
    constexpr uint32_t kPhaseFrames = 120u;
    constexpr float kBelowMergeM = kRaisedNearFieldTargetM / kOneLebLevel;

    CBTInstance inst;
    ASSERT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(inst.InitializeRoots(kDomainPlanar));
    CBTClassifyDesc c{};
    c.Mode = kClassifyScreenSpace;
    c.TargetDepth = kPlanarMaxDepth;
    c.NearFieldGate = 1u;
    CBTFrameParams p;
    BuildPlanarWalkParams(p, kPlanarMaxDepth);

    uint32_t frame = 0;
    for (uint32_t i = 0; i < kPhaseFrames; ++i, ++frame)
    {
        c.GateVertexEval = (frame == 0u) ? 0u : 1u;
        RunFrame(inst, c, p, frame);
    }
    const uint32_t liveFine = inst.ReadTessellationStats().LiveCount;
    const uint64_t pinnedFine = CountNearFieldBelow(inst, p, kBelowMergeM, true);
    // The planar near field is the band of facets across the eye plane: 768 at this pose.
    ASSERT_GT(pinnedFine, 100u) << "no near-field population — the branch under test is idle";
    ASSERT_EQ(ValidationErrors(inst), 0u) << "the refined tree must start conforming";

    p.DemandTuning[0] = kRaisedNearFieldTargetM;
    for (uint32_t i = 0; i < kPhaseFrames; ++i, ++frame)
    {
        c.GateVertexEval = 1u;
        RunFrame(inst, c, p, frame);
    }
    const uint32_t liveCoarse = inst.ReadTessellationStats().LiveCount;
    const uint64_t pinnedCoarse = CountNearFieldBelow(inst, p, kBelowMergeM, true);

    std::printf("[nf:planar] target %.2f -> %.2f m | live %u -> %u | below-merge %llu -> %llu\n",
                static_cast<double>(kNearFieldFacetTargetM),
                static_cast<double>(kRaisedNearFieldTargetM), liveFine, liveCoarse,
                static_cast<unsigned long long>(pinnedFine),
                static_cast<unsigned long long>(pinnedCoarse));

    EXPECT_EQ(ValidationErrors(inst), 0u) << "the coarsened tree must stay conforming";
    EXPECT_LT(pinnedCoarse, pinnedFine / 2u)
        << "near field held " << pinnedCoarse << " facets under the merge threshold against "
        << pinnedFine << " after its target rose 16x — the branch never decides the merge direction";
    inst.Shutdown();
}

// The same property on the SPHERE, at the shipped walking pose. The spherical path reaches the
// near-field branches through different geometry — a curved surface puts the eye plane through the
// limb, and the horizon/frustum gates can override the branch verdict afterwards — so the planar
// arm does not cover it.
TEST_F(CBTNearFieldMerge, SphericalNearFieldCoarsensWhenItsTargetRises)
{
    const uint32_t cap = kSphereBaseDepth + kMaxDecodeSubdiv;
    constexpr float kBelowMergeM = kRaisedNearFieldTargetM / kOneLebLevel;

    CBTInstance inst;
    ASSERT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(inst.InitializeRoots(kDomainSpherical));
    CBTClassifyDesc c{};
    c.Mode = kClassifyScreenSpace;
    c.TargetDepth = cap;
    c.NearFieldGate = 1u;
    CBTFrameParams p;
    BuildPlanetParams(p);

    // Descend the way the audit probe does, so the tree converges through the path the runtime
    // takes rather than snapping to a pose it never reaches.
    uint32_t frame = 0;
    for (uint32_t i = 0; i < kDescendFrames; ++i, ++frame)
    {
        PlanetPoseAt(p, cap, std::max(kWalkAltM, 300.0f * std::pow(0.96f, static_cast<float>(i))));
        c.GateVertexEval = (frame == 0u) ? 0u : 1u;
        RunFrame(inst, c, p, frame);
    }
    PlanetPoseAt(p, cap, kWalkAltM);
    for (uint32_t i = 0; i < kSettleFrames; ++i, ++frame)
    {
        c.GateVertexEval = 1u;
        RunFrame(inst, c, p, frame);
    }
    const uint32_t liveFine = inst.ReadTessellationStats().LiveCount;
    const uint64_t pinnedFine = CountNearFieldBelow(inst, p, kBelowMergeM, false);
    ASSERT_EQ(ValidationErrors(inst), 0u) << "the descended tree must start conforming";
    ASSERT_GT(pinnedFine, 100u) << "no near-field population at the walking pose";

    p.DemandTuning[0] = kRaisedNearFieldTargetM;
    for (uint32_t i = 0; i < 120u; ++i, ++frame)
    {
        c.GateVertexEval = 1u;
        RunFrame(inst, c, p, frame);
    }
    const uint32_t liveCoarse = inst.ReadTessellationStats().LiveCount;
    const uint64_t pinnedCoarse = CountNearFieldBelow(inst, p, kBelowMergeM, false);

    std::printf("[nf:sphere] target %.2f -> %.2f m | live %u -> %u | below-merge %llu -> %llu\n",
                static_cast<double>(kNearFieldFacetTargetM),
                static_cast<double>(kRaisedNearFieldTargetM), liveFine, liveCoarse,
                static_cast<unsigned long long>(pinnedFine),
                static_cast<unsigned long long>(pinnedCoarse));

    EXPECT_EQ(ValidationErrors(inst), 0u) << "the coarsened tree must stay conforming";
    EXPECT_LT(pinnedCoarse, pinnedFine / 2u)
        << "spherical near field held " << pinnedCoarse << " facets under the merge threshold "
        << "against " << pinnedFine << " after its target rose 16x";
    inst.Shutdown();
}

// The walking pose settles: no split demand stands, served (churn: facets that cross between the
// near-field bound and the area metric every frame) or unserved (a starved fixed point). The live count
// does not move across the tail.
TEST_F(CBTNearFieldMerge, WalkingPoseSettlesWithNoStandingSplitDemand)
{
    const uint32_t cap = kSphereBaseDepth + kMaxDecodeSubdiv;
    CBTInstance inst;
    ASSERT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(inst.InitializeRoots(kDomainSpherical));
    CBTClassifyDesc c{};
    c.Mode = kClassifyScreenSpace;
    c.TargetDepth = cap;
    c.NearFieldGate = 1u;
    CBTFrameParams p;
    BuildPlanetParams(p);

    uint32_t frame = 0;
    for (uint32_t i = 0; i < kDescendFrames; ++i, ++frame)
    {
        PlanetPoseAt(p, cap, std::max(kWalkAltM, 300.0f * std::pow(0.96f, static_cast<float>(i))));
        c.GateVertexEval = (frame == 0u) ? 0u : 1u;
        RunFrame(inst, c, p, frame);
    }
    PlanetPoseAt(p, cap, kWalkAltM);
    for (uint32_t i = 0; i < kSettleFrames; ++i, ++frame)
    {
        c.GateVertexEval = 1u;
        RunFrame(inst, c, p, frame);
    }

    const TailReading t = RunTail(inst, c, p, frame, 40u);
    const CBTTessellationStats s = inst.ReadTessellationStats();
    const double occ = s.PoolSize ? static_cast<double>(s.LiveCount) / s.PoolSize : 0.0;
    std::printf("[nf:walk] occ=%.4f free=%d | splitDemand=%d splitServed=%d (tailMax=%d) | "
                "mergeDemand=%d mergeServed=%d (tailMax=%d) | refusedNeed=%lld liveSpread=%u\n",
                occ, s.FreeCount, t.SplitDemand, t.SplitServed, t.SplitServedMax, t.MergeDemand,
                t.MergeServed, t.MergeServedMax, static_cast<long long>(t.RefusedNeed), t.LiveMax - t.LiveMin);

    EXPECT_EQ(ValidationErrors(inst), 0u) << "the walking pose must stay conforming";
    EXPECT_EQ(t.RefusedNeed, 0) << "splits are refused for want of slots at this pose";
    EXPECT_EQ(t.SplitDemand, 0) << "the walking pose holds " << t.SplitDemand << " split candidates ("
                                << t.SplitServedMax << " served at most per frame) against " << s.FreeCount
                                << " free slots: the near-field bound does not terminate";
    EXPECT_EQ(t.LiveMax - t.LiveMin, 0u) << "the live count moves across a still 40-frame tail";
    inst.Shutdown();
}

namespace
{
// A plane that rises kSlopeRiseM over kSlopeSizeM along +X (slope 3). The target lies between a split edge up
// the slope at h = 0.25 m (0.79 m) and its legs over CBT_NEAR_FIELD_MERGE_FRAC (0.59 m), so a merge on each
// child's own edge makes a parent that the target splits again.
constexpr float kSlopeSizeM = 64.0f;
constexpr float kSlopeRiseM = 192.0f;
constexpr uint32_t kSlopeTileRes = 65u;
constexpr uint32_t kSlopeMaxDepth = 24u;
constexpr float kSlopeTargetM = 0.676f;
constexpr float kSlopeEyeAboveGroundM = 4.0f;
// The eye-plane pixel term merges no near-field facet: only the world target decides the merge.
constexpr float kSlopeMergePx = 0.01f;

std::vector<float> SlopeLattice()
{
    std::vector<float> lattice(static_cast<size_t>(kSlopeTileRes) * kSlopeTileRes);
    for (uint32_t z = 0; z < kSlopeTileRes; ++z)
        for (uint32_t x = 0; x < kSlopeTileRes; ++x)
            lattice[static_cast<size_t>(z) * kSlopeTileRes + x] =
                static_cast<float>(x) / static_cast<float>(kSlopeTileRes - 1u);
    return lattice;
}

// The eye above the middle of the slope, looking level along `forward`, so the eye plane cuts the slope and the
// facets across it take a near-field branch.
void BuildSlopeParams(CBTFrameParams& p, const Vector3& forward)
{
    using namespace GameEngine::Mathematics;
    p = CBTFrameParams{};
    p.Screen[0] = kScreenW;
    p.Screen[1] = kScreenH;
    p.Screen[2] = kSplitPx;
    p.Screen[3] = kSlopeMergePx;
    p.TerrainSize[0] = kSlopeSizeM;
    p.TerrainSize[1] = kSlopeSizeM;
    p.TerrainSize[2] = kSlopeRiseM;
    p.TerrainOrigin[2] = static_cast<float>(kSlopeMaxDepth);

    const Vector3 eye(kSlopeSizeM * 0.5f, kSlopeRiseM * 0.5f + kSlopeEyeAboveGroundM, kSlopeSizeM * 0.5f);
    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(1.05f, kScreenW / kScreenH, 0.5f, 20000.0f);
    const Matrix4x4 vp = proj * MakeLookAtLH(eye, eye + forward, Vector3(0, 1, 0));
    std::memcpy(p.ViewProjRel, &vp.GetGLM()[0][0], sizeof(p.ViewProjRel));
    p.CameraPos[0] = eye.x;
    p.CameraPos[1] = eye.y;
    p.CameraPos[2] = eye.z;
    p.CameraPos[3] = 1.0f;
    p.DemandTuning[0] = kSlopeTargetM;
    p.DemandTuning[1] = kOffFrustumKeepOcc;
}
} // namespace

// A near-field pair on a slope does not split and merge in a cycle. The pixel term merges nothing here, so
// a merge served over a still tail is the cycle. The second pose turns 30 degrees toward +X: its eye plane is
// off the lattice lines, so slope facets also cross it with the apex behind it.
TEST_F(CBTNearFieldMerge, SlopedNearFieldPairDoesNotSplitAndMergeInACycle)
{
    RunSlopedNearFieldTail(Vector3(0.0f, 0.0f, 1.0f), false);
    RunSlopedNearFieldTail(Vector3(0.5f, 0.0f, 0.8660254f), true);
}

// One still pose of SlopedNearFieldPairDoesNotSplitAndMergeInACycle; `apexBehindPose` requires leaves on the
// apex-behind-eye branch.
void CBTNearFieldMerge::RunSlopedNearFieldTail(const Vector3& forward, bool apexBehindPose)
{
    SCOPED_TRACE(testing::Message() << "forward (" << forward.x << ", " << forward.y << ", " << forward.z << ")");
    CBTInstance inst;
    ASSERT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(inst.InitializeRoots(kDomainPlanar));
    ReliefAtlasSource slope(*m_Device, inst, kSlopeTileRes, SlopeLattice());
    ASSERT_TRUE(slope.IsArmed()) << "the atlas bound no height source, so the plane is flat";
    CBTClassifyDesc c{};
    c.Mode = kClassifyScreenSpace;
    c.TargetDepth = kSlopeMaxDepth;
    c.NearFieldGate = 1u;
    CBTFrameParams p;
    BuildSlopeParams(p, forward);
    slope.Apply(p);

    uint32_t frame = 0;
    for (uint32_t i = 0; i < kDescendFrames; ++i, ++frame)
    {
        c.GateVertexEval = (frame == 0u) ? 0u : 1u;
        RunFrame(inst, c, p, frame);
    }
    const uint64_t nearField = CountNearFieldBelow(inst, p, kSlopeTargetM * kOneLebLevel, true);
    const uint64_t apexBehind = CountApexBehindEye(inst, p);
    const TailReading t = RunTail(inst, c, p, frame, 40u);
    std::printf("[nf:slope] live=%u..%u nearField=%llu apexBehind=%llu | splitServedMax=%d mergeServedMax=%d | "
                "splitDemand=%d mergeDemand=%d\n",
                t.LiveMin, t.LiveMax, static_cast<unsigned long long>(nearField),
                static_cast<unsigned long long>(apexBehind), t.SplitServedMax, t.MergeServedMax, t.SplitDemand,
                t.MergeDemand);

    ASSERT_GT(nearField, 100u) << "no near-field population on the slope: the branch under test is idle";
    if (apexBehindPose)
    {
        ASSERT_GT(apexBehind, 0u) << "no facet crosses the eye plane with its apex behind it";
    }
    EXPECT_EQ(ValidationErrors(inst), 0u) << "the slope must stay conforming";
    EXPECT_EQ(t.MergeServedMax, 0) << "a still tail merges near-field pairs whose parent the target splits again";
    EXPECT_EQ(t.LiveMax - t.LiveMin, 0u) << "the live count moves across a still 40-frame tail";
    inst.Shutdown();
}
