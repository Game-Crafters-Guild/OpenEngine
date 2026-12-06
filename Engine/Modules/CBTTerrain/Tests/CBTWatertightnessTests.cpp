// Watertightness of the live tree under the PRODUCTION classify over a camera path, audited on
// the CPU from the HeapIDs (CBTTreeAudit) after the updates — the invariant a hole in the drawn
// terrain violates. The decode-golden oracle covers the deterministic depth-target metric with no
// camera; these suites audit the tree the shipped screen-space model builds while a camera crosses
// LOD transitions, steep relief, the terrain edge, a teleport, and a live height edit through the
// C5 dirty-rect path, and on the closed sphere across an orbit-to-surface descent.
//
//   PlanarCameraPathStaysWatertight — the shipped walking model (perspective, relief at the
//     shipped heightScale, demand tuning, priority ordering, near-field gate, pool pressure) over
//     ten poses plus an edit, audited on the first, second, fourth and last frame of each pose.
//   SphericalCameraPathStaysWatertight — the planet from orbit to a tangent walk; every edge of
//     the closed manifold must have exactly two owners, cube edges included.
//   CBTPathDeterminism — the same path from the same roots twice; the logical tree (the live
//     HeapID multiset, slot placement ignored) must agree on every frame.
//   WideViewDownwardPoseSettlesThePool — the planar off-frustum gate at views whose ungated
//     off-frustum field does not fit (after a walk, and near nadir from 10 to 20 m): occupancy must
//     settle instead of cycling between a refill and a merge cascade, and the tree it rests on must
//     be watertight.
//   CBTTreeAuditRedStates — the audit itself: one read-back tree damaged once per defect class
//     (a dropped bisector, a T-junction, an overlap, a duplicated or malformed leaf, a mis-written
//     corner, a foreign link, a zombie bit, a broken draw stream), each of which it must report.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "CBTTerrain/CBTDeepDecode.h"
#include "CBTTerrain/CBTDemandTuning.h"
#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTNearBias.h"
#include "CBTTerrain/CBTSphereRoots.h"
#include "CBTTerrain/CBTTreeAudit.h"
#include "CBTReliefHeightSource.h"
#include "CBTTestHarness.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Core/CommandList.h"
#include "Types/Types.h"

#include <ankerl/unordered_dense.h>

using namespace GameEngine::CBTTerrain;
using namespace GameEngine::CBTTerrain::Test;
using namespace GameEngine::Rendering;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;

namespace
{
constexpr float kScreenW = 1600.0f;
constexpr float kScreenH = 900.0f;
// The tex_planar_notex live pose (CBTPlanarDemandGateTests): 1024 m, auto MaxDepth 23, an 8 px split
// threshold at kScreenH rows (the shipped default of 11 applies 9.17 px there), and the ComposedIsland
// heightScale of 60 the census's relief arm runs.
constexpr float kSizeM = 1024.0f;
constexpr uint32_t kMaxDepth = 23u;
constexpr float kSplitPx = 8.0f;
constexpr float kMergePx = kSplitPx * 0.5f; // CBTRenderFeature: the hysteresis band
constexpr float kHeightScale = 60.0f;
constexpr uint32_t kReliefDim = 512u;
constexpr uint32_t kFramesPerPose = 12u;
// The frames audited within a pose: the teleport frame, the first settle, one mid-settle, and the
// converged tail. Every frame is validated by the GPU kernel; the CPU audit is the expensive one.
constexpr std::array<uint32_t, 4> kAuditFrames = {0u, 1u, 3u, kFramesPerPose - 1u};
constexpr float kEyeHeightM = 2.0f;

// Sphere arm: the R=1000 planet the cross-face oracles run, at the shipped octave count.
constexpr TestPlanet kPlanet{1000.0f, 8.0f, 5.0f, 4u};
constexpr uint32_t kPlanetCapSubdiv = 16u;

struct Pose
{
    const char* Label;
    Vector3 Eye;
    Vector3 Target;
    Vector3 Up;
};

// The relief the test texture holds (MakeReliefHeightTexture), in world metres, so a walking
// pose can stand on the ground rather than under it.
float ReliefHeightAt(float u, float v)
{
    float amp = 0.5f, sum = 0.0f, norm = 0.0f;
    for (uint32_t octave = 0; octave < 6u; ++octave)
    {
        sum += amp * ReliefSmoothNoiseAt(u, v, 4u << octave);
        norm += amp;
        amp *= 0.5f;
    }
    return sum / norm * kHeightScale;
}

Vector3 Ground(float x, float z, float above)
{
    return Vector3(x, ReliefHeightAt(x / kSizeM, z / kSizeM) + above, z);
}

// The steepest point of the relief on a coarse scan: the pose that puts a near-vertical facet
// under the camera.
Vector3 SteepestGround()
{
    constexpr uint32_t kScan = 64u;
    constexpr float kStep = kSizeM / kScan;
    float best = -1.0f;
    Vector3 at(kSizeM * 0.5f, 0.0f, kSizeM * 0.5f);
    for (uint32_t j = 2; j + 2 < kScan; ++j)
        for (uint32_t i = 2; i + 2 < kScan; ++i)
        {
            const float x = (static_cast<float>(i) + 0.5f) * kStep;
            const float z = (static_cast<float>(j) + 0.5f) * kStep;
            const float gx = Ground(x + kStep, z, 0.0f).y - Ground(x - kStep, z, 0.0f).y;
            const float gz = Ground(x, z + kStep, 0.0f).y - Ground(x, z - kStep, 0.0f).y;
            const float g = std::sqrt(gx * gx + gz * gz);
            if (g > best)
            {
                best = g;
                at = Vector3(x, 0.0f, z);
            }
        }
    return at;
}

std::vector<Pose> PlanarPath()
{
    const Vector3 up(0.0f, 1.0f, 0.0f);
    const Vector3 steep = SteepestGround();
    const Vector3 steepEye = Ground(steep.x - 6.0f, steep.z, kEyeHeightM);
    std::vector<Pose> path;
    const Vector3 walk = Ground(512.0f, 512.0f, kEyeHeightM);
    path.push_back({"walk-centre", walk, walk + Vector3(0.0f, 0.0f, 1.0f), up});
    path.push_back({"walk-yaw", walk, walk + Vector3(1.0f, 0.0f, 0.0f), up});
    path.push_back({"look-down", Ground(512.0f, 512.0f, 30.0f),
                    Ground(512.0f, 512.0f, 30.0f) + Vector3(0.0f, -0.87f, 0.5f), up});
    path.push_back({"fly-mid", Vector3(300.0f, 300.0f, 300.0f), Vector3(700.0f, 0.0f, 700.0f), up});
    path.push_back({"edge-out", Ground(1010.0f, 512.0f, 3.0f),
                    Ground(1010.0f, 512.0f, 3.0f) + Vector3(1.0f, 0.0f, 0.0f), up});
    path.push_back({"edge-in", Vector3(1150.0f, 20.0f, 512.0f), Vector3(900.0f, 0.0f, 512.0f), up});
    path.push_back({"teleport-corner", Ground(60.0f, 60.0f, kEyeHeightM),
                    Ground(60.0f, 60.0f, kEyeHeightM) + Vector3(0.0f, 0.0f, 1.0f), up});
    path.push_back({"steep", steepEye, Ground(steep.x + 6.0f, steep.z, 0.0f), up});
    path.push_back({"orbit-down", Vector3(512.0f, 2000.0f, 512.0f), Vector3(512.0f, 0.0f, 512.0f),
                    Vector3(0.0f, 0.0f, 1.0f)});
    path.push_back({"corner-grazing", Ground(5.0f, 5.0f, 1.0f), Vector3(1024.0f, 0.0f, 1024.0f), up});
    return path;
}

void PlanarParams(CBTFrameParams& p, const Pose& pose)
{
    using namespace GameEngine::Mathematics;
    p = CBTFrameParams{};
    p.Screen[0] = kScreenW;
    p.Screen[1] = kScreenH;
    p.Screen[2] = kSplitPx;
    p.Screen[3] = kMergePx;
    p.TerrainSize[0] = kSizeM;
    p.TerrainSize[1] = kSizeM;
    p.TerrainSize[2] = kHeightScale;
    p.TerrainSize[3] = 0.0f;
    p.TerrainOrigin[2] = static_cast<float>(kMaxDepth);

    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(1.05f, kScreenW / kScreenH, 0.5f, 20000.0f);
    const Matrix4x4 vp = proj * MakeLookAtLH(pose.Eye, pose.Target, pose.Up);
    std::memcpy(p.ViewProjRel, &vp.GetGLM()[0][0], sizeof(p.ViewProjRel));
    p.CameraPos[0] = pose.Eye.x;
    p.CameraPos[1] = pose.Eye.y;
    p.CameraPos[2] = pose.Eye.z;
    p.CameraPos[3] = 1.0f;

    const CBTNearBiasRadii nb = ComputeNearBiasRadii(pose.Eye.y);
    p.NearBias[0] = 1.0f;
    p.NearBias[1] = nb.NearRadius;
    p.NearBias[2] = nb.FarRadius;
    p.NearBias[3] = kNearBiasMaxCoarsen;
    p.DemandTuning[0] = kNearFieldFacetTargetM;
    p.DemandTuning[1] = kOffFrustumKeepOcc;
    p.DemandTuning[2] = kEdgeRescueTpeMul * kSplitPx;
    p.DemandTuning[3] = kEdgeRescueOcc;
    p.PriorityParams[0] = 1.0f;
    p.PriorityParams[1] = kPriorityRampStartOcc;
    p.PriorityParams[2] = kPriorityMaxAreaFloorPx2;
    p.PriorityParams[3] = kPriorityKeepLargeNdc;
}

std::vector<Pose> SpherePath()
{
    const float r = kPlanet.RadiusM;
    const Vector3 centre(0.0f, 0.0f, 0.0f);
    const Vector3 surface(0.0f, 0.0f, -(r + kEyeHeightM));
    std::vector<Pose> path;
    path.push_back({"orbit", Vector3(0.0f, 0.0f, -3.0f * r), centre, Vector3(0.0f, 1.0f, 0.0f)});
    path.push_back({"descent", Vector3(0.0f, 0.0f, -(r + 300.0f)), centre, Vector3(0.0f, 1.0f, 0.0f)});
    path.push_back({"approach", Vector3(0.0f, 0.0f, -(r + 60.0f)), centre, Vector3(0.0f, 1.0f, 0.0f)});
    path.push_back({"surface-tangent", surface, surface + Vector3(1.0f, 0.0f, 0.0f),
                    Vector3(0.0f, 0.0f, -1.0f)});
    path.push_back({"surface-yaw", surface, surface + Vector3(0.0f, 1.0f, 0.05f),
                    Vector3(0.0f, 0.0f, -1.0f)});
    // A cube edge in the near field: the eye above the (+X,-Z) edge, looking along it.
    const Vector3 edgeEye = Vector3(1.0f, 0.0f, -1.0f) * (r + 5.0f) / std::sqrt(2.0f);
    path.push_back({"cube-edge", edgeEye, edgeEye + Vector3(0.0f, 1.0f, 0.0f),
                    Vector3(1.0f, 0.0f, -1.0f) / std::sqrt(2.0f)});
    path.push_back({"climb-out", Vector3(0.0f, 0.0f, -(r + 1500.0f)), centre, Vector3(0.0f, 1.0f, 0.0f)});
    return path;
}

void SphereParams(CBTFrameParams& p, const Pose& pose)
{
    p = CBTFrameParams{};
    WritePlanet(p, kPlanet);
    WriteCameraFrame(p, {pose.Eye, pose.Target, pose.Up, 1.2f, 0.5f, 100000.0f, kSplitPx,
                         kSphereBaseDepth + kPlanetCapSubdiv});
    WriteShippedSphereDemandShaping(p, kEyeHeightM);
    WriteShippedPriority(p);
}

// The classify the editor ships (CBTUpdateSystem): screen-space, every gate on.
CBTClassifyDesc ProductionClassify(uint32_t maxDepth)
{
    CBTClassifyDesc c{};
    c.Mode = kClassifyScreenSpace;
    c.TargetDepth = maxDepth;
    c.GateVertexEval = 1u;
    c.NearFieldGate = 1u;
    c.PoolPressure = 1u;
    return c;
}

std::string Describe(const CBTTreeAuditResult& a)
{
    std::ostringstream s;
    s << "live=" << a.LiveCount << " maxDepth=" << a.MaxDepth
      << " nonConformingEdges=" << a.NonConformingEdges << " overlappingLeaves=" << a.OverlappingLeaves
      << " incompleteRoots=" << a.IncompleteRoots << " malformedLeaves=" << a.MalformedLeaves
      << " nonReciprocalLinks=" << a.NonReciprocalLinks << " staleCornerUVs=" << a.StaleCornerUVs
      << " zombies=" << a.Zombies << " streamAllErrors=" << a.StreamAllErrors
      << " streamVisibleErrors=" << a.StreamVisibleErrors;
    if (!a.SampleBadHeapIds.empty())
    {
        s << " sample=[";
        for (uint64_t h : a.SampleBadHeapIds)
            s << h << ' ';
        s << ']';
    }
    return s.str();
}

// One update recorded on its own command list and waited on, so the next readback sees its tail.
void RecordAndWait(IDevice& device, CBTInstance& inst, const CBTClassifyDesc& desc,
                   const CBTFrameParams& params, uint32_t frame)
{
    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    inst.RecordUpdate(*cl, desc, params, frame);
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
}

// Overwrite a texel rectangle of the R32_FLOAT relief texture with one value — a plateau — the way
// a sculpt bake lands in the unified heightmap. The region copy needs the texture's resting state
// (a whole-texture Undefined transition would discard the untouched texels).
void RaisePlateau(IDevice& device, TextureHandle tex, uint32_t x0, uint32_t y0, uint32_t w,
                  uint32_t h, float value)
{
    std::vector<float> data(static_cast<size_t>(w) * h, value);
    const size_t bytes = data.size() * sizeof(float);
    BufferHandle staging = device.CreateUploadBuffer(bytes, "CBT.Test.PlateauStaging");
    device.UpdateBuffer(staging, 0, bytes, data.data());
    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->CopyBufferToTextureSubresource(staging, tex, 0, 0, w, h, 0, static_cast<size_t>(w) * sizeof(float),
                                       1, 0, x0, y0, ResourceState::ShaderResource);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest,
                                                      ResourceState::ShaderResource));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    device.DestroyBuffer(staging);
}
} // namespace

class CBTWatertightness : public ::testing::Test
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
        if (m_Relief.IsValid() && m_Device)
            m_Device->DestroyTexture(m_Relief);
        m_KernelSet.Shutdown();
        if (m_Device)
            m_Device->Shutdown();
    }

    void RunFrame(CBTInstance& inst, const CBTClassifyDesc& desc, const CBTFrameParams& params,
                  uint32_t frame)
    {
        RecordAndWait(*m_Device, inst, desc, params, frame);
    }

    // The relief texture, created once per test and kept so the edit arm can overwrite a region.
    void CreateRelief()
    {
        m_Relief = MakeReliefHeightTexture(*m_Device, kReliefDim);
        ASSERT_TRUE(m_Relief.IsValid());
    }

    // Bound to every ring slot, so any frame index samples the relief.
    void BindRelief(CBTInstance& inst)
    {
        for (uint32_t slot = 0; slot < kCBTFrameParamsRing; ++slot)
            inst.SetHeightSource(slot, m_Relief);
    }

    // The CPU audit plus the GPU kernel's own counters, at one instant.
    void ExpectClean(CBTInstance& inst, const char* label, uint32_t frame)
    {
        const CBTTreeSnapshot snap = ReadTreeSnapshot(inst, true);
        const CBTTreeAuditResult a = AuditTree(snap);
        std::printf("[watertight] %-16s frame %2u %s\n", label, frame, Describe(a).c_str());
        EXPECT_TRUE(a.Clean()) << label << " frame " << frame << ": " << Describe(a);
        EXPECT_EQ(inst.ReadValidationErrorCount(), 0u) << label << " frame " << frame;
        EXPECT_EQ(inst.ReadValidationCounter(kValidationBudgetCounter), 0u) << label << " frame " << frame;
        EXPECT_EQ(inst.ReadValidationCounter(kValidationZombieCounter), 0u) << label << " frame " << frame;
        EXPECT_EQ(inst.ReadValidationCounter(kValidationCompactCounter), 0u) << label << " frame " << frame;
    }

    // Run one pose for kFramesPerPose updates, auditing the frames in kAuditFrames.
    void RunPose(CBTInstance& inst, CBTClassifyDesc& classify, const CBTFrameParams& params,
                 const char* label, uint32_t& frameCounter, bool audit)
    {
        for (uint32_t f = 0; f < kFramesPerPose; ++f, ++frameCounter)
        {
            RunFrame(inst, classify, params, frameCounter);
            // An edit rect is consumed by the one classify it is handed to (CBTUpdateSystem).
            classify.TexelCells.Clear();
            if (audit && std::find(kAuditFrames.begin(), kAuditFrames.end(), f) != kAuditFrames.end())
                ExpectClean(inst, label, f);
        }
    }

    std::unique_ptr<IDevice> m_Device;
    CBTKernelSet m_KernelSet;
    TextureHandle m_Relief;
};

TEST_F(CBTWatertightness, PlanarCameraPathStaysWatertight)
{
    CBTInstance inst;
    ASSERT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(inst.InitializeRoots(kDomainPlanar));
    CreateRelief();
    if (HasFatalFailure())
        return;
    BindRelief(inst);

    CBTClassifyDesc classify = ProductionClassify(kMaxDepth);
    uint32_t frame = 0;
    CBTFrameParams p{};
    const std::vector<Pose> path = PlanarPath();
    for (const Pose& pose : path)
    {
        PlanarParams(p, pose);
        RunPose(inst, classify, p, pose.Label, frame, true);
        if (HasFatalFailure())
            return;
    }

    // A live edit under the walking camera: a plateau in the middle of the terrain, handed to
    // Classify as the C5 dirty rect (one texel of apron, as CBTUpdateSystem publishes it), then
    // a walk onto it while the crease re-tessellates.
    constexpr uint32_t kPlateauX = 260u, kPlateauY = 268u, kPlateauSize = 24u;
    RaisePlateau(*m_Device, m_Relief, kPlateauX, kPlateauY, kPlateauSize, kPlateauSize, 0.9f);
    const float invDim = 1.0f / static_cast<float>(kReliefDim);
    classify.TexelCells.Mark(GameEngine::Mathematics::Rect::FromEdges(
        (static_cast<float>(kPlateauX) - 1.0f) * invDim,
        (static_cast<float>(kPlateauY) - 1.0f) * invDim,
        (static_cast<float>(kPlateauX + kPlateauSize) + 1.0f) * invDim,
        (static_cast<float>(kPlateauY + kPlateauSize) + 1.0f) * invDim));
    const Vector3 walk = Ground(512.0f, 512.0f, kEyeHeightM);
    const Pose editPose{"edit-walk", walk, walk + Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f)};
    PlanarParams(p, editPose);
    RunPose(inst, classify, p, editPose.Label, frame, true);
    const Vector3 onPlateau(544.0f, 0.9f * kHeightScale + kEyeHeightM, 545.0f);
    const Pose plateauPose{"edit-onto", onPlateau, onPlateau + Vector3(0.0f, -0.3f, 1.0f),
                           Vector3(0.0f, 1.0f, 0.0f)};
    PlanarParams(p, plateauPose);
    RunPose(inst, classify, p, plateauPose.Label, frame, true);
}

TEST_F(CBTWatertightness, SphericalCameraPathStaysWatertight)
{
    CBTInstance inst;
    ASSERT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(inst.InitializeRoots(kDomainSpherical));

    CBTClassifyDesc classify = ProductionClassify(kSphereBaseDepth + kPlanetCapSubdiv);
    classify.PoolPressure = 0u; // Kernel_Reset pins the planar controller at step 0 on the sphere
    uint32_t frame = 0;
    CBTFrameParams p{};
    for (const Pose& pose : SpherePath())
    {
        SphereParams(p, pose);
        RunPose(inst, classify, p, pose.Label, frame, true);
        if (HasFatalFailure())
            return;
    }
}

// Determinism. Split admission is a function of the tree and the pose only, never of the order in
// which the GPU runs the split candidates, so the LOGICAL tree (the live HeapID multiset, slot
// placement ignored) must be the same in two runs of one path on every frame, and no split may take
// more slots than the pool holds.
namespace
{
struct FrameTrace
{
    std::vector<uint64_t> Signature;
    std::vector<uint32_t> Live;
    std::vector<int32_t> OverflowTotal; // cumulative over-committed splits (kWQOverflowCounter)
};
} // namespace

class CBTPathDeterminism : public CBTWatertightness
{
  protected:
    FrameTrace TracePath(float splitPx, const std::vector<Pose>& path)
    {
        FrameTrace trace;
        CBTInstance inst;
        EXPECT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
        EXPECT_TRUE(inst.InitializeRoots(kDomainPlanar));
        BindRelief(inst);
        CBTClassifyDesc classify = ProductionClassify(kMaxDepth);
        uint32_t frame = 0;
        CBTFrameParams p{};
        for (const Pose& pose : path)
        {
            PlanarParams(p, pose);
            p.Screen[2] = splitPx;
            p.Screen[3] = splitPx * 0.5f;
            p.DemandTuning[2] = kEdgeRescueTpeMul * splitPx;
            for (uint32_t f = 0; f < kFramesPerPose; ++f, ++frame)
            {
                RunFrame(inst, classify, p, frame);
                const CBTTreeSnapshot snap = ReadTreeSnapshot(inst, false);
                trace.Signature.push_back(TreeSignature(snap));
                trace.Live.push_back(snap.AllCount);
                trace.OverflowTotal.push_back(inst.ReadTessellationStats().OverflowTotal);
            }
        }
        return trace;
    }

    // First frame whose signature differs, or the frame count when the runs agree throughout.
    static size_t FirstDivergence(const FrameTrace& a, const FrameTrace& b)
    {
        const size_t n = std::min(a.Signature.size(), b.Signature.size());
        for (size_t i = 0; i < n; ++i)
            if (a.Signature[i] != b.Signature[i])
                return i;
        return n;
    }
};

TEST_F(CBTPathDeterminism, ShippedTargetIsDeterministicOnEveryFrame)
{
    CreateRelief();
    if (HasFatalFailure())
        return;
    const std::vector<Pose> path = PlanarPath();
    const FrameTrace a = TracePath(kSplitPx, path);
    const FrameTrace b = TracePath(kSplitPx, path);
    ASSERT_EQ(a.Signature.size(), b.Signature.size());
    const size_t first = FirstDivergence(a, b);
    for (size_t i = 0; i < a.Signature.size(); ++i)
    {
        const bool show = i < 4u || (i + 2u >= first && i <= first + 2u) || (i % kFramesPerPose) == kFramesPerPose - 1u;
        if (show)
            std::printf("[determinism] frame %3zu %-16s live %7u/%7u overflow %9d/%9d %s\n", i,
                        path[i / kFramesPerPose].Label, a.Live[i], b.Live[i], a.OverflowTotal[i],
                        b.OverflowTotal[i], a.Signature[i] == b.Signature[i] ? "same" : "DIFFERENT");
    }
    EXPECT_EQ(a.OverflowTotal.back(), 0) << "a split took slots that the pool did not have";
    EXPECT_EQ(b.OverflowTotal.back(), 0);
    EXPECT_EQ(first, a.Signature.size()) << "the logical tree differs between two runs at frame " << first;
}

// The audit's red states. Every test above rests on CBTTreeAudit: an audit that went blind to one
// defect class would leave them all green. One real tree (the fly-mid pose after a settle) is read
// back once for the suite; each case damages a copy the way its defect would, keeping every other
// buffer consistent, and asserts the audit names that defect. The untouched snapshot audits clean.
namespace
{
constexpr uint32_t kRedStateSettleFrames = 12u;
constexpr uint32_t kNotFound = 0xFFFFFFFFu;
// A few levels below the roots, so the damaged leaf is one small facet of a refined region.
constexpr uint32_t kRedStateMinSubdiv = 4u;
// Far enough along the slot order that the foreign leaf is not the damaged leaf's neighbour.
constexpr uint32_t kForeignLinkSkip = 400u;

// No corner on the terrain boundary, so every edge of the leaf has a live neighbour across it (a
// boundary edge splits into two boundary edges and opens no T-junction). Reads the cached corners,
// which equal the decode in the clean snapshot.
bool IsInteriorLeaf(const CBTTreeSnapshot& tree, uint32_t slot)
{
    const CBTVertexData& v = tree.Vertices[slot];
    const float cornerU[3] = {v.Corner0[3], v.Corner1[3], v.Corner2[3]};
    for (uint32_t k = 0; k < 3u; ++k)
        if (cornerU[k] <= 0.0f || cornerU[k] >= 1.0f || v.Meta[k] <= 0.0f || v.Meta[k] >= 1.0f)
            return false;
    return true;
}

// The `skip`-th interior live slot at least kRedStateMinSubdiv below the roots, so distinct cases
// damage distinct leaves.
uint32_t FindDeepLiveSlot(const CBTTreeSnapshot& tree, uint32_t skip)
{
    for (uint32_t slot = 0; slot < tree.PoolSize; ++slot)
    {
        const uint64_t h = tree.HeapIds[slot];
        const uint32_t depth = static_cast<uint32_t>(std::bit_width(h)) - 1u;
        if (h != kFreeSlotHeapID && depth >= tree.BaseDepth + kRedStateMinSubdiv && IsInteriorLeaf(tree, slot) &&
            skip-- == 0u)
            return slot;
    }
    return kNotFound;
}

uint32_t FindFreeSlot(const CBTTreeSnapshot& tree, uint32_t skip)
{
    for (uint32_t slot = 0; slot < tree.PoolSize; ++slot)
        if (tree.HeapIds[slot] == kFreeSlotHeapID && skip-- == 0u)
            return slot;
    return kNotFound;
}

// Writes a slot's HeapID and keeps its occupancy bit in step, as Allocate and Simplify do.
void SetSlotHeapId(CBTTreeSnapshot& tree, uint32_t slot, uint64_t h)
{
    const uint32_t bit = 1u << (slot % 32u);
    tree.HeapIds[slot] = h;
    if (h != kFreeSlotHeapID)
        tree.Bitfield[slot / 32u] |= bit;
    else
        tree.Bitfield[slot / 32u] &= ~bit;
}

void RemoveFromStream(std::vector<uint32_t>& stream, uint32_t& count, uint32_t slot)
{
    const auto end = stream.begin() + count;
    const auto it = std::find(stream.begin(), end, slot);
    if (it == end)
        return;
    stream.erase(it);
    --count;
}

void AppendToStream(std::vector<uint32_t>& stream, uint32_t& count, uint32_t slot)
{
    stream.resize(count);
    stream.push_back(slot);
    ++count;
}

// A new live slot carrying `h`, in the ALL stream and, when the copied flags say VISIBLE, the
// VISIBLE stream.
void AddLiveSlot(CBTTreeSnapshot& tree, uint32_t slot, uint64_t h, const CBTBisectorData& bisector)
{
    SetSlotHeapId(tree, slot, h);
    tree.Bisectors[slot] = bisector;
    AppendToStream(tree.IndicesAll, tree.AllCount, slot);
    if ((bisector.Flags & kFlagVisible) != 0u)
        AppendToStream(tree.IndicesVisible, tree.VisibleCount, slot);
}
} // namespace

class CBTTreeAuditRedStates : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        std::unique_ptr<IDevice> device = MakeHeadlessDevice();
        if (!device || !device->GetCapabilities().supportsShaderInt64)
        {
            s_SkipReason = device ? "device lacks shaderInt64" : "no headless Vulkan device";
            if (device)
                device->Shutdown();
            return;
        }
        CBTKernelSet kernels;
        if (!kernels.Initialize(*device, ShaderOutputDir()))
        {
            s_SkipReason = "cbt_kernels.comp.spv missing (glslc unavailable at build)";
            device->Shutdown();
            return;
        }
        {
            CBTInstance inst;
            if (inst.Initialize(*device, kernels) && inst.InitializeRoots(kDomainPlanar))
            {
                const TextureHandle relief = MakeReliefHeightTexture(*device, kReliefDim);
                for (uint32_t slot = 0; slot < kCBTFrameParamsRing; ++slot)
                    inst.SetHeightSource(slot, relief);
                const CBTClassifyDesc classify = ProductionClassify(kMaxDepth);
                CBTFrameParams params{};
                for (const Pose& pose : PlanarPath())
                    if (std::strcmp(pose.Label, "fly-mid") == 0)
                        PlanarParams(params, pose);
                for (uint32_t frame = 0; frame < kRedStateSettleFrames; ++frame)
                    RecordAndWait(*device, inst, classify, params, frame);
                s_Base = std::make_unique<CBTTreeSnapshot>(ReadTreeSnapshot(inst, true));
                device->DestroyTexture(relief);
            }
        }
        kernels.Shutdown();
        device->Shutdown();
    }
    static void TearDownTestSuite() { s_Base.reset(); }

    void SetUp() override
    {
        if (!s_SkipReason.empty())
            GTEST_SKIP() << s_SkipReason;
        ASSERT_NE(s_Base, nullptr) << "the CBT instance failed to initialize";
        m_Tree = *s_Base;
    }

    // A deep live slot of the copy; distinct `skip` values give distinct leaves.
    uint32_t DeepLive(uint32_t skip) const
    {
        const uint32_t slot = FindDeepLiveSlot(m_Tree, skip);
        EXPECT_NE(slot, kNotFound) << "the settled tree has too few deep leaves";
        return slot;
    }
    uint32_t Free(uint32_t skip) const
    {
        const uint32_t slot = FindFreeSlot(m_Tree, skip);
        EXPECT_NE(slot, kNotFound) << "the pool has no free slot";
        return slot;
    }
    CBTTreeAuditResult Audit(const char* label) const
    {
        const CBTTreeAuditResult audit = AuditTree(m_Tree);
        std::printf("[audit-red] %-22s %s\n", label, Describe(audit).c_str());
        return audit;
    }

    static std::unique_ptr<CBTTreeSnapshot> s_Base;
    static std::string s_SkipReason;
    CBTTreeSnapshot m_Tree;
};

std::unique_ptr<CBTTreeSnapshot> CBTTreeAuditRedStates::s_Base;
std::string CBTTreeAuditRedStates::s_SkipReason;

TEST_F(CBTTreeAuditRedStates, UntouchedSnapshotAuditsClean)
{
    const CBTTreeAuditResult audit = Audit("untouched");
    EXPECT_TRUE(audit.Clean()) << Describe(audit);
    EXPECT_GT(audit.LiveCount, 1000u) << "the settled tree is too small to damage meaningfully";
}

TEST_F(CBTTreeAuditRedStates, DroppedBisectorLeavesTheRootIncomplete)
{
    const uint32_t slot = DeepLive(0u);
    ASSERT_NE(slot, kNotFound);
    SetSlotHeapId(m_Tree, slot, kFreeSlotHeapID);
    RemoveFromStream(m_Tree.IndicesAll, m_Tree.AllCount, slot);
    RemoveFromStream(m_Tree.IndicesVisible, m_Tree.VisibleCount, slot);
    const CBTTreeAuditResult audit = Audit("dropped-bisector");
    EXPECT_GT(audit.IncompleteRoots, 0u);
    EXPECT_GT(audit.NonConformingEdges, 0u);
    EXPECT_FALSE(audit.Watertight());
}

// A leaf replaced by its two children with the neighbour across its longest edge left whole: the
// root is still tiled exactly and nothing overlaps, so only the conformity check can see it.
TEST_F(CBTTreeAuditRedStates, TJunctionFailsConformityAlone)
{
    const uint32_t slot = DeepLive(7u);
    const uint32_t spare = Free(0u);
    ASSERT_NE(slot, kNotFound);
    ASSERT_NE(spare, kNotFound);
    const uint64_t h = m_Tree.HeapIds[slot];
    SetSlotHeapId(m_Tree, slot, h << 1);
    AddLiveSlot(m_Tree, spare, (h << 1) | 1u, m_Tree.Bisectors[slot]);
    const CBTTreeAuditResult audit = Audit("t-junction");
    EXPECT_GT(audit.NonConformingEdges, 0u);
    EXPECT_EQ(audit.IncompleteRoots, 0u);
    EXPECT_EQ(audit.OverlappingLeaves, 0u);
}

TEST_F(CBTTreeAuditRedStates, LiveChildUnderALiveParentOverlaps)
{
    const uint32_t slot = DeepLive(11u);
    const uint32_t spare = Free(0u);
    ASSERT_NE(slot, kNotFound);
    ASSERT_NE(spare, kNotFound);
    AddLiveSlot(m_Tree, spare, m_Tree.HeapIds[slot] << 1, m_Tree.Bisectors[slot]);
    const CBTTreeAuditResult audit = Audit("overlap");
    EXPECT_GT(audit.OverlappingLeaves, 0u);
    EXPECT_FALSE(audit.Watertight());
}

TEST_F(CBTTreeAuditRedStates, DuplicatedLeafDoublesItsEdges)
{
    const uint32_t slot = DeepLive(13u);
    const uint32_t spare = Free(0u);
    ASSERT_NE(slot, kNotFound);
    ASSERT_NE(spare, kNotFound);
    AddLiveSlot(m_Tree, spare, m_Tree.HeapIds[slot], m_Tree.Bisectors[slot]);
    const CBTTreeAuditResult audit = Audit("duplicated-leaf");
    EXPECT_GT(audit.NonConformingEdges, 0u);
    EXPECT_GT(audit.IncompleteRoots, 0u);
}

// A HeapID shallower than the root band has no root to decode against.
TEST_F(CBTTreeAuditRedStates, HeapIdAboveTheRootBandIsMalformed)
{
    const uint32_t slot = DeepLive(3u);
    ASSERT_NE(slot, kNotFound);
    SetSlotHeapId(m_Tree, slot, uint64_t(1));
    const CBTTreeAuditResult audit = Audit("malformed");
    EXPECT_EQ(audit.MalformedLeaves, 1u);
    EXPECT_FALSE(audit.Watertight());
}

// The corner mis-write the stale-UV check exists for: every corner of one record as (u+v, u+v).
TEST_F(CBTTreeAuditRedStates, LaneSumCornerWriteIsStaleButWatertight)
{
    const uint32_t slot = DeepLive(17u);
    ASSERT_NE(slot, kNotFound);
    CBTVertexData& v = m_Tree.Vertices[slot];
    float* corners[3] = {v.Corner0, v.Corner1, v.Corner2};
    for (uint32_t k = 0; k < 3u; ++k)
    {
        const float sum = corners[k][3] + v.Meta[k];
        corners[k][3] = sum;
        v.Meta[k] = sum;
    }
    const CBTTreeAuditResult audit = Audit("lane-sum");
    EXPECT_EQ(audit.StaleCornerUVs, 1u);
    EXPECT_TRUE(audit.Watertight());
    EXPECT_FALSE(audit.Clean());
}

// The tolerance sits four decades below the finest facet edge, so a one-millionth shift is stale.
TEST_F(CBTTreeAuditRedStates, OneMillionthUShiftIsStale)
{
    const uint32_t slot = DeepLive(19u);
    ASSERT_NE(slot, kNotFound);
    m_Tree.Vertices[slot].Corner1[3] += 1e-6f;
    const CBTTreeAuditResult audit = Audit("u-shift");
    EXPECT_EQ(audit.StaleCornerUVs, 1u);
}

TEST_F(CBTTreeAuditRedStates, ForeignLinkIsNonReciprocal)
{
    const uint32_t slot = DeepLive(23u);
    ASSERT_NE(slot, kNotFound);
    // A far leaf whose own record does not already point at `slot`.
    uint32_t stranger = kNotFound;
    for (uint32_t skip = kForeignLinkSkip; stranger == kNotFound; ++skip)
    {
        const uint32_t candidate = DeepLive(skip);
        ASSERT_NE(candidate, kNotFound);
        const CBTNeighbors& n = m_Tree.Neighbors[candidate];
        if (n.Neighbor0 != slot && n.Neighbor1 != slot && n.Twin != slot)
            stranger = candidate;
    }
    m_Tree.Neighbors[slot].Neighbor0 = stranger;
    const CBTTreeAuditResult audit = Audit("foreign-link");
    EXPECT_GT(audit.NonReciprocalLinks, 0u);
    EXPECT_TRUE(audit.Watertight());
}

TEST_F(CBTTreeAuditRedStates, OccupancyBitOnAFreeSlotIsAZombie)
{
    const uint32_t spare = Free(3u);
    ASSERT_NE(spare, kNotFound);
    m_Tree.Bitfield[spare / 32u] |= 1u << (spare % 32u);
    const CBTTreeAuditResult audit = Audit("zombie");
    EXPECT_EQ(audit.Zombies, 1u);
}

TEST_F(CBTTreeAuditRedStates, LiveSlotMissingFromTheAllStream)
{
    ASSERT_GE(m_Tree.AllCount, 1u);
    RemoveFromStream(m_Tree.IndicesAll, m_Tree.AllCount, m_Tree.IndicesAll[0]);
    const CBTTreeAuditResult audit = Audit("all-stream-missing");
    EXPECT_GT(audit.StreamAllErrors, 0u);
}

TEST_F(CBTTreeAuditRedStates, DuplicatedVisibleEntry)
{
    ASSERT_GE(m_Tree.VisibleCount, 2u);
    m_Tree.IndicesVisible[1] = m_Tree.IndicesVisible[0];
    const CBTTreeAuditResult audit = Audit("visible-duplicate");
    EXPECT_GT(audit.StreamVisibleErrors, 0u);
}

// The signature names the logical tree: blind to which slot a bisector sits in, not to the tree.
TEST_F(CBTTreeAuditRedStates, SignatureIgnoresSlotsButNotTheTree)
{
    const uint64_t base = TreeSignature(m_Tree);
    const uint32_t live = DeepLive(0u);
    const uint32_t spare = Free(0u);
    ASSERT_NE(live, kNotFound);
    ASSERT_NE(spare, kNotFound);
    CBTTreeSnapshot moved = m_Tree;
    std::swap(moved.HeapIds[live], moved.HeapIds[spare]);
    EXPECT_EQ(TreeSignature(moved), base);
    SetSlotHeapId(m_Tree, live, kFreeSlotHeapID);
    EXPECT_NE(TreeSignature(m_Tree), base);
}

// The off-frustum gate's regime. A 3067x900 scene view (126 degrees horizontal) over a 576 m
// terrain at the 2 samples/m cap (maxDepth 21, TargetPixelError 8), looking down from 10 m to 34 m,
// asks for more than the pool holds once the whole off-frustum field is kept. The planar
// off-frustum gate must settle the pool there rather than flip it between keeping and releasing that
// field on alternate updates, or every few updates: each flip is a refill of hundreds of thousands of
// splits of which the pool refuses what it cannot hold, then a merge cascade. Four arms, each on a fresh
// tree: the walk at four headings then straight down from 34 m (the editor sequence), and three
// near-nadir views from roots. Every update of the final pose is read back; its tail must hold its
// occupancy without refusing a split for want of slots, and the tree it rests on must be watertight.
namespace
{
constexpr float kEditorScreenW = 3067.0f;
constexpr float kEditorScreenH = 900.0f;
constexpr float kEditorSizeM = 576.0f;
constexpr uint32_t kEditorMaxDepth = 21u;
constexpr float kEditorHeightScale = 6.0f;
constexpr float kEditorFovVertical = 1.0472f; // 60 degrees

float EditorReliefHeightAt(float x, float z)
{
    const float u = x / kEditorSizeM, v = z / kEditorSizeM;
    float amp = 0.5f, sum = 0.0f, norm = 0.0f;
    for (uint32_t octave = 0; octave < 6u; ++octave)
    {
        sum += amp * ReliefSmoothNoiseAt(u, v, 4u << octave);
        norm += amp;
        amp *= 0.5f;
    }
    return sum / norm * kEditorHeightScale;
}

void EditorParams(CBTFrameParams& p, const Vector3& eye, float yawDeg, float pitchDeg)
{
    using namespace GameEngine::Mathematics;
    p = CBTFrameParams{};
    p.Screen[0] = kEditorScreenW;
    p.Screen[1] = kEditorScreenH;
    p.Screen[2] = kSplitPx;
    p.Screen[3] = kMergePx;
    p.TerrainSize[0] = kEditorSizeM;
    p.TerrainSize[1] = kEditorSizeM;
    p.TerrainSize[2] = kEditorHeightScale;
    p.TerrainSize[3] = 0.0f;
    p.TerrainOrigin[2] = static_cast<float>(kEditorMaxDepth);
    const float yaw = yawDeg * 3.14159265f / 180.0f;
    const float pitch = pitchDeg * 3.14159265f / 180.0f;
    const Vector3 forward(std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch));
    const Matrix4x4 proj =
        MakePerspectiveLH_ZO_ReverseZ(kEditorFovVertical, kEditorScreenW / kEditorScreenH, 0.5f, 20000.0f);
    const Matrix4x4 vp = proj * MakeLookAtLH(eye, eye + forward, Vector3(0.0f, 1.0f, 0.0f));
    std::memcpy(p.ViewProjRel, &vp.GetGLM()[0][0], sizeof(p.ViewProjRel));
    p.CameraPos[0] = eye.x;
    p.CameraPos[1] = eye.y;
    p.CameraPos[2] = eye.z;
    p.CameraPos[3] = 1.0f;
    const CBTNearBiasRadii nb = ComputeNearBiasRadii(eye.y - EditorReliefHeightAt(eye.x, eye.z));
    p.NearBias[0] = 1.0f;
    p.NearBias[1] = nb.NearRadius;
    p.NearBias[2] = nb.FarRadius;
    p.NearBias[3] = kNearBiasMaxCoarsen;
    p.DemandTuning[0] = kNearFieldFacetTargetM;
    p.DemandTuning[1] = kOffFrustumKeepOcc;
    p.DemandTuning[2] = kEdgeRescueTpeMul * kSplitPx;
    p.DemandTuning[3] = kEdgeRescueOcc;
    p.PriorityParams[0] = 1.0f;
    p.PriorityParams[1] = kPriorityRampStartOcc;
    p.PriorityParams[2] = kPriorityMaxAreaFloorPx2;
    p.PriorityParams[3] = kPriorityKeepLargeNdc;
}

// One camera placement over the editor terrain: metres above the ground at (X, Z), then a heading.
struct EditorPose
{
    const char* Label;
    float X, Z, Above, Yaw, Pitch;
    uint32_t Frames;
};
} // namespace

TEST_F(CBTWatertightness, WideViewDownwardPoseSettlesThePool)
{
    CreateRelief();
    if (HasFatalFailure())
        return;
    const CBTClassifyDesc classify = ProductionClassify(kEditorMaxDepth);
    constexpr float kX = 489.6f, kZ = 489.6f;
    constexpr uint32_t kWalkFrames = 40u;
    constexpr uint32_t kDownFrames = 120u;
    // The tail: the second half of the final pose, long after the pose change's own transient.
    constexpr size_t kTailFrames = 60u;
    // A settled pool moves by its in-view refinement only; the cycles measured moved 16-45% of the
    // pool per flip. Two percent of the pool is well above the settled frame-to-frame motion and far below
    // one flip.
    constexpr double kMaxSettledSwing = 0.02;
    struct Arm
    {
        const char* Label;
        std::vector<EditorPose> Poses;
    };
    const Arm arms[] = {
        {"walk-then-down-34",
         {{"walk-0", kX, kZ, 2.0f, 0.0f, -6.0f, kWalkFrames},
          {"walk-60", kX, kZ, 2.0f, 60.0f, -6.0f, kWalkFrames},
          {"walk-200", kX, kZ, 2.0f, 200.0f, -6.0f, kWalkFrames},
          {"walk-300", kX, kZ, 2.0f, 300.0f, -6.0f, kWalkFrames},
          {"down-34", kX, kZ, 34.0f, 0.0f, -80.0f, kDownFrames}}},
        {"nadir-10-89", {{"down-10", kX, kZ, 10.0f, 0.0f, -89.0f, kDownFrames}}},
        {"nadir-15-85", {{"down-15", kX, kZ, 15.0f, 0.0f, -85.0f, kDownFrames}}},
        {"nadir-20-85", {{"down-20", kX, kZ, 20.0f, 0.0f, -85.0f, kDownFrames}}},
    };
    for (const Arm& arm : arms)
    {
        CBTInstance inst;
        ASSERT_TRUE(inst.Initialize(*m_Device, m_KernelSet));
        ASSERT_TRUE(inst.InitializeRoots(kDomainPlanar));
        BindRelief(inst);
        CBTFrameParams p{};
        uint32_t frame = 0;
        std::vector<double> occupancy;
        std::vector<int32_t> refusedNeed;
        for (size_t poseIndex = 0; poseIndex < arm.Poses.size(); ++poseIndex)
        {
            const EditorPose& pose = arm.Poses[poseIndex];
            const bool last = poseIndex + 1u == arm.Poses.size();
            EditorParams(p, Vector3(pose.X, EditorReliefHeightAt(pose.X, pose.Z) + pose.Above, pose.Z), pose.Yaw,
                         pose.Pitch);
            for (uint32_t f = 0; f < pose.Frames; ++f, ++frame)
            {
                RunFrame(inst, classify, p, frame);
                if (!last)
                    continue;
                const CBTTessellationStats st = inst.ReadTessellationStats();
                occupancy.push_back(static_cast<double>(st.LiveCount) / st.PoolSize);
                refusedNeed.push_back(st.RefusedSplitNeed);
                std::printf("[gate-settle] %-18s %-8s frame %3u live %7u (%.4f) split %d/%d merge %d/%d refusedNeed %d "
                            "keepStep %d\n",
                            arm.Label, pose.Label, f, st.LiveCount, occupancy.back(), st.SplitDemand, st.SplitServed,
                            st.MergeDemand, st.MergeServed, st.RefusedSplitNeed, st.OffFrustumKeepStep);
            }
        }

        double worstSwing = 0.0;
        size_t worstAt = 0;
        for (size_t i = occupancy.size() - kTailFrames + 1u; i < occupancy.size(); ++i)
        {
            const double swing = std::fabs(occupancy[i] - occupancy[i - 1u]);
            if (swing > worstSwing)
            {
                worstSwing = swing;
                worstAt = i;
            }
        }
        int64_t tailRefusedNeed = 0;
        for (size_t i = refusedNeed.size() - kTailFrames + 1u; i < refusedNeed.size(); ++i)
            tailRefusedNeed += refusedNeed[i];
        std::printf("[gate-settle] %s tail %zu frames: worst frame-to-frame swing %.4f at frame %zu, refusedNeed %lld\n",
                    arm.Label, kTailFrames, worstSwing, worstAt, static_cast<long long>(tailRefusedNeed));
        EXPECT_LE(worstSwing, kMaxSettledSwing)
            << arm.Label << ": the pool alternates between keeping and releasing the off-frustum field: occupancy "
            << (worstAt > 0u ? occupancy[worstAt - 1u] : 0.0) << " -> " << occupancy[worstAt] << " at frame " << worstAt;
        EXPECT_EQ(tailRefusedNeed, 0) << arm.Label << ": the settled tail refuses splits for want of slots";

        const CBTTreeAuditResult a = AuditTree(ReadTreeSnapshot(inst, true));
        EXPECT_TRUE(a.Watertight()) << arm.Label << ": " << Describe(a);
        inst.Shutdown();
    }
}

namespace
{
// A right triangle with legs `leg` (m) in the plane z = `depth`, corners in the corner cache's world form.
CBTVertexData LatticeFacet(float x, float y, float depth, float leg)
{
    CBTVertexData v;
    v.Corner0[0] = x;
    v.Corner0[1] = y;
    v.Corner0[2] = depth;
    v.Corner1[0] = x + leg;
    v.Corner1[1] = y;
    v.Corner1[2] = depth;
    v.Corner2[0] = x;
    v.Corner2[1] = y + leg;
    v.Corner2[2] = depth;
    return v;
}
} // namespace

// The visible stream's leaves fall into the three area bands once each. A projection with clip w = z maps
// 1 m at z = 1 to 100 px on a 200 x 200 viewport, so a facet's band follows from its legs and depth.
TEST(CBTTreeAuditArea, TheVisibleLeavesSplitByProjectedAreaSumToTheVisibleCount)
{
    CBTTreeSnapshot snapshot;
    snapshot.PoolSize = 8u;
    snapshot.Vertices = {
        LatticeFacet(0.0f, 0.0f, 1.0f, 0.01f),  // 0.5 px^2
        LatticeFacet(0.1f, 0.0f, 1.0f, 0.04f),  // 8 px^2
        LatticeFacet(0.2f, 0.0f, 1.0f, 0.2f),   // 200 px^2
        LatticeFacet(0.0f, 0.1f, -1.0f, 0.01f), // behind the eye plane: the largest band
        LatticeFacet(0.0f, 0.2f, 2.0f, 0.02f),  // 0.5 px^2 after the divide by depth
        LatticeFacet(0.0f, 0.3f, 1.0f - static_cast<float>(GameEngine::Mathematics::kWorldSectorSize), 0.01f),
        LatticeFacet(0.0f, 0.0f, 1.0f, 0.5f), // live, not visible
        LatticeFacet(0.0f, 0.0f, 1.0f, 0.5f), // live, not visible
    };
    // Slot 5 carries the deep tag: sector z 1 plus a local z of 1 - sector size puts it at z = 1 (0.5 px^2).
    snapshot.Vertices[5].DeepTag[0] = 1u;
    for (uint32_t* sector : {snapshot.Vertices[5].Sector0, snapshot.Vertices[5].Sector1, snapshot.Vertices[5].Sector2})
        sector[1] = PackSectorPair(1, 0);
    snapshot.IndicesVisible = {0u, 1u, 2u, 3u, 4u, 5u};
    snapshot.VisibleCount = 6u;

    Matrix4x4 clipWIsZ;
    clipWIsZ[2][2] = 0.0f;
    clipWIsZ[2][3] = 1.0f;
    clipWIsZ[3][3] = 0.0f;
    const CBTVisibleAreaBands bands =
        CountVisibleLeavesByArea(snapshot, clipWIsZ, GameEngine::Mathematics::Vector3Int(), 200u, 200u);
    EXPECT_EQ(bands.BelowOnePx, 3u);
    EXPECT_EQ(bands.OneToSixteenPx, 1u);
    EXPECT_EQ(bands.AboveSixteenPx, 2u);
    EXPECT_EQ(bands.BelowOnePx + bands.OneToSixteenPx + bands.AboveSixteenPx, snapshot.VisibleCount);
}

namespace
{

using LatticePoint = std::tuple<int64_t, int64_t, int64_t>;
using LatticeEdge = std::pair<LatticePoint, LatticePoint>;
using LatticeEdgeOwnerMap =
    GameEngine::FastHashMap<LatticeEdge, std::array<uint32_t, 2>, ankerl::unordered_dense::hash<LatticeEdge>>;

struct SyntheticLeaf
{
    uint64_t HeapId = 0u;
    uint32_t Subdiv = 0u;
    LatticePoint Corner0{};
    LatticePoint Corner1{};
    LatticePoint Corner2{};
    bool Alive = true;
};

LatticeEdge MakeCanonicalLatticeEdge(const LatticePoint& pointA, const LatticePoint& pointB)
{
    return (pointB < pointA) ? LatticeEdge{pointB, pointA} : LatticeEdge{pointA, pointB};
}

LatticePoint MidpointLattice(const LatticePoint& pointA, const LatticePoint& pointB)
{
    return {
        (std::get<0>(pointA) + std::get<0>(pointB)) >> 1,
        (std::get<1>(pointA) + std::get<1>(pointB)) >> 1,
        (std::get<2>(pointA) + std::get<2>(pointB)) >> 1,
    };
}

void AddLatticeEdgeOwner(LatticeEdgeOwnerMap& owners, const LatticeEdge& edge, uint32_t leafIndex)
{
    std::array<uint32_t, 2>& entry = owners[edge];
    if (entry[0] == 0u)
        entry[0] = leafIndex + 1u;
    else
        entry[1] = leafIndex + 1u;
}

void RemoveLatticeEdgeOwner(LatticeEdgeOwnerMap& owners, const LatticeEdge& edge, uint32_t leafIndex)
{
    const auto found = owners.find(edge);
    if (found == owners.end())
        return;
    std::array<uint32_t, 2>& entry = found->second;
    if (entry[0] == leafIndex + 1u)
    {
        entry[0] = entry[1];
        entry[1] = 0u;
    }
    else if (entry[1] == leafIndex + 1u)
    {
        entry[1] = 0u;
    }
    if (entry[0] == 0u)
        owners.erase(found);
}

uint32_t FindOtherLatticeEdgeOwner(const LatticeEdgeOwnerMap& owners, const LatticeEdge& edge, uint32_t leafIndex)
{
    const auto found = owners.find(edge);
    if (found == owners.end())
        return kNotFound;
    if (found->second[0] != 0u && found->second[0] - 1u != leafIndex)
        return found->second[0] - 1u;
    if (found->second[1] != 0u && found->second[1] - 1u != leafIndex)
        return found->second[1] - 1u;
    return kNotFound;
}

uint32_t RegisterSyntheticLeaf(std::vector<SyntheticLeaf>& leaves, LatticeEdgeOwnerMap& owners, uint64_t heapId,
                               uint32_t subdiv, const LatticePoint& corner0, const LatticePoint& corner1,
                               const LatticePoint& corner2)
{
    const uint32_t leafIndex = static_cast<uint32_t>(leaves.size());
    leaves.push_back(SyntheticLeaf{heapId, subdiv, corner0, corner1, corner2, true});
    AddLatticeEdgeOwner(owners, MakeCanonicalLatticeEdge(corner0, corner1), leafIndex);
    AddLatticeEdgeOwner(owners, MakeCanonicalLatticeEdge(corner1, corner2), leafIndex);
    AddLatticeEdgeOwner(owners, MakeCanonicalLatticeEdge(corner2, corner0), leafIndex);
    return leafIndex;
}

void BisectSyntheticLeaf(std::vector<SyntheticLeaf>& leaves, LatticeEdgeOwnerMap& owners, uint32_t leafIndex)
{
    const SyntheticLeaf leaf = leaves[leafIndex];
    leaves[leafIndex].Alive = false;
    RemoveLatticeEdgeOwner(owners, MakeCanonicalLatticeEdge(leaf.Corner0, leaf.Corner1), leafIndex);
    RemoveLatticeEdgeOwner(owners, MakeCanonicalLatticeEdge(leaf.Corner1, leaf.Corner2), leafIndex);
    RemoveLatticeEdgeOwner(owners, MakeCanonicalLatticeEdge(leaf.Corner2, leaf.Corner0), leafIndex);
    const LatticePoint midpoint = MidpointLattice(leaf.Corner0, leaf.Corner2);
    RegisterSyntheticLeaf(leaves, owners, leaf.HeapId << 1, leaf.Subdiv + 1u, leaf.Corner2, midpoint, leaf.Corner1);
    RegisterSyntheticLeaf(leaves, owners, (leaf.HeapId << 1) | 1u, leaf.Subdiv + 1u, leaf.Corner1, midpoint,
                          leaf.Corner0);
}

void SplitSyntheticLeafConforming(std::vector<SyntheticLeaf>& leaves, LatticeEdgeOwnerMap& owners, uint32_t leafIndex,
                                  uint32_t maxSubdiv)
{
    if (!leaves[leafIndex].Alive || leaves[leafIndex].Subdiv >= maxSubdiv)
        return;
    const LatticeEdge hypotenuse = MakeCanonicalLatticeEdge(leaves[leafIndex].Corner0, leaves[leafIndex].Corner2);
    uint32_t twinIndex = FindOtherLatticeEdgeOwner(owners, hypotenuse, leafIndex);
    if (twinIndex != kNotFound && leaves[twinIndex].Subdiv < leaves[leafIndex].Subdiv)
    {
        SplitSyntheticLeafConforming(leaves, owners, twinIndex, maxSubdiv);
        twinIndex = FindOtherLatticeEdgeOwner(owners, hypotenuse, leafIndex);
    }
    BisectSyntheticLeaf(leaves, owners, leafIndex);
    if (twinIndex != kNotFound && leaves[twinIndex].Alive)
        BisectSyntheticLeaf(leaves, owners, twinIndex);
}

float DecodedPlanarCornerU(const int64_t* cornerBary, bool isRootZero, float invScale)
{
    const int64_t numeratorU = isRootZero ? cornerBary[0] : (cornerBary[1] + cornerBary[2]);
    return static_cast<float>(numeratorU) * invScale;
}

float DecodedPlanarCornerV(const int64_t* cornerBary, bool isRootZero, float invScale)
{
    const int64_t numeratorV = isRootZero ? cornerBary[2] : (cornerBary[0] + cornerBary[1]);
    return static_cast<float>(numeratorV) * invScale;
}

void FillPlanarCornerUvs(uint64_t heapId, uint32_t baseDepth, CBTVertexData& outVertex)
{
    const uint32_t depth = static_cast<uint32_t>(std::bit_width(heapId) - 1u);
    const uint32_t numSubdiv = depth - baseDepth;
    const uint32_t rootIndex = static_cast<uint32_t>(heapId >> numSubdiv) - (1u << baseDepth);
    const DeepDecode::Bary bary = DeepDecode::WalkBary(heapId, baseDepth);
    const float invScale = 1.0f / static_cast<float>(bary.Scale);
    const bool isRootZero = (rootIndex & 1u) == 0u;
    outVertex.Corner0[3] = DecodedPlanarCornerU(bary.B0, isRootZero, invScale);
    outVertex.Corner1[3] = DecodedPlanarCornerU(bary.B1, isRootZero, invScale);
    outVertex.Corner2[3] = DecodedPlanarCornerU(bary.B2, isRootZero, invScale);
    outVertex.Meta[0] = DecodedPlanarCornerV(bary.B0, isRootZero, invScale);
    outVertex.Meta[1] = DecodedPlanarCornerV(bary.B1, isRootZero, invScale);
    outVertex.Meta[2] = DecodedPlanarCornerV(bary.B2, isRootZero, invScale);
}

CBTTreeSnapshot BuildSyntheticSnapshot(uint32_t domainMode, uint32_t baseDepth, uint32_t rootCount,
                                       const std::vector<uint64_t>& heapIds, uint32_t poolSize, bool withCorners,
                                       bool scatterSlots)
{
    CBTTreeSnapshot snapshot;
    snapshot.PoolSize = poolSize;
    snapshot.BaseDepth = baseDepth;
    snapshot.RootCount = rootCount;
    snapshot.DomainMode = domainMode;
    snapshot.HeapIds.assign(poolSize, kFreeSlotHeapID);
    snapshot.Neighbors.resize(poolSize);
    snapshot.Bisectors.resize(poolSize);
    snapshot.Bitfield.assign(CBTBitfieldWords(poolSize), 0u);
    if (withCorners)
        snapshot.Vertices.resize(poolSize);
    snapshot.IndicesAll.reserve(heapIds.size());
    snapshot.IndicesVisible.reserve(heapIds.size());

    std::vector<uint32_t> slotOrder(poolSize);
    for (uint32_t slot = 0u; slot < poolSize; ++slot)
        slotOrder[slot] = slot;
    if (scatterSlots)
    {
        constexpr uint32_t kScatterSeed = 1337u;
        std::mt19937 generator(kScatterSeed);
        std::shuffle(slotOrder.begin(), slotOrder.end(), generator);
    }

    for (size_t leafIndex = 0u; leafIndex < heapIds.size(); ++leafIndex)
    {
        const uint32_t slot = slotOrder[leafIndex];
        const uint64_t heapId = heapIds[leafIndex];
        snapshot.HeapIds[slot] = heapId;
        snapshot.Bitfield[slot / 32u] |= 1u << (slot % 32u);
        snapshot.Bisectors[slot].Flags = kFlagVisible;
        snapshot.IndicesAll.push_back(slot);
        snapshot.IndicesVisible.push_back(slot);
        if (withCorners && domainMode == kDomainPlanar)
            FillPlanarCornerUvs(heapId, baseDepth, snapshot.Vertices[slot]);
    }
    snapshot.AllCount = static_cast<uint32_t>(heapIds.size());
    snapshot.VisibleCount = static_cast<uint32_t>(heapIds.size());
    return snapshot;
}

std::vector<uint64_t> BuildUniformPlanarHeapIds(uint32_t subdiv)
{
    const uint64_t leafCount = uint64_t{2} << subdiv;
    const uint64_t firstHeapId = uint64_t{2} << subdiv;
    std::vector<uint64_t> heapIds;
    heapIds.reserve(static_cast<size_t>(leafCount));
    for (uint64_t offset = 0u; offset < leafCount; ++offset)
        heapIds.push_back(firstHeapId + offset);
    return heapIds;
}

std::vector<uint64_t> BuildUniformSphericalHeapIds(uint32_t subdiv)
{
    const uint64_t leavesPerRoot = uint64_t{1} << subdiv;
    const uint64_t rootBase = uint64_t{1} << kSphereBaseDepth;
    std::vector<uint64_t> heapIds;
    heapIds.reserve(static_cast<size_t>(kSphereRootCount * leavesPerRoot));
    for (uint32_t rootIndex = 0u; rootIndex < kSphereRootCount; ++rootIndex)
    {
        for (uint64_t suffix = 0u; suffix < leavesPerRoot; ++suffix)
            heapIds.push_back(((rootBase + rootIndex) << subdiv) | suffix);
    }
    return heapIds;
}

std::vector<uint64_t> BuildDeepConformingHeapIds(uint32_t domainMode, uint32_t targetSubdiv)
{
    const int64_t extent = int64_t{1} << targetSubdiv;
    std::vector<SyntheticLeaf> leaves;
    LatticeEdgeOwnerMap owners;
    if (domainMode == kDomainPlanar)
    {
        RegisterSyntheticLeaf(leaves, owners, 2u, 0u, {extent, 0, 0}, {0, 0, 0}, {0, extent, 0});
        RegisterSyntheticLeaf(leaves, owners, 3u, 0u, {0, extent, 0}, {extent, extent, 0}, {extent, 0, 0});
    }
    else
    {
        const std::array<CBTSphereRoot, kSphereRootCount> roots = BuildSphereRoots();
        for (const CBTSphereRoot& root : roots)
        {
            RegisterSyntheticLeaf(
                leaves, owners, root.HeapID, 0u,
                {static_cast<int64_t>(root.V0.x) * extent, static_cast<int64_t>(root.V0.y) * extent,
                 static_cast<int64_t>(root.V0.z) * extent},
                {static_cast<int64_t>(root.V1.x) * extent, static_cast<int64_t>(root.V1.y) * extent,
                 static_cast<int64_t>(root.V1.z) * extent},
                {static_cast<int64_t>(root.V2.x) * extent, static_cast<int64_t>(root.V2.y) * extent,
                 static_cast<int64_t>(root.V2.z) * extent});
        }
    }

    uint32_t focusLeaf = 0u;
    for (uint32_t step = 0u; step < targetSubdiv; ++step)
    {
        SplitSyntheticLeafConforming(leaves, owners, focusLeaf, targetSubdiv);
        uint32_t deepestLeaf = kNotFound;
        for (uint32_t leafIndex = 0u; leafIndex < static_cast<uint32_t>(leaves.size()); ++leafIndex)
        {
            if (leaves[leafIndex].Alive &&
                (deepestLeaf == kNotFound || leaves[leafIndex].Subdiv > leaves[deepestLeaf].Subdiv))
                deepestLeaf = leafIndex;
        }
        focusLeaf = deepestLeaf;
    }

    std::vector<uint64_t> heapIds;
    for (const SyntheticLeaf& leaf : leaves)
    {
        if (leaf.Alive)
            heapIds.push_back(leaf.HeapId);
    }
    return heapIds;
}

uint32_t FindFirstInteriorPlanarSlot(const CBTTreeSnapshot& snapshot)
{
    for (uint32_t slot = 0u; slot < snapshot.PoolSize; ++slot)
    {
        if (snapshot.HeapIds[slot] != kFreeSlotHeapID && IsInteriorLeaf(snapshot, slot))
            return slot;
    }
    return kNotFound;
}

void AppendDuplicateLiveLeaf(CBTTreeSnapshot& snapshot, uint64_t heapId, uint32_t sourceSlot)
{
    const uint32_t spareSlot = FindFreeSlot(snapshot, 0u);
    ASSERT_NE(spareSlot, kNotFound);
    AddLiveSlot(snapshot, spareSlot, heapId, snapshot.Bisectors[sourceSlot]);
    if (snapshot.Vertices.size() >= snapshot.PoolSize)
        snapshot.Vertices[spareSlot] = snapshot.Vertices[sourceSlot];
}

} // namespace

TEST(CBTTreeAuditEdgeCount, PlanarClassifiesBoundaryMissingAndFourWayEdgesExactly)
{
    // Two planar root triangles: four boundary edges (count 1) and one shared diagonal (count 2).
    const std::vector<uint64_t> rootIds = {2u, 3u};
    const CBTTreeSnapshot cleanRoots =
        BuildSyntheticSnapshot(kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, rootIds, 32u, true, false);
    const CBTTreeAuditResult cleanRootAudit = AuditTree(cleanRoots);
    EXPECT_TRUE(cleanRootAudit.Clean()) << Describe(cleanRootAudit);

    // Duplicating root 2 turns its two boundary edges into count 2 (expected 1) and the diagonal into count 3 (expected 2).
    CBTTreeSnapshot duplicateBoundary = cleanRoots;
    AppendDuplicateLiveLeaf(duplicateBoundary, 2u, 0u);
    const CBTTreeAuditResult duplicateBoundaryAudit = AuditTree(duplicateBoundary);
    EXPECT_EQ(duplicateBoundaryAudit.NonConformingEdges, 3u) << Describe(duplicateBoundaryAudit);
    EXPECT_EQ(duplicateBoundaryAudit.OverlappingLeaves, 0u);

    // Uniform subdiv 4 (32 leaves) has strictly interior triangles whose three edges are all interior (expected count 2).
    const std::vector<uint64_t> uniformIds = BuildUniformPlanarHeapIds(4u);
    const CBTTreeSnapshot baseTree =
        BuildSyntheticSnapshot(kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, uniformIds, 64u, true, false);
    ASSERT_TRUE(AuditTree(baseTree).Clean());
    const uint32_t interiorSlot = FindFirstInteriorPlanarSlot(baseTree);
    ASSERT_NE(interiorSlot, kNotFound);
    const uint64_t interiorHeapId = baseTree.HeapIds[interiorSlot];

    // Dropping one interior leaf leaves its three interior edges at count 1.
    CBTTreeSnapshot missingInterior = baseTree;
    SetSlotHeapId(missingInterior, interiorSlot, kFreeSlotHeapID);
    RemoveFromStream(missingInterior.IndicesAll, missingInterior.AllCount, interiorSlot);
    RemoveFromStream(missingInterior.IndicesVisible, missingInterior.VisibleCount, interiorSlot);
    EXPECT_EQ(AuditTree(missingInterior).NonConformingEdges, 3u);

    // Adding one duplicate raises its three interior edges to count 3; adding a second raises them to count 4 (must not cancel).
    CBTTreeSnapshot tripleOwned = baseTree;
    AppendDuplicateLiveLeaf(tripleOwned, interiorHeapId, interiorSlot);
    EXPECT_EQ(AuditTree(tripleOwned).NonConformingEdges, 3u);

    CBTTreeSnapshot quadOwned = tripleOwned;
    AppendDuplicateLiveLeaf(quadOwned, interiorHeapId, interiorSlot);
    const CBTTreeAuditResult quadAudit = AuditTree(quadOwned);
    EXPECT_EQ(quadAudit.NonConformingEdges, 3u) << Describe(quadAudit);
    EXPECT_EQ(quadAudit.OverlappingLeaves, 0u);
}

TEST(CBTTreeAuditEdgeCount, SphericalClosedManifoldRejectsMissingTripleAndFourWayEdges)
{
    const std::vector<uint64_t> sphereIds = BuildUniformSphericalHeapIds(2u);
    const CBTTreeSnapshot cleanSphere =
        BuildSyntheticSnapshot(kDomainSpherical, kSphereBaseDepth, kSphereRootCount, sphereIds, 128u, false, false);
    const CBTTreeAuditResult cleanAudit = AuditTree(cleanSphere);
    EXPECT_TRUE(cleanAudit.Clean()) << Describe(cleanAudit);
    EXPECT_EQ(cleanAudit.LiveCount, kSphereRootCount * 4u);

    // Dropping any leaf opens three count-1 edges on the closed manifold.
    CBTTreeSnapshot missingLeaf = cleanSphere;
    SetSlotHeapId(missingLeaf, 0u, kFreeSlotHeapID);
    RemoveFromStream(missingLeaf.IndicesAll, missingLeaf.AllCount, 0u);
    RemoveFromStream(missingLeaf.IndicesVisible, missingLeaf.VisibleCount, 0u);
    EXPECT_EQ(AuditTree(missingLeaf).NonConformingEdges, 3u);

    // Duplicating once (count 3) and twice (count 4) must both report all three edges non-conforming.
    CBTTreeSnapshot tripleSphere = cleanSphere;
    AppendDuplicateLiveLeaf(tripleSphere, cleanSphere.HeapIds[0], 0u);
    EXPECT_EQ(AuditTree(tripleSphere).NonConformingEdges, 3u);

    CBTTreeSnapshot quadSphere = tripleSphere;
    AppendDuplicateLiveLeaf(quadSphere, cleanSphere.HeapIds[0], 0u);
    EXPECT_EQ(AuditTree(quadSphere).NonConformingEdges, 3u);
}

TEST(CBTTreeAuditEdgeCount, BucketedLargePlanarAndSphericalTreesMatchExactEdgeAndOverlapCounts)
{
    // 32,768 scattered planar leaves exercise the 256-bucket cache-resident edge path.
    constexpr uint32_t kLargePlanarSubdiv = 14u;
    constexpr uint32_t kLargePlanarPool = 65536u;
    const std::vector<uint64_t> planarIds = BuildUniformPlanarHeapIds(kLargePlanarSubdiv);
    CBTTreeSnapshot planarTree = BuildSyntheticSnapshot(kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, planarIds,
                                                        kLargePlanarPool, true, true);
    const CBTTreeAuditResult cleanPlanar = AuditTree(planarTree);
    EXPECT_TRUE(cleanPlanar.Clean()) << Describe(cleanPlanar);
    EXPECT_EQ(cleanPlanar.LiveCount, 32768u);

    const uint32_t interiorSlot = FindFirstInteriorPlanarSlot(planarTree);
    ASSERT_NE(interiorSlot, kNotFound);
    const uint64_t interiorHeapId = planarTree.HeapIds[interiorSlot];

    // Two extra duplicates give count 4 on all three interior edges across buckets.
    CBTTreeSnapshot quadPlanar = planarTree;
    AppendDuplicateLiveLeaf(quadPlanar, interiorHeapId, interiorSlot);
    AppendDuplicateLiveLeaf(quadPlanar, interiorHeapId, interiorSlot);
    const CBTTreeAuditResult quadPlanarAudit = AuditTree(quadPlanar);
    EXPECT_EQ(quadPlanarAudit.NonConformingEdges, 3u) << Describe(quadPlanarAudit);
    EXPECT_EQ(quadPlanarAudit.OverlappingLeaves, 0u);

    // Adding a live child under a live leaf exercises the mixed-depth overlap sweep on a large tree.
    CBTTreeSnapshot overlapPlanar = planarTree;
    AppendDuplicateLiveLeaf(overlapPlanar, interiorHeapId << 1, interiorSlot);
    const CBTTreeAuditResult overlapPlanarAudit = AuditTree(overlapPlanar);
    EXPECT_EQ(overlapPlanarAudit.OverlappingLeaves, 1u) << Describe(overlapPlanarAudit);
    EXPECT_FALSE(overlapPlanarAudit.Watertight());

    // 12,288 spherical leaves exercise the 256-bucket path for the closed sphere.
    constexpr uint32_t kLargeSphereSubdiv = 9u;
    constexpr uint32_t kLargeSpherePool = 16384u;
    const std::vector<uint64_t> sphereIds = BuildUniformSphericalHeapIds(kLargeSphereSubdiv);
    CBTTreeSnapshot sphereTree = BuildSyntheticSnapshot(kDomainSpherical, kSphereBaseDepth, kSphereRootCount, sphereIds,
                                                        kLargeSpherePool, false, true);
    const CBTTreeAuditResult cleanSphere = AuditTree(sphereTree);
    EXPECT_TRUE(cleanSphere.Clean()) << Describe(cleanSphere);
    EXPECT_EQ(cleanSphere.LiveCount, 12288u);

    uint32_t liveSphereSlot = kNotFound;
    for (uint32_t slot = 0u; slot < sphereTree.PoolSize; ++slot)
    {
        if (sphereTree.HeapIds[slot] != kFreeSlotHeapID)
        {
            liveSphereSlot = slot;
            break;
        }
    }
    ASSERT_NE(liveSphereSlot, kNotFound);
    AppendDuplicateLiveLeaf(sphereTree, sphereTree.HeapIds[liveSphereSlot], liveSphereSlot);
    AppendDuplicateLiveLeaf(sphereTree, sphereTree.HeapIds[liveSphereSlot], liveSphereSlot);
    EXPECT_EQ(AuditTree(sphereTree).NonConformingEdges, 3u);
}

TEST(CBTTreeAuditEdgeCount, DeepPlanarAndSphericalTreesAuditExactEdgesOnWidePath)
{
    // commonSubdiv 32 exceeds 31-bit planar packing and exercises the wide exact edge map.
    constexpr uint32_t kDeepPlanarSubdiv = 32u;
    const std::vector<uint64_t> deepPlanarIds = BuildDeepConformingHeapIds(kDomainPlanar, kDeepPlanarSubdiv);
    CBTTreeSnapshot deepPlanar =
        BuildSyntheticSnapshot(kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, deepPlanarIds, 512u, true, false);
    const CBTTreeAuditResult cleanPlanar = AuditTree(deepPlanar);
    EXPECT_TRUE(cleanPlanar.Clean()) << Describe(cleanPlanar);
    EXPECT_EQ(cleanPlanar.MaxDepth, kDefaultBaseDepth + kDeepPlanarSubdiv);

    AppendDuplicateLiveLeaf(deepPlanar, deepPlanar.HeapIds[0], 0u);
    AppendDuplicateLiveLeaf(deepPlanar, deepPlanar.HeapIds[0], 0u);
    EXPECT_EQ(AuditTree(deepPlanar).NonConformingEdges, 3u);

    // commonSubdiv 20 exceeds 21-bit spherical packing and exercises the wide exact edge map.
    constexpr uint32_t kDeepSphereSubdiv = 20u;
    const std::vector<uint64_t> deepSphereIds = BuildDeepConformingHeapIds(kDomainSpherical, kDeepSphereSubdiv);
    CBTTreeSnapshot deepSphere =
        BuildSyntheticSnapshot(kDomainSpherical, kSphereBaseDepth, kSphereRootCount, deepSphereIds, 512u, false, false);
    const CBTTreeAuditResult cleanSphere = AuditTree(deepSphere);
    EXPECT_TRUE(cleanSphere.Clean()) << Describe(cleanSphere);
    EXPECT_EQ(cleanSphere.MaxDepth, kSphereBaseDepth + kDeepSphereSubdiv);

    AppendDuplicateLiveLeaf(deepSphere, deepSphere.HeapIds[0], 0u);
    AppendDuplicateLiveLeaf(deepSphere, deepSphere.HeapIds[0], 0u);
    EXPECT_EQ(AuditTree(deepSphere).NonConformingEdges, 3u);
}

TEST(CBTTreeAuditEdgeCount, PackedPlanarAndSphericalTreesAuditExactEdgesAtThePackedLimits)
{
    // Packed-limit planar tree (commonSubdiv == 31, max 32-bit coordinates per axis) stays exact.
    constexpr uint32_t kPackedPlanarLimitSubdiv = 31u;
    const std::vector<uint64_t> packedPlanarIds = BuildDeepConformingHeapIds(kDomainPlanar, kPackedPlanarLimitSubdiv);
    CBTTreeSnapshot packedPlanar = BuildSyntheticSnapshot(kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount,
                                                          packedPlanarIds, 512u, true, false);
    const CBTTreeAuditResult cleanPackedPlanar = AuditTree(packedPlanar);
    EXPECT_TRUE(cleanPackedPlanar.Clean()) << Describe(cleanPackedPlanar);
    EXPECT_EQ(cleanPackedPlanar.MaxDepth, kDefaultBaseDepth + kPackedPlanarLimitSubdiv);
    AppendDuplicateLiveLeaf(packedPlanar, packedPlanar.HeapIds[0], 0u);
    EXPECT_EQ(AuditTree(packedPlanar).NonConformingEdges, 3u);

    // Packed-limit spherical tree (commonSubdiv == 19, max 21-bit shifted coordinates per axis) stays exact.
    constexpr uint32_t kPackedSphereLimitSubdiv = 19u;
    const std::vector<uint64_t> packedSphereIds =
        BuildDeepConformingHeapIds(kDomainSpherical, kPackedSphereLimitSubdiv);
    CBTTreeSnapshot packedSphere = BuildSyntheticSnapshot(kDomainSpherical, kSphereBaseDepth, kSphereRootCount,
                                                          packedSphereIds, 512u, false, false);
    const CBTTreeAuditResult cleanPackedSphere = AuditTree(packedSphere);
    EXPECT_TRUE(cleanPackedSphere.Clean()) << Describe(cleanPackedSphere);
    EXPECT_EQ(cleanPackedSphere.MaxDepth, kSphereBaseDepth + kPackedSphereLimitSubdiv);
    AppendDuplicateLiveLeaf(packedSphere, packedSphere.HeapIds[0], 0u);
    EXPECT_EQ(AuditTree(packedSphere).NonConformingEdges, 3u);
}

TEST(CBTTreeAuditEdgeCount, OverlapSweepHandlesNestedAncestorsDuplicatesAndMaxRootPrefix)
{
    // Graded conforming tree with mixed depths has zero overlaps.
    const std::vector<uint64_t> gradedIds = BuildDeepConformingHeapIds(kDomainPlanar, 8u);
    const CBTTreeSnapshot cleanGraded =
        BuildSyntheticSnapshot(kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, gradedIds, 128u, true, true);
    const CBTTreeAuditResult cleanAudit = AuditTree(cleanGraded);
    EXPECT_TRUE(cleanAudit.Clean()) << Describe(cleanAudit);
    EXPECT_EQ(cleanAudit.OverlappingLeaves, 0u);

    // Parent (root 3, all-1s prefix), child (7), and grandchild (15) all live: both descendants overlap.
    const std::vector<uint64_t> nestedIds = {2u, 3u, 7u, 15u};
    const CBTTreeSnapshot nestedTree =
        BuildSyntheticSnapshot(kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, nestedIds, 32u, false, false);
    EXPECT_EQ(AuditTree(nestedTree).OverlappingLeaves, 2u);

    // Duplicate leaves at the same depth do not overlap each other, while a child beneath them overlaps once.
    const std::vector<uint64_t> duplicatePlusChildIds = {2u, 3u, 3u, 6u};
    const CBTTreeSnapshot duplicatePlusChild = BuildSyntheticSnapshot(
        kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, duplicatePlusChildIds, 32u, false, false);
    EXPECT_EQ(AuditTree(duplicatePlusChild).OverlappingLeaves, 1u);

    // Ancestor (3) covering two sibling descendants (6, 7): the first flagged descendant must not replace the cover.
    const std::vector<uint64_t> siblingDescendantIds = {2u, 3u, 6u, 7u};
    const CBTTreeSnapshot siblingDescendants = BuildSyntheticSnapshot(
        kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, siblingDescendantIds, 32u, false, false);
    EXPECT_EQ(AuditTree(siblingDescendants).OverlappingLeaves, 2u);

    // Ancestor (3) with nested descendants (6, 14) and a later sibling (7) outside the nested cover: all three overlap.
    const std::vector<uint64_t> nestedThenSiblingIds = {2u, 3u, 6u, 14u, 7u};
    const CBTTreeSnapshot nestedThenSibling = BuildSyntheticSnapshot(
        kDomainPlanar, kDefaultBaseDepth, kRootHalfedgeCount, nestedThenSiblingIds, 32u, false, false);
    EXPECT_EQ(AuditTree(nestedThenSibling).OverlappingLeaves, 3u);
}

// The signature is FNV-1a over the sorted live HeapIDs, eight bytes each with the low byte first, from the start
// value 1469598103934665603; then an exclusive or adds the live count. The debug port sends it.
TEST(CBTTreeAuditSignature, KeepsItsValues)
{
    CBTTreeSnapshot snapshot;
    snapshot.HeapIds = {kFreeSlotHeapID, kFreeSlotHeapID, kFreeSlotHeapID};
    EXPECT_EQ(TreeSignature(snapshot), 1469598103934665603ull) << "no live slot";
    snapshot.HeapIds = {kFreeSlotHeapID, 2u, kFreeSlotHeapID};
    EXPECT_EQ(TreeSignature(snapshot), 722967844604591520ull) << "one live slot";
    snapshot.HeapIds = {5u, kFreeSlotHeapID, 0xFEDCBA9876543210ull, 2u, kFreeSlotHeapID, 0x8000000000000000ull, 5u};
    EXPECT_EQ(TreeSignature(snapshot), 5465800455929149300ull) << "unsorted, a repeated id, high bytes over 127";
}
