// C4 metrics on a real GPU: the screen-space Classify metric (projected edge length
// vs a target pixel error, with a split/merge hysteresis band) and the VertexEval
// height displacement (evaluated corner Y == the height source scaled/offset). The
// depth-target machinery tests live in CBTInstanceTests; these drive the camera- and
// heightmap-dependent C4 paths against hand-computed expectations.

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "CBTTerrain/CBTDemandTuning.h"
#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTTreeAudit.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/CommandList.h"
#include "Terrain/Heightfield.h"
#include "CBTReliefHeightSource.h"
#include "CBTTestHarness.h"

#include <algorithm> // std::sort/min/max (near-patch scan)

using namespace GameEngine::CBTTerrain;
using namespace GameEngine::CBTTerrain::Test;
using namespace GameEngine::Rendering;

namespace
{
constexpr uint32_t kRootIndexCount = kRootHalfedgeCount * 3u; // 6
// S2a 96B CBTVertexData (sector tail appended; corner/meta word offsets unchanged).
constexpr uint32_t kVertexWordsPerSlot = sizeof(CBTVertexData) / 4u; // 24

// Orthographic top-down viewProj: clip.x = a*worldX, clip.y = a*worldZ, w = 1. World
// XZ maps linearly to NDC (ignoring height), so a projected edge's pixel length is
// hand-computable. Column-major float[16] (GLSL mat4*vec4 is column-major).
void MakeOrthoTopDown(float a, float outViewProj[16])
{
    for (int i = 0; i < 16; ++i)
        outViewProj[i] = 0.0f;
    outViewProj[0] = a;   // col0.x -> clip.x picks up a*worldX
    outViewProj[9] = a;   // col2.y -> clip.y picks up a*worldZ
    outViewProj[15] = 1.0f; // clip.w = 1
}

// Pixel coordinate of a world XZ point under MakeOrthoTopDown(a) + a WxH viewport.
std::array<float, 2> ProjectPixels(float a, float worldX, float worldZ, float w, float h)
{
    const float ndcX = a * worldX;
    const float ndcZ = a * worldZ;
    return {(ndcX * 0.5f + 0.5f) * w, (ndcZ * 0.5f + 0.5f) * h};
}

CBTFrameParams MakeParams(const float viewProj[16], float sizeX, float sizeZ, float originX,
                          float originZ, float heightScale, float originY, float viewW,
                          float viewH, float splitPx, float mergePx)
{
    CBTFrameParams p{};
    // Origin inactive (RenderOriginSector default 0): viewProjRel == the world viewProj, so
    // the screen-space + frustum metrics run the byte-identical pre-slice path (dark-ship).
    std::memcpy(p.ViewProjRel, viewProj, sizeof(p.ViewProjRel));
    p.Screen[0] = viewW;
    p.Screen[1] = viewH;
    p.Screen[2] = splitPx;
    p.Screen[3] = mergePx;
    p.TerrainSize[0] = sizeX;
    p.TerrainSize[1] = sizeZ;
    p.TerrainSize[2] = heightScale;
    p.TerrainSize[3] = originY;
    p.TerrainOrigin[0] = originX;
    p.TerrainOrigin[1] = originZ;
    p.TerrainOrigin[2] = 0.0f; // maxDepth filled by RunScreenSpace
    p.TerrainOrigin[3] = 0.0f;
    return p;
}

uint32_t RunScreenSpace(IDevice& device, CBTInstance& instance, CBTFrameParams params,
                        uint32_t maxDepth, uint32_t frameIndex)
{
    params.TerrainOrigin[2] = static_cast<float>(maxDepth);
    CBTClassifyDesc classify{};
    classify.Mode = kClassifyScreenSpace;
    classify.TargetDepth = maxDepth; // cap
    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    instance.RecordUpdate(*cl, classify, params, frameIndex);
    instance.RecordReadback(*cl);
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    return instance.ReadDrawIndexCount(kDrawStreamAll);
}

// Screen-space update with a caller-supplied classify (so the C5 tests can drive the
// dirty-region rect); the maxDepth cap rides in classify.TargetDepth (mirrored into
// terrainOrigin.z, matching RunScreenSpace). Returns the ALL-stream draw count.
uint32_t RunClassify(IDevice& device, CBTInstance& instance, CBTFrameParams params,
                     const CBTClassifyDesc& classify, uint32_t frameIndex)
{
    params.TerrainOrigin[2] = static_cast<float>(classify.TargetDepth);
    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    instance.RecordUpdate(*cl, classify, params, frameIndex);
    instance.RecordReadback(*cl);
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    return instance.ReadDrawIndexCount(kDrawStreamAll);
}

// NxN R32_FLOAT height texture filled with a constant baseline, staged through an
// upload buffer (so a later band poke can rewrite a sub-region) and settled in
// ShaderResource. Caller destroys.
TextureHandle MakeHeightTextureN(IDevice& device, uint32_t n, float baseline)
{
    TextureDesc td{};
    td.width = n;
    td.height = n;
    td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) |
               static_cast<uint32_t>(TextureUsage::TransferDst);
    td.persistent = true;
    td.debugName = "CBT.Test.HeightN";
    TextureHandle tex = device.CreateTexture(td);
    if (!tex.IsValid())
        return tex;

    const std::vector<float> data(static_cast<size_t>(n) * n, baseline);
    const size_t bytes = data.size() * sizeof(float);
    const size_t rowPitch = static_cast<size_t>(n) * sizeof(float);
    BufferHandle staging = device.CreateUploadBuffer(bytes, "CBT.Test.HeightStaging");
    device.UpdateBuffer(staging, 0, bytes, data.data());

    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    // Fresh texture: whole-subresource copy from UNDEFINED (discard-tolerant).
    cl->CopyBufferToTextureSubresource(staging, tex, 0, 0, n, n, 0, rowPitch, 1, 0, 0, 0,
                                       ResourceState::Undefined);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest,
                                                      ResourceState::ShaderResource));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    device.DestroyBuffer(staging);
    return tex;
}

// Rewrites texels [minX, maxX) x [minZ, maxZ) of a ShaderResource-resting R32_FLOAT texture to `value`; the texels
// outside keep their values.
void PokeHeightRect(IDevice& device, TextureHandle tex, uint32_t minX, uint32_t minZ, uint32_t maxX, uint32_t maxZ,
                    float value)
{
    const uint32_t columns = maxX - minX;
    const uint32_t rows = maxZ - minZ;
    const std::vector<float> texels(static_cast<size_t>(rows) * columns, value);
    const size_t bytes = texels.size() * sizeof(float);
    const size_t rowPitch = static_cast<size_t>(columns) * sizeof(float);
    BufferHandle staging = device.CreateUploadBuffer(bytes, "CBT.Test.PokeStaging");
    device.UpdateBuffer(staging, 0, bytes, texels.data());

    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->CopyBufferToTextureSubresource(staging, tex, 0, 0, columns, rows, 0, rowPitch, 1, 0, minX, minZ,
                                       ResourceState::ShaderResource);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest,
                                                      ResourceState::ShaderResource));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    device.DestroyBuffer(staging);
}

// The signed side of `point` against an unnormalized plane: >= 0 is inside.
float PlaneSide(const GameEngine::Mathematics::Vector4& plane, const GameEngine::Mathematics::Vector3& point)
{
    return plane.x * point.x + plane.y * point.y + plane.z * point.z + plane.w;
}

// Rewrites rows [minZ, maxZ) of an n-texel-wide texture to `value`.
void PokeHeightBand(IDevice& device, TextureHandle tex, uint32_t n, uint32_t minZ, uint32_t maxZ,
                    float value)
{
    PokeHeightRect(device, tex, 0u, minZ, n, maxZ, value);
}

// CBT_TriangleInFrustum's rule (cbt_layout.glsl) on the kernel's planes: a triangle is out only when all
// three corners are outside one plane.
bool TriangleInFrustum(const float vp[16], const GameEngine::Mathematics::Vector3& a,
                       const GameEngine::Mathematics::Vector3& b, const GameEngine::Mathematics::Vector3& c)
{
    for (const GameEngine::Mathematics::Vector4& plane : FrustumPlanesFromViewProjection(vp))
    {
        if (PlaneSide(plane, a) < 0.0f && PlaneSide(plane, b) < 0.0f && PlaneSide(plane, c) < 0.0f)
            return false;
    }
    return true;
}

// Whether all three cached corners lie farther than `marginM` outside `plane` (a unit inward plane of
// Rendering::ExtractFrustumPlanes).
bool CornersOutsidePlane(const CBTVertexData& vertex, const GameEngine::Mathematics::Vector4& plane, float marginM)
{
    for (const float* corner : {vertex.Corner0, vertex.Corner1, vertex.Corner2})
    {
        if (plane.x * corner[0] + plane.y * corner[1] + plane.z * corner[2] + plane.w >= -marginM)
            return false;
    }
    return true;
}

// 1x1 (or NxN) R32_FLOAT texture cleared to a constant R value, settled in
// ShaderResource — a deterministic height source for the displacement test.
TextureHandle MakeConstantHeightTexture(IDevice& device, float value)
{
    TextureDesc td{};
    td.width = 4;
    td.height = 4;
    td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) |
               static_cast<uint32_t>(TextureUsage::TransferDst);
    td.persistent = true;
    td.debugName = "CBT.Test.Height";
    TextureHandle tex = device.CreateTexture(td);
    if (!tex.IsValid())
        return tex;

    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::Undefined,
                                                      ResourceState::CopyDest));
    const GameEngine::ColorLinear clearValue(value, 0.0f, 0.0f, 0.0f);
    cl->ClearColorImageSubresource(tex, 0, 0, clearValue);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest,
                                                      ResourceState::ShaderResource));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    return tex;
}

// Set the Phase E atlas geometry in the frame params (mirror CBTRenderFeature::BuildFrameParams).
// AtlasParams1.w carries the coarse field's texels/axis (binding 19), not a flat height (the R1 fix).
void SetAtlasParams(CBTFrameParams& p, uint32_t atlasDim, uint32_t slotStride, uint32_t slotsPerRow,
                    uint32_t tileRes, uint32_t tilesX, uint32_t tilesZ, uint32_t coarseDim)
{
    p.AtlasParams0[0] = static_cast<float>(atlasDim);
    p.AtlasParams0[1] = static_cast<float>(slotStride);
    p.AtlasParams0[2] = static_cast<float>(slotsPerRow);
    p.AtlasParams0[3] = static_cast<float>(tileRes);
    p.AtlasParams1[0] = static_cast<float>(tilesX);
    p.AtlasParams1[1] = static_cast<float>(tilesZ);
    p.AtlasParams1[2] = 1.0f; // enabled
    p.AtlasParams1[3] = static_cast<float>(coarseDim);
}

// One live corner's evaluated height (corner.y) + its topological uv (meta.[k], corner.w), read
// from the ALL index stream + CurrentVertex SSBO. `allCount` is the ALL-stream triangle
// count (ReadDrawIndexCount(kDrawStreamAll)/3).
struct CornerYUv
{
    float Y;
    float UvY;
    float UvX;
};
std::vector<CornerYUv> ReadLiveCorners(CBTInstance& instance, uint32_t allCount)
{
    std::vector<CornerYUv> out;
    if (allCount == 0u)
        return out;
    const std::vector<uint32_t> indices =
        instance.DebugReadWords(CBTBinding::IndicesAll, allCount);
    uint32_t maxSlot = 0;
    for (uint32_t s : indices)
        maxSlot = std::max(maxSlot, s);
    const std::vector<uint32_t> verts =
        instance.DebugReadWords(CBTBinding::CurrentVertex, (maxSlot + 1u) * kVertexWordsPerSlot);
    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    for (uint32_t slot : indices)
    {
        const uint32_t base = slot * kVertexWordsPerSlot;
        if (base + 15u >= verts.size())
            continue;
        for (uint32_t k = 0; k < 3u; ++k)
            out.push_back({asFloat(verts[base + k * 4u + 1u]), asFloat(verts[base + 12u + k]),
                           asFloat(verts[base + k * 4u + 3u])});
    }
    return out;
}

// Whole-pool + near-disc split-edge scan for the planar view-priority oracle. Reads every live
// bisector's split edge (corner0..corner2) and reports the whole-pool median plus the median
// restricted to bisectors whose edge midpoint is within `discRadius` of `center` (world XZ; the
// planar patch is flat so Y is ignored). Mirrors the sphere probe's ScanNearPatch.
struct PlanarScan
{
    uint32_t Live = 0;
    uint32_t NearLive = 0;
    double MedEdge = 0.0;
    double NearMedEdge = 0.0;
};
PlanarScan ScanPlanar(CBTInstance& instance, float centerX, float centerZ, double discRadius)
{
    const auto heap = instance.DebugReadWords(CBTBinding::HeapID, kDefaultBisectorPoolSize * 2u);
    const auto verts = instance.DebugReadWords(CBTBinding::CurrentVertex,
                                                     kDefaultBisectorPoolSize * kVertexWordsPerSlot);
    std::vector<double> all, near;
    all.reserve(8192);
    const double r2 = discRadius * discRadius;
    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    for (uint32_t slot = 0; slot < kDefaultBisectorPoolSize; ++slot)
    {
        if (heap[slot * 2u] == 0u && heap[slot * 2u + 1u] == 0u)
            continue;
        const uint32_t base = slot * kVertexWordsPerSlot;
        const float c0x = asFloat(verts[base + 0u]), c0y = asFloat(verts[base + 1u]),
                    c0z = asFloat(verts[base + 2u]);
        const float c2x = asFloat(verts[base + 8u]), c2y = asFloat(verts[base + 9u]),
                    c2z = asFloat(verts[base + 10u]);
        const double dx = c0x - c2x, dy = c0y - c2y, dz = c0z - c2z;
        const double edge = std::sqrt(dx * dx + dy * dy + dz * dz);
        all.push_back(edge);
        const double mx = 0.5 * (c0x + c2x) - centerX, mz = 0.5 * (c0z + c2z) - centerZ;
        if (mx * mx + mz * mz <= r2)
            near.push_back(edge);
    }
    std::sort(all.begin(), all.end());
    std::sort(near.begin(), near.end());
    PlanarScan s{};
    s.Live = static_cast<uint32_t>(all.size());
    s.NearLive = static_cast<uint32_t>(near.size());
    s.MedEdge = all.empty() ? 0.0 : all[all.size() / 2u];
    s.NearMedEdge = near.empty() ? 0.0 : near[near.size() / 2u];
    return s;
}
} // namespace

class CBTScreenSpaceTest : public ::testing::Test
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
    std::unique_ptr<IDevice> m_Device;
    CBTKernelSet m_KernelSet;
};

TEST_F(CBTScreenSpaceTest, FirstGatedFrameInitializesCornersBeforeCulling)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());
    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho);
    const auto params = MakeParams(ortho, 1.0f, 1.0f, 4096.0f, 4096.0f, 0.0f, 0.0f,
                                   1024.0f, 1024.0f, 10000.0f, 5000.0f);
    CBTClassifyDesc classify{};
    classify.Mode = kClassifyScreenSpace;
    classify.TargetDepth = kDefaultBaseDepth;
    classify.GateVertexEval = 1u;
    EXPECT_EQ(RunClassify(*m_Device, instance, params, classify, 0u), kRootIndexCount);
    EXPECT_EQ(instance.ReadDrawIndexCount(kDrawStreamVisible), 0u)
        << "first-frame culling used the zero-filled corners at the origin";
    const auto vertices = instance.DebugReadWords(CBTBinding::CurrentVertex, kVertexWordsPerSlot);
    ASSERT_EQ(vertices.size(), kVertexWordsPerSlot);
    float x = 0.0f;
    std::memcpy(&x, vertices.data(), sizeof(x));
    EXPECT_GE(x, 4096.0f) << "gated first use left the root geometry uninitialized";
    EXPECT_EQ(instance.ReadValidationErrorCount(), 0u);
}

TEST_F(CBTScreenSpaceTest, ForcedTerrainMoveRefreshesVisibilityInSameFrame)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());
    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho);
    auto params = MakeParams(ortho, 1.0f, 1.0f, 4096.0f, 4096.0f, 0.0f, 0.0f,
                              1024.0f, 1024.0f, 10000.0f, 5000.0f);
    CBTClassifyDesc classify{};
    classify.Mode = kClassifyScreenSpace;
    classify.TargetDepth = kDefaultBaseDepth;
    RunClassify(*m_Device, instance, params, classify, 0u);
    RunClassify(*m_Device, instance, params, classify, 1u);
    ASSERT_EQ(instance.ReadDrawIndexCount(kDrawStreamVisible), 0u);

    // Move both roots into view without changing their topology. A force refresh must update
    // the culling inputs as well as the final vertex positions; otherwise this frame has a hole.
    params.TerrainOrigin[0] = -0.5f;
    params.TerrainOrigin[1] = -0.5f;
    EXPECT_EQ(RunClassify(*m_Device, instance, params, classify, 2u), kRootIndexCount);
    EXPECT_EQ(instance.ReadDrawIndexCount(kDrawStreamVisible), kRootIndexCount);
    EXPECT_EQ(instance.ReadValidationErrorCount(), 0u);

    params.TerrainOrigin[0] = 4096.0f;
    params.TerrainOrigin[1] = 4096.0f;
    RunClassify(*m_Device, instance, params, classify, 3u);
    EXPECT_EQ(instance.ReadDrawIndexCount(kDrawStreamVisible), 0u);
}

// Crack lock (plan §8 C4 seam fix): every corner instance that is the SAME logical
// LEB vertex must evaluate to a BIT-IDENTICAL position across all bisectors that
// reference it. Neighbours reach a shared vertex via different bit-paths; if the
// decode accumulated float rounding differently per path, the ulp-different UVs would
// sample ulp-different heights and open sky-coloured cracks under displacement (C3's
// flat Y=0 masked this). The integer decode makes shared corners bit-exact. Identity
// terrain params make each corner's world XZ equal its LEB UV, so this asserts the
// decode exactness directly (flat height -> the crack root cause is the UV).
TEST_F(CBTScreenSpaceTest, SharedCornersAreBitIdentical)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho); // camera unused (depth-target), any valid matrix
    CBTFrameParams idp = MakeParams(ortho, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1024.0f, 1024.0f,
                                    8.0f, 4.0f);

    // Deterministic depth-target refinement of root 0 to a moderate depth (+ the
    // conformance gradient into root 1) — plenty of interior shared vertices reached
    // via distinct paths, none too deep for fp32 exactness.
    CBTClassifyDesc refine{};
    refine.Mode = kClassifyDepthTarget;
    refine.FocusRoot = 0u;
    refine.TargetDepth = kDefaultBaseDepth + 5u;
    for (uint32_t f = 0; f < 8u; ++f)
    {
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        instance.RecordUpdate(*cl, refine, idp, f);
        cl->End();
        std::vector<CommandList*> lists{cl.get()};
        m_Device->ExecuteCommandLists(lists);
        m_Device->WaitForIdle();
    }

    constexpr uint32_t kSlots = 64u;
    // Live slots (HeapID != 0). HeapID is u64 = 2 words/slot; read in batches.
    std::vector<uint64_t> heap(kSlots, 0);
    for (uint32_t base = 0; base < kSlots; base += 15u)
    {
        const uint32_t n = std::min(15u, kSlots - base);
        const auto w = instance.DebugReadWords(CBTBinding::HeapID, n * 2u, base * 2u);
        for (uint32_t i = 0; i < n; ++i)
            std::memcpy(&heap[base + i], &w[i * 2u], sizeof(uint64_t));
    }

    // Quantize world XZ (== UV here) to a grid far finer than the tessellation to key
    // "the same logical vertex", then assert every instance's raw float bits match.
    struct Bits
    {
        uint32_t X, Y, Z;
    };
    std::map<std::pair<int32_t, int32_t>, Bits> seen;
    uint32_t liveCorners = 0;
    uint32_t sharedHits = 0;
    for (uint32_t slot = 0; slot < kSlots; ++slot)
    {
        if (heap[slot] == 0ull)
            continue;
        const auto w = instance.DebugReadWords(CBTBinding::CurrentVertex, 12u, slot * kVertexWordsPerSlot);
        for (uint32_t k = 0; k < 3u; ++k)
        {
            Bits b{w[k * 4u + 0u], w[k * 4u + 1u], w[k * 4u + 2u]};
            float cx, cz;
            std::memcpy(&cx, &b.X, sizeof(float));
            std::memcpy(&cz, &b.Z, sizeof(float));
            const std::pair<int32_t, int32_t> key{static_cast<int32_t>(std::lround(cx * 65536.0f)),
                                                  static_cast<int32_t>(std::lround(cz * 65536.0f))};
            ++liveCorners;
            auto it = seen.find(key);
            if (it == seen.end())
            {
                seen.emplace(key, b);
            }
            else
            {
                ++sharedHits;
                EXPECT_EQ(it->second.X, b.X) << "shared corner X not bit-identical (crack) at slot " << slot;
                EXPECT_EQ(it->second.Y, b.Y) << "shared corner Y not bit-identical (crack) at slot " << slot;
                EXPECT_EQ(it->second.Z, b.Z) << "shared corner Z not bit-identical (crack) at slot " << slot;
            }
        }
    }
    EXPECT_GT(liveCorners, kRootHalfedgeCount * 3u) << "refinement never grew past the roots";
    EXPECT_GT(sharedHits, 0u) << "no shared vertices found — the test exercised nothing";
}

// VertexEval displaces each corner to the sampled terrain height: corner.y ==
// texel * heightScale + originY, and world XZ == origin + uv * size. Constant height
// texture (0.5) + known params -> hand-computed corner Y.
TEST_F(CBTScreenSpaceTest, HeightDisplacementMatchesHeightSource)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kTexel = 0.5f;
    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 10.0f;
    constexpr float kSizeX = 200.0f;
    constexpr float kSizeZ = 200.0f;
    constexpr float kOriginX = -100.0f;
    constexpr float kOriginZ = -100.0f;
    const float kExpectedY = kTexel * kHeightScale + kOriginY; // 60

    TextureHandle height = MakeConstantHeightTexture(*m_Device, kTexel);
    ASSERT_TRUE(height.IsValid());
    instance.SetHeightSource(0u, height); // frame 0 -> ring slot 0 (RecordUpdate below uses frameIndex 0)

    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho); // camera unused (depth-target inert), any valid matrix
    CBTFrameParams params = MakeParams(ortho, kSizeX, kSizeZ, kOriginX, kOriginZ, kHeightScale,
                                       kOriginY, 1024.0f, 1024.0f, 8.0f, 4.0f);

    // Depth-target inert: roots only, so exactly the 2 root triangles are displaced.
    auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    instance.RecordUpdate(*cl, CBTInertClassify(), params, 0u);
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    m_Device->ExecuteCommandLists(lists);
    m_Device->WaitForIdle();

    // Root 0 (slot 0): 16 words/slot; corner k = (worldX, height, worldZ, uv.x).
    const auto w = instance.DebugReadWords(CBTBinding::CurrentVertex, 12u, 0u);
    for (uint32_t k = 0; k < 3u; ++k)
    {
        float cy = 0.0f, cx = 0.0f, cz = 0.0f;
        std::memcpy(&cx, &w[k * 4u + 0u], sizeof(float));
        std::memcpy(&cy, &w[k * 4u + 1u], sizeof(float));
        std::memcpy(&cz, &w[k * 4u + 2u], sizeof(float));
        EXPECT_NEAR(cy, kExpectedY, 1e-2f) << "corner " << k << " height not displaced";
        // World XZ stays inside the terrain bounds [origin, origin+size].
        EXPECT_GE(cx, kOriginX - 1e-2f);
        EXPECT_LE(cx, kOriginX + kSizeX + 1e-2f);
        EXPECT_GE(cz, kOriginZ - 1e-2f);
        EXPECT_LE(cz, kOriginZ + kSizeZ + 1e-2f);
    }

    m_Device->DestroyTexture(height);
}

// ---------------------------------------------------------------------------
// Phase E resident-window atlas — GPU sample oracles (design §3.3). VertexEval's
// height sample resolves terrain UV -> tile -> slot -> atlas texel through the
// indirection SSBO (binding 17) + atlas texture (binding 18) when atlas-enabled.
// ---------------------------------------------------------------------------
namespace
{
// Pack a tileRes^2 heightfield into a single (tileRes+2)^2 slot: interior at (1,1),
// 1-texel apron = edge duplication (so hardware bilinear at the slot edge is clamped).
std::vector<float> PackSingleSlot(uint32_t tileRes, const std::vector<float>& tile)
{
    const uint32_t dim = tileRes + 2u;
    std::vector<float> atlas(static_cast<size_t>(dim) * dim, 0.0f);
    auto at = [&](uint32_t ax, uint32_t az) -> float& { return atlas[az * dim + ax]; };
    for (uint32_t z = 0; z < tileRes; ++z)
        for (uint32_t x = 0; x < tileRes; ++x)
            at(1u + x, 1u + z) = tile[z * tileRes + x];
    for (uint32_t i = 0; i < tileRes; ++i)
    {
        at(0u, 1u + i) = tile[i * tileRes + 0u];              // left apron
        at(tileRes + 1u, 1u + i) = tile[i * tileRes + (tileRes - 1u)]; // right apron
        at(1u + i, 0u) = tile[0u * tileRes + i];              // top apron
        at(1u + i, tileRes + 1u) = tile[(tileRes - 1u) * tileRes + i]; // bottom apron
    }
    return atlas;
}

// A resident (slot 0) / non-resident (kAtlasNoSlot) 16-B indirection row as raw bytes.
std::vector<uint8_t> MakeRow(uint32_t slot, uint32_t generation)
{
    std::vector<uint8_t> row(16, 0);
    std::memcpy(row.data() + 0, &slot, 4);
    std::memcpy(row.data() + 4, &generation, 4);
    // TileKey (+8) stays 0, the key of tile (0, 0); Fade (+12) stays 0.
    return row;
}
} // namespace

// The atlas path is TAKEN and correct: with the unified height source bound to a WRONG
// constant and the atlas holding a varying pattern, the evaluated root-corner heights must
// reflect the ATLAS (per-corner tile texel), never the unified constant. This both proves the
// UV->tile->slot->texel resolve at grid points and DISCRIMINATES the swap (disable it —
// AtlasParams1.z = 0 — and every corner collapses to the unified constant).
TEST_F(CBTScreenSpaceTest, AtlasResolveSamplesAtlasNotUnifiedHeight)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr uint32_t kTileRes = 9;
    constexpr uint32_t kApron = 1;
    constexpr uint32_t kDim = kTileRes + 2u * kApron; // 11
    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 10.0f;
    constexpr float kUnifiedConst = 0.9f; // the WRONG answer (0.9*100+10 = 100)

    // A pattern that differs at every corner so a per-corner match is meaningful.
    std::vector<float> tile(kTileRes * kTileRes);
    for (uint32_t z = 0; z < kTileRes; ++z)
        for (uint32_t x = 0; x < kTileRes; ++x)
            tile[z * kTileRes + x] = 0.10f + 0.08f * static_cast<float>(x) + 0.02f * static_cast<float>(z);

    const std::vector<float> atlasData = PackSingleSlot(kTileRes, tile);
    TextureHandle atlasTex = MakeR32Texture(*m_Device, kDim, kDim, atlasData, "CBT.Test.Atlas");
    TextureHandle unifiedTex = MakeConstantHeightTexture(*m_Device, kUnifiedConst);
    ASSERT_TRUE(atlasTex.IsValid() && unifiedTex.IsValid());

    instance.SetHeightSource(0u, unifiedTex);   // the unified path would give kUnifiedConst
    instance.SetAtlasSource(0u, atlasTex);      // the atlas path gives the pattern
    const std::vector<uint8_t> row = MakeRow(/*slot*/ 0u, /*gen*/ 1u);
    instance.UploadAtlasRows(0u, row.data(), 1u);

    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho);
    CBTFrameParams params = MakeParams(ortho, 200.0f, 200.0f, -100.0f, -100.0f, kHeightScale,
                                       kOriginY, 1024.0f, 1024.0f, 8.0f, 4.0f);
    SetAtlasParams(params, kDim, kDim, /*slotsPerRow*/ 1u, kTileRes, /*tilesX*/ 1u, /*tilesZ*/ 1u,
                   /*coarseDim*/ 0u); // whole tile resident -> the coarse fallback is never taken

    auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    instance.RecordUpdate(*cl, CBTInertClassify(), params, 0u); // roots only
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    m_Device->ExecuteCommandLists(lists);
    m_Device->WaitForIdle();

    // Roots occupy slots 0 and 1; read both full slots. corner k: (x,y,z,uv.x) then meta.
    const auto w = instance.DebugReadWords(CBTBinding::CurrentVertex, 2u * kVertexWordsPerSlot);
    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    uint32_t checked = 0, differsFromUnified = 0;
    for (uint32_t slot = 0; slot < 2u; ++slot)
    {
        const uint32_t base = slot * kVertexWordsPerSlot;
        for (uint32_t k = 0; k < 3u; ++k)
        {
            const float cy = asFloat(w[base + k * 4u + 1u]);
            const float uvx = asFloat(w[base + k * 4u + 3u]);
            const float uvy = asFloat(w[base + 12u + k]);
            // Grid-point corner UVs (0 or 1) map to tile texel 0 or tileRes-1.
            const uint32_t tx = uvx > 0.5f ? kTileRes - 1u : 0u;
            const uint32_t tz = uvy > 0.5f ? kTileRes - 1u : 0u;
            const float expected = tile[tz * kTileRes + tx] * kHeightScale + kOriginY;
            EXPECT_NEAR(cy, expected, 1e-2f)
                << "atlas corner (uv " << uvx << "," << uvy << ") height mismatch";
            if (std::abs(cy - (kUnifiedConst * kHeightScale + kOriginY)) > 1.0f)
                ++differsFromUnified;
            ++checked;
        }
    }
    EXPECT_GT(checked, 0u);
    EXPECT_GT(differsFromUnified, 0u)
        << "every corner equalled the unified constant — the atlas path was not taken (swap broken)";

    m_Device->DestroyTexture(atlasTex);
    m_Device->DestroyTexture(unifiedTex);
}

// Risk 3 / R1 (PR #506 fix) on the GPU: a kAtlasNoSlot indirection row resolves through the COARSE
// FIELD (binding 19), height-continuous with resident relief — not the flat representative height
// the dark-ship sampled (which cracked the frontier). The whole tile is non-resident, so every
// corner reads the coarse field's endpoint-exact texel at its UV. DISCRIMINATOR: the coarse field
// is a ramp, so corners at u=0 and u=1 read DIFFERENT heights — a flat fallback would collapse them
// all to one value (the shipped bug). Disabling the coarse bind (default 1x1 -> 0) reads 0 instead.
TEST_F(CBTScreenSpaceTest, AtlasNonResidentTileReadsCoarseField)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr uint32_t kTileRes = 9;
    constexpr uint32_t kDim = kTileRes + 2u;
    constexpr uint32_t kCoarseDim = 8u;
    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 10.0f;

    // A non-zero atlas so "read the coarse field" is distinguishable from "read a resident slot".
    std::vector<float> tile(kTileRes * kTileRes, 0.95f);
    const std::vector<float> atlasData = PackSingleSlot(kTileRes, tile);
    TextureHandle atlasTex = MakeR32Texture(*m_Device, kDim, kDim, atlasData, "CBT.Test.Atlas");

    // Coarse field: a ramp in u. Corner UVs are grid points (0 or 1) -> coarse texel 0 or dim-1
    // (the sample is endpoint-exact), so corners at u=0 read 0.2 and at u=1 read 0.7 — distinct.
    std::vector<float> coarse(static_cast<size_t>(kCoarseDim) * kCoarseDim);
    auto coarseVal = [](uint32_t x) { return 0.2f + 0.5f * static_cast<float>(x) / static_cast<float>(kCoarseDim - 1u); };
    for (uint32_t z = 0; z < kCoarseDim; ++z)
        for (uint32_t x = 0; x < kCoarseDim; ++x)
            coarse[static_cast<size_t>(z) * kCoarseDim + x] = coarseVal(x);
    TextureHandle coarseTex = MakeR32Texture(*m_Device, kCoarseDim, kCoarseDim, coarse, "CBT.Test.CoarseField");
    ASSERT_TRUE(atlasTex.IsValid() && coarseTex.IsValid());

    instance.SetAtlasSource(0u, atlasTex);
    instance.SetCoarseSource(0u, coarseTex);
    // kAtlasNoSlot row -> the whole tile is out of the resident window -> coarse fallback.
    const std::vector<uint8_t> row = MakeRow(/*slot*/ 0xFFFFFFFFu, /*gen*/ 0u);
    instance.UploadAtlasRows(0u, row.data(), 1u);

    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho);
    CBTFrameParams params = MakeParams(ortho, 200.0f, 200.0f, -100.0f, -100.0f, kHeightScale,
                                       kOriginY, 1024.0f, 1024.0f, 8.0f, 4.0f);
    SetAtlasParams(params, kDim, kDim, 1u, kTileRes, 1u, 1u, /*coarseDim*/ kCoarseDim);

    auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    instance.RecordUpdate(*cl, CBTInertClassify(), params, 0u);
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    m_Device->ExecuteCommandLists(lists);
    m_Device->WaitForIdle();

    const auto w = instance.DebugReadWords(CBTBinding::CurrentVertex, 2u * kVertexWordsPerSlot);
    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    uint32_t sawLow = 0, sawHigh = 0; // corners at u=0 vs u=1 -> the ramp's ends (discrimination)
    for (uint32_t slot = 0; slot < 2u; ++slot)
        for (uint32_t k = 0; k < 3u; ++k)
        {
            const float cy = asFloat(w[slot * kVertexWordsPerSlot + k * 4u + 1u]);
            const float uvx = asFloat(w[slot * kVertexWordsPerSlot + k * 4u + 3u]);
            const uint32_t cx = uvx > 0.5f ? kCoarseDim - 1u : 0u;
            const float expected = coarseVal(cx) * kHeightScale + kOriginY;
            EXPECT_NEAR(cy, expected, 1e-2f) << "non-resident corner did not read the coarse field (u=" << uvx << ")";
            if (uvx < 0.5f)
                ++sawLow;
            else
                ++sawHigh;
        }
    EXPECT_GT(sawLow, 0u);
    EXPECT_GT(sawHigh, 0u) << "no u=1 corner sampled — the ramp discrimination did not exercise";
    // A flat fallback would read one constant at every corner; the ramp read above proves the field
    // varies with UV (the shipped flat-fallback bug the R1 fix removes).
    m_Device->DestroyTexture(atlasTex);
    m_Device->DestroyTexture(coarseTex);
}

namespace
{
// Pack tile `slot`'s heightfield into slot `slot` of a slotsPerRow x N atlas (interior at the slot
// origin + apron, 1-texel edge-duplication) — the multi-slot generalization of PackSingleSlot,
// matching CBT_AtlasSlotUV's slot origin (col*slotStride, row*slotStride).
void PackSlotInto(std::vector<float>& atlas, uint32_t atlasDim, uint32_t slotStride,
                  uint32_t slotsPerRow, uint32_t slot, uint32_t tileRes, const std::vector<float>& tile)
{
    const uint32_t ox = (slot % slotsPerRow) * slotStride;
    const uint32_t oy = (slot / slotsPerRow) * slotStride;
    auto at = [&](uint32_t ax, uint32_t az) -> float& { return atlas[static_cast<size_t>(az) * atlasDim + ax]; };
    for (uint32_t z = 0; z < tileRes; ++z)
        for (uint32_t x = 0; x < tileRes; ++x)
            at(ox + 1u + x, oy + 1u + z) = tile[z * tileRes + x];
    for (uint32_t i = 0; i < tileRes; ++i)
    {
        at(ox + 0u, oy + 1u + i) = tile[i * tileRes + 0u];
        at(ox + tileRes + 1u, oy + 1u + i) = tile[i * tileRes + (tileRes - 1u)];
        at(ox + 1u + i, oy + 0u) = tile[0u * tileRes + i];
        at(ox + 1u + i, oy + tileRes + 1u) = tile[(tileRes - 1u) * tileRes + i];
    }
}
} // namespace

// F6: a >=2x2-slot atlas — the coverage the single-slot oracles (slotsPerRow=1, slot 0) structurally
// cannot give. Slot 0 sits at col==row==0, where a col/row swap in CBT_AtlasSlotUV is a no-op. Here 4
// tiles map to 4 slots (slot = tz*2 + tx) so slots 1 and 2 have col!=row; each holds a DISTINCT base
// height. Every terrain corner must read ITS tile's slot. Under a col/row swap slots 1<->2 read each
// other's base -> the per-corner check fails (DISCRIMINATOR: swap interiorX/interiorY in
// CBT_AtlasSlotUV to falsify). Each row carries the TileKey of its tile, so every row resolves.
TEST_F(CBTScreenSpaceTest, AtlasResolve2x2DistinctSlotsCatchColRowSwap)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr uint32_t kTileRes = 9;
    constexpr uint32_t kApron = 1;
    constexpr uint32_t kSlotStride = kTileRes + 2u * kApron; // 11
    constexpr uint32_t kSlotsPerRow = 2;
    constexpr uint32_t kAtlasDim = kSlotsPerRow * kSlotStride; // 22
    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 10.0f;

    // Distinct base per slot; a small +x ramp so the corner lands on the slot's interior edge (not a
    // shared origin texel) — a within-slot addressing error diverges too.
    const float base[4] = {0.10f, 0.30f, 0.60f, 0.85f};
    auto tileFor = [&](uint32_t slot) {
        std::vector<float> t(kTileRes * kTileRes);
        for (uint32_t z = 0; z < kTileRes; ++z)
            for (uint32_t x = 0; x < kTileRes; ++x)
                t[z * kTileRes + x] =
                    base[slot] + 0.02f * static_cast<float>(x) / static_cast<float>(kTileRes - 1u);
        return t;
    };
    std::vector<float> atlas(static_cast<size_t>(kAtlasDim) * kAtlasDim, 0.0f);
    for (uint32_t s = 0; s < 4u; ++s)
        PackSlotInto(atlas, kAtlasDim, kSlotStride, kSlotsPerRow, s, kTileRes, tileFor(s));
    TextureHandle atlasTex = MakeR32Texture(*m_Device, kAtlasDim, kAtlasDim, atlas, "CBT.Test.Atlas");
    ASSERT_TRUE(atlasTex.IsValid());
    instance.SetAtlasSource(0u, atlasTex);

    // Row (tileIndex = tz*tilesX + tx = s) -> slot s, keyed (tz << 16) | tx like CBT_AtlasTileKey.
    std::vector<uint8_t> rows(4u * 16u, 0);
    for (uint32_t s = 0; s < 4u; ++s)
    {
        std::memcpy(rows.data() + s * 16u + 0u, &s, 4);
        const uint32_t gen = 1u;
        std::memcpy(rows.data() + s * 16u + 4u, &gen, 4);
        const uint32_t tileKey = ((s / 2u) << 16u) | (s % 2u);
        std::memcpy(rows.data() + s * 16u + 8u, &tileKey, 4);
    }
    instance.UploadAtlasRows(0u, rows.data(), 4u);

    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho);
    CBTFrameParams params = MakeParams(ortho, 200.0f, 200.0f, -100.0f, -100.0f, kHeightScale,
                                       kOriginY, 1024.0f, 1024.0f, 8.0f, 4.0f);
    SetAtlasParams(params, kAtlasDim, kSlotStride, kSlotsPerRow, kTileRes, /*tilesX*/ 2u, /*tilesZ*/ 2u,
                   /*coarseDim*/ 0u);

    auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    instance.RecordUpdate(*cl, CBTInertClassify(), params, 0u); // roots only -> the 4 terrain corners
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    m_Device->ExecuteCommandLists(lists);
    m_Device->WaitForIdle();

    const auto w = instance.DebugReadWords(CBTBinding::CurrentVertex, 2u * kVertexWordsPerSlot);
    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    uint32_t checkedCorners = 0;
    bool sawSlot1 = false, sawSlot2 = false;
    for (uint32_t slot = 0; slot < 2u; ++slot)
        for (uint32_t k = 0; k < 3u; ++k)
        {
            const float cy = asFloat(w[slot * kVertexWordsPerSlot + k * 4u + 1u]);
            const float uvx = asFloat(w[slot * kVertexWordsPerSlot + k * 4u + 3u]);
            const float uvy = asFloat(w[slot * kVertexWordsPerSlot + 12u + k]);
            const uint32_t tx = uvx > 0.5f ? 1u : 0u;
            const uint32_t tz = uvy > 0.5f ? 1u : 0u;
            const uint32_t s = tz * 2u + tx;
            const float rampX = uvx > 0.5f ? 0.02f : 0.0f; // localU 1 -> ramp end, localU 0 -> ramp start
            const float expected = (base[s] + rampX) * kHeightScale + kOriginY;
            EXPECT_NEAR(cy, expected, 5e-2f) << "2x2 corner (uv " << uvx << "," << uvy << ") read slot "
                                             << s << " wrong (col/row swap or slot addressing)";
            if (s == 1u)
                sawSlot1 = true;
            if (s == 2u)
                sawSlot2 = true;
            ++checkedCorners;
        }
    EXPECT_GT(checkedCorners, 0u);
    EXPECT_TRUE(sawSlot1 && sawSlot2)
        << "the swap-sensitive slots (col!=row) were not both sampled — test not discriminating";
    m_Device->DestroyTexture(atlasTex);
}

namespace
{
// A cliff and a slope on a 33 x 33 lattice: every sample after column kCliffColumn stands
// kCliffRise higher, and the whole field rises linearly along z. Between two lattice samples the
// CPU height field reads their bilinear blend, so a sampler that blends at any other position
// lands up to the cliff's height away from it.
constexpr uint32_t kLatticeDim = 33u;
constexpr uint32_t kCliffColumn = 20u;
constexpr float kCliffRise = 0.6f;
constexpr float kSlopeRise = 0.3f;
constexpr float kLatticeTerrainSize = 256.0f;
constexpr float kLatticeHeightScale = 10.0f;
constexpr float kLatticeOriginY = 5.0f;

GameEngine::Terrain::HeightfieldData MakeCliffAndSlopeHeightfield()
{
    GameEngine::Terrain::HeightfieldData field(kLatticeDim, kLatticeDim);
    for (uint32_t z = 0; z < kLatticeDim; ++z)
        for (uint32_t x = 0; x < kLatticeDim; ++x)
            field.SetSample(x, z,
                            (x > kCliffColumn ? kCliffRise : 0.0f) +
                                kSlopeRise * static_cast<float>(z) / static_cast<float>(kLatticeDim - 1u));
    return field;
}

CBTFrameParams MakeLatticeTerrainParams()
{
    constexpr float kView = 1024.0f;
    // The whole terrain on screen (NDC [0, 1], 2 px per meter), so the cliff's cell is in the frustum. A cap
    // facet (4 m legs) projects 32 px^2 against the 16 px^2 split area and an 11.3 px split edge against the
    // 8 px split edge, so the area metric and the planar criterion both refine to the cap.
    float ortho[16];
    MakeOrthoTopDown(1.0f / kLatticeTerrainSize, ortho);
    return MakeParams(ortho, kLatticeTerrainSize, kLatticeTerrainSize, 0.0f, 0.0f, kLatticeHeightScale,
                      kLatticeOriginY, kView, kView, 8.0f, 4.0f);
}

struct HeightfieldAgreement
{
    uint32_t Corners = 0;
    uint32_t CliffCellCorners = 0; // corners strictly between the cliff's two lattice columns
    float MaxError = 0.0f;         // largest |rendered - CPU| over every live corner, metres
};

// Refines the terrain to the depth cap (4 m legs on 256 m, so corners fall on every lattice point
// and every cell centre), evaluating every corner each frame, then compares each live corner's
// height with the CPU height field at the corner's own UV.
HeightfieldAgreement RefineAndCompareWithHeightfield(IDevice& device, CBTInstance& instance,
                                                     const CBTFrameParams& params,
                                                     const GameEngine::Terrain::HeightfieldData& field)
{
    CBTClassifyDesc refine{};
    refine.Mode = kClassifyScreenSpace;
    refine.TargetDepth = 13u;
    refine.GateVertexEval = 0u;
    uint32_t previous = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t frame = 0; frame < 48u && stable < 2u; ++frame)
    {
        const uint32_t count = RunClassify(device, instance, params, refine, frame);
        stable = (count == previous) ? stable + 1u : 0u;
        previous = count;
    }

    const float cellU = 1.0f / static_cast<float>(kLatticeDim - 1u);
    const float cliffU0 = static_cast<float>(kCliffColumn) * cellU;
    const float cliffU1 = cliffU0 + cellU;
    HeightfieldAgreement result;
    const uint32_t triangles = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
    for (const CornerYUv& corner : ReadLiveCorners(instance, triangles))
    {
        const float expected =
            field.SampleBilinear(corner.UvX, corner.UvY) * kLatticeHeightScale + kLatticeOriginY;
        result.MaxError = std::max(result.MaxError, std::abs(corner.Y - expected));
        ++result.Corners;
        if (corner.UvX > cliffU0 && corner.UvX < cliffU1)
            ++result.CliffCellCorners;
    }
    return result;
}
} // namespace

// The rendered surface is the CPU height field on a single or unified height texture: every
// refined corner, on a lattice point or between two, sits at HeightfieldData::SampleBilinear's
// height for its UV, across a cliff and along a slope.
TEST_F(CBTScreenSpaceTest, RefinedCornersMatchTheCpuHeightfieldOnTheHeightTexture)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    const GameEngine::Terrain::HeightfieldData field = MakeCliffAndSlopeHeightfield();
    const std::vector<float> samples(field.GetRawSamples(), field.GetRawSamples() + field.GetSampleCount());
    TextureHandle height = MakeR32Texture(*m_Device, kLatticeDim, kLatticeDim, samples, "CBT.Test.Height");
    ASSERT_TRUE(height.IsValid());
    for (uint32_t s = 0; s < kCBTFrameParamsRing; ++s)
        instance.SetHeightSource(s, height);

    const HeightfieldAgreement agreement =
        RefineAndCompareWithHeightfield(*m_Device, instance, MakeLatticeTerrainParams(), field);
    EXPECT_GT(agreement.CliffCellCorners, 0u) << "no corner landed inside the cliff's cell";
    EXPECT_GT(agreement.Corners, 8192u) << "the tree did not refine to the depth cap";
    EXPECT_LT(agreement.MaxError, 1e-2f) << "a rendered corner is off the CPU height field";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    m_Device->DestroyTexture(height);
}

// The same agreement through the resident-window atlas: the field packed as one resident tile.
TEST_F(CBTScreenSpaceTest, RefinedCornersMatchTheCpuHeightfieldOnTheAtlas)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    const GameEngine::Terrain::HeightfieldData field = MakeCliffAndSlopeHeightfield();
    const std::vector<float> samples(field.GetRawSamples(), field.GetRawSamples() + field.GetSampleCount());
    constexpr uint32_t kSlotDim = kLatticeDim + 2u; // one-texel apron on each side
    TextureHandle atlasTex = MakeR32Texture(*m_Device, kSlotDim, kSlotDim, PackSingleSlot(kLatticeDim, samples), "CBT.Test.Atlas");
    ASSERT_TRUE(atlasTex.IsValid());
    const std::vector<uint8_t> row = MakeRow(/*slot*/ 0u, /*gen*/ 1u);
    for (uint32_t s = 0; s < kCBTFrameParamsRing; ++s)
    {
        instance.SetAtlasSource(s, atlasTex);
        instance.UploadAtlasRows(s, row.data(), 1u);
    }

    CBTFrameParams params = MakeLatticeTerrainParams();
    SetAtlasParams(params, kSlotDim, kSlotDim, /*slotsPerRow*/ 1u, kLatticeDim, /*tilesX*/ 1u,
                   /*tilesZ*/ 1u, /*coarseDim*/ 0u);
    const HeightfieldAgreement agreement = RefineAndCompareWithHeightfield(*m_Device, instance, params, field);
    EXPECT_GT(agreement.CliffCellCorners, 0u) << "no corner landed inside the cliff's cell";
    EXPECT_GT(agreement.Corners, 8192u) << "the tree did not refine to the depth cap";
    EXPECT_LT(agreement.MaxError, 1e-2f) << "a rendered corner is off the CPU height field";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    m_Device->DestroyTexture(atlasTex);
}

// ---------------------------------------------------------------------------
// The paged height resolve (bindings 22 and 23, CBT_SampleHeight's AtlasParams1.z == 2 branch):
// a 129 x 129 field of two levels, one page each, in a cache of 2 x 2 slots of 130 x 130 texels.
// ---------------------------------------------------------------------------
namespace
{
constexpr uint32_t kPagedSamples = 129u;    // level 0: one page of 128 owned samples + its last
constexpr uint32_t kPageStride = 130u;      // mirror PageStreaming::kPageStrideSamples
constexpr uint32_t kPagedSlotsPerRow = 2u;
constexpr uint32_t kPagedSlotCount = 4u;
constexpr uint32_t kPagedCacheDim = kPagedSlotsPerRow * kPageStride;
constexpr uint32_t kPageEntryLevelShift = 24u; // mirror PageStreaming::kPageLevelShift

// The normalized height slot `slot` holds at its stride texel (x, z): a ramp distinct per slot.
float PagedSlotRamp(uint32_t slot, uint32_t x, uint32_t z)
{
    return 0.1f * static_cast<float>(slot) + 0.001f * static_cast<float>(x) + 0.002f * static_cast<float>(z);
}

std::vector<float> MakePagedCache()
{
    std::vector<float> cache(static_cast<size_t>(kPagedCacheDim) * kPagedCacheDim, 0.0f);
    for (uint32_t slot = 0; slot < kPagedSlotCount; ++slot)
    {
        const uint32_t originX = (slot % kPagedSlotsPerRow) * kPageStride;
        const uint32_t originZ = (slot / kPagedSlotsPerRow) * kPageStride;
        for (uint32_t z = 0; z < kPageStride; ++z)
            for (uint32_t x = 0; x < kPageStride; ++x)
                cache[(originZ + z) * kPagedCacheDim + originX + x] = PagedSlotRamp(slot, x, z);
    }
    return cache;
}

// The binding-22 words of the two-level field (CBTLayout.h's layout, what PackPageTableWords
// writes): level 0's one page in `level0Slot` with arrival fade `level0Fade`, level 1's in
// `level1Slot`, settled; every other slot settled.
std::vector<uint32_t> PackTwoLevelPageTable(uint32_t level0Slot, float level0Fade, uint32_t level1Slot)
{
    std::vector<uint32_t> words(kCBTPageFadeOffsetWords + kPagedSlotCount + 2u, 0u);
    words[0] = kPagedSamples;
    words[1] = kPagedSamples;
    words[2] = 2u; // level count
    words[3] = kPagedSlotsPerRow;
    words[4] = kPagedSlotCount;
    for (uint32_t level = 0; level < 2u; ++level)
    {
        uint32_t* shape = words.data() + kCBTPageHeaderWords + 4u * level;
        shape[0] = level; // first entry
        shape[1] = 1u;    // pages X
        shape[2] = 1u;    // pages Z
    }
    for (uint32_t slot = 0; slot < kPagedSlotCount; ++slot)
    {
        const float fade = slot == level0Slot ? level0Fade : 1.0f;
        std::memcpy(&words[kCBTPageFadeOffsetWords + slot], &fade, sizeof(fade));
    }
    words[kCBTPageFadeOffsetWords + kPagedSlotCount + 0u] = level0Slot | (0u << kPageEntryLevelShift);
    words[kCBTPageFadeOffsetWords + kPagedSlotCount + 1u] = level1Slot | (1u << kPageEntryLevelShift);
    return words;
}

// The normalized height the two-level table resolves at a root corner (terrain UV 0 or 1 on each
// axis): level 0's lattice is 0 or 128, level 1's 0 or 64, each offset by the one-texel apron.
float ExpectedPagedCorner(float u, float v, uint32_t level0Slot, float level0Fade, uint32_t level1Slot)
{
    const uint32_t x0 = u > 0.5f ? kPagedSamples : 1u;
    const uint32_t z0 = v > 0.5f ? kPagedSamples : 1u;
    const uint32_t x1 = u > 0.5f ? (kPagedSamples - 1u) / 2u + 1u : 1u;
    const uint32_t z1 = v > 0.5f ? (kPagedSamples - 1u) / 2u + 1u : 1u;
    return level0Fade * PagedSlotRamp(level0Slot, x0, z0) + (1.0f - level0Fade) * PagedSlotRamp(level1Slot, x1, z1);
}

// Writes two page tables into slots 0 and 1 of a ring of `slotWords` words a slot and runs VertexEval in
// each frame: frame 0 resolves level 0 settled in slot 1, frame 1 resolves level 0 half-faded in slot 3
// over level 1 in slot 2.
void ExpectEachFrameResolvesItsOwnPageTable(IDevice& device, CBTInstance& instance, TextureHandle cacheTex,
                                            uint32_t slotWords)
{
    struct FrameTable
    {
        uint32_t Level0Slot;
        float Level0Fade;
        uint32_t Level1Slot;
    };
    constexpr std::array<FrameTable, 2> kTables{{{1u, 1.0f, 2u}, {3u, 0.5f, 2u}}};
    BufferDesc desc{};
    desc.size = static_cast<size_t>(kTables.size()) * slotWords * sizeof(uint32_t);
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName = "CBT.Test.PageTableRing";
    const BufferHandle ring = device.CreateBuffer(desc);
    ASSERT_TRUE(ring.IsValid());
    for (uint32_t frame = 0; frame < kTables.size(); ++frame)
    {
        const FrameTable& t = kTables[frame];
        const std::vector<uint32_t> words = PackTwoLevelPageTable(t.Level0Slot, t.Level0Fade, t.Level1Slot);
        ASSERT_LE(words.size(), slotWords);
        device.UpdateBuffer(ring, static_cast<size_t>(frame) * slotWords * sizeof(uint32_t),
                            words.size() * sizeof(uint32_t), words.data());
        instance.SetPageCacheSource(frame, cacheTex);
    }

    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 10.0f;
    float ortho[16];
    MakeOrthoTopDown(1.0f, ortho);
    CBTFrameParams params = MakeParams(ortho, 200.0f, 200.0f, -100.0f, -100.0f, kHeightScale, kOriginY,
                                       1024.0f, 1024.0f, 8.0f, 4.0f);
    params.AtlasParams1[2] = 2.0f; // the paged resolve (CBTRenderFeature::BuildFrameParams)

    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    for (uint32_t frame = 0; frame < kTables.size(); ++frame)
    {
        instance.SetPageTable(ring, frame * slotWords);
        auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        instance.RecordUpdate(*cl, CBTInertClassify(), params, frame); // roots only
        cl->End();
        std::vector<CommandList*> lists{cl.get()};
        device.ExecuteCommandLists(lists);
        device.WaitForIdle();

        const FrameTable& t = kTables[frame];
        const auto w = instance.DebugReadWords(CBTBinding::CurrentVertex, 2u * kVertexWordsPerSlot);
        for (uint32_t slot = 0; slot < 2u; ++slot)
        {
            const uint32_t base = slot * kVertexWordsPerSlot;
            for (uint32_t k = 0; k < 3u; ++k)
            {
                const float cy = asFloat(w[base + k * 4u + 1u]);
                const float u = asFloat(w[base + k * 4u + 3u]);
                const float v = asFloat(w[base + 12u + k]);
                const float expected =
                    ExpectedPagedCorner(u, v, t.Level0Slot, t.Level0Fade, t.Level1Slot) * kHeightScale + kOriginY;
                EXPECT_NEAR(cy, expected, 1e-2f) << "frame " << frame << " corner (uv " << u << "," << v << ")";
            }
        }
    }
    instance.SetPageTable({}, 0u);
    device.DestroyBuffer(ring);
}

} // namespace

// The production paged path, for a small ring and a large one: each frame binds its own ring slot through
// CBTInstance::SetPageTable, and each slot holds its own ramp. A shader that reads the slot of another
// frame lands on another height.
TEST_F(CBTScreenSpaceTest, PagedResolveReadsThisFramesPageTableAndCache)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    TextureHandle cacheTex = MakeR32Texture(*m_Device, kPagedCacheDim, kPagedCacheDim, MakePagedCache(), "CBT.Test.PagedCache");
    ASSERT_TRUE(cacheTex.IsValid());

    constexpr uint32_t kSmallSlotWords = 4096u;
    constexpr uint32_t kLargeSlotWords = (1u << 18) + 4096u;
    ExpectEachFrameResolvesItsOwnPageTable(*m_Device, instance, cacheTex, kSmallSlotWords);
    ExpectEachFrameResolvesItsOwnPageTable(*m_Device, instance, cacheTex, kLargeSlotWords);
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    m_Device->DestroyTexture(cacheTex);
}

// Coarse on screen -> split. The two root triangles' split-edge projects to a known
// pixel length; a split threshold BELOW it must make Classify enqueue both roots.
TEST_F(CBTScreenSpaceTest, SplitsWhenEdgeExceedsThreshold)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);

    // Root split edge is (corner0=(size,0), corner2=(0,size)) in world XZ.
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float expectedPx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    ASSERT_GT(expectedPx, 1.0f);

    // Threshold well below the projected edge -> too coarse -> split.
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       expectedPx * 0.5f, expectedPx * 0.25f);

    // Initial geometry is refreshed before Classify, so the first frame already sees both roots.
    const uint32_t draw = RunScreenSpace(*m_Device, instance, params, /*maxDepth=*/12u, 0u);

    EXPECT_EQ(instance.ReadWorkQueueCounter(kWQSplitCounter), 2)
        << "both roots should split when the projected edge exceeds the threshold";
    EXPECT_GT(draw, kRootIndexCount) << "the tree did not refine under the screen-space metric";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);
}

// Fine on screen -> hold. A split threshold ABOVE the projected root edge must leave
// the roots unsplit (and they cannot merge below the base), so the tree is inert.
TEST_F(CBTScreenSpaceTest, HoldsWhenEdgeBelowThreshold)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);

    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float expectedPx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);

    // Threshold well above the projected edge -> already fine enough -> no split.
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       expectedPx * 2.0f, expectedPx * 1.0f);

    RunScreenSpace(*m_Device, instance, params, 12u, 0u);
    const uint32_t draw = RunScreenSpace(*m_Device, instance, params, 12u, 1u);

    EXPECT_EQ(instance.ReadWorkQueueCounter(kWQSplitCounter), 0)
        << "roots should not split when the projected edge is under the threshold";
    EXPECT_EQ(draw, kRootIndexCount) << "the tree drifted off the roots with nothing to do";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);
}

// The hysteresis band gives work quiescence: a static camera + terrain must reach a
// stable density and then NOT churn (the #405 pattern). Then pulling the target error
// way up must merge the tree back toward the roots. Split, merge, and hysteresis in
// one deterministic sequence.
TEST_F(CBTScreenSpaceTest, ConvergesQuiescentThenMergesOnTargetChange)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);

    // Refine: split at 32 px, merge below 16 px (a 2x hysteresis band). Uniform
    // ortho projection refines one level per frame, so run until the count settles
    // (two identical frames) rather than assuming a fixed frame budget.
    CBTFrameParams refine = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       32.0f, 16.0f);

    uint32_t frame = 0;
    uint32_t converged = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        converged = RunScreenSpace(*m_Device, instance, refine, 12u, frame);
        EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u) << "frame " << frame;
        stable = (converged == prev) ? (stable + 1u) : 0u;
        prev = converged;
    }
    EXPECT_GT(converged, kRootIndexCount) << "screen-space refinement never grew past the roots";
    EXPECT_GE(stable, 2u) << "screen-space refinement never settled to a fixed density";

    // Quiescence: identical params -> the count must NOT oscillate (hysteresis holds).
    for (uint32_t i = 0; i < 3u; ++i, ++frame)
    {
        const uint32_t draw = RunScreenSpace(*m_Device, instance, refine, 12u, frame);
        EXPECT_EQ(draw, converged) << "static camera churned the tree at frame " << frame
                                   << " — hysteresis band failed";
        EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);
    }

    // Raise the target error far above every live edge -> the whole tree is too fine
    // -> it merges back toward the roots (one level per frame; run until it settles).
    CBTFrameParams coarse = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       1.0e6f, 1.0e6f);
    uint32_t merged = converged;
    for (uint32_t i = 0; i < 32u && merged != kRootIndexCount; ++i, ++frame)
    {
        merged = RunScreenSpace(*m_Device, instance, coarse, 12u, frame);
        EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u) << "merge frame " << frame;
    }
    EXPECT_EQ(merged, kRootIndexCount) << "too-fine tree did not merge back to the roots";
}

// C5 work-quiescence gate (plan §8 C5, the #405 pattern): once converged, a static
// camera with NO dirty region must produce zero split/merge/allocate work and an
// empty MODIFIED stream every frame. The reclassification path is gated on a
// non-empty dirty rect, so its absence guarantees quiescence — this asserts the
// counters directly (stronger than the draw-count-stable check above), which is the
// invariant an idle terrain must hold.
TEST_F(CBTScreenSpaceTest, NoDirtyRegionIsQuiescent)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       32.0f, 16.0f);
    // The right half of the terrain is off the frustum. The shipped keep ceiling holds it at its depth, so the
    // converged tree has no standing merge candidate at the frustum edge.
    params.DemandTuning[1] = kOffFrustumKeepOcc;

    // Converge (empty dirty rect throughout — the default CBTClassifyDesc rect).
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    uint32_t count = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        count = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (count == prev) ? (stable + 1u) : 0u;
        prev = count;
    }
    ASSERT_GE(stable, 2u) << "screen-space refinement never settled";
    ASSERT_GT(count, kRootIndexCount) << "refinement never grew past the roots";

    // Quiescence window: no edit (empty rect) + static camera => zero work, empty
    // MODIFIED stream, stable draw count. The MODIFIED stream is the C5 tell — the
    // reclassification path must contribute nothing when nothing was edited.
    for (uint32_t i = 0; i < 4u; ++i, ++frame)
    {
        const uint32_t draw = RunClassify(*m_Device, instance, params, converge, frame);
        EXPECT_EQ(draw, count) << "static camera churned the tree at frame " << frame;
        EXPECT_EQ(instance.ReadWorkQueueCounter(kWQSplitCounter), 0) << "frame " << frame;
        EXPECT_EQ(instance.ReadWorkQueueCounter(kWQAllocateCounter), 0) << "frame " << frame;
        EXPECT_EQ(instance.ReadWorkQueueCounter(kWQSimplifyClassCounter), 0) << "frame " << frame;
        EXPECT_EQ(instance.ReadDrawIndexCount(kDrawStreamModified), 0u)
            << "an idle terrain flagged bisectors MODIFIED at frame " << frame;
        EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u) << "frame " << frame;
    }
}

// C5 live-edit proof (plan §8 C5, task items 1 + 4): refine over a known heightmap,
// poke a sub-region (the E2 band-upload shape) + mark it dirty, run ONE update, and
// assert (a) the overlapping bisectors were flagged MODIFIED (reclassification) and
// (b) VertexEval re-sampled the region — corners inside the poked band carry the new
// height, corners outside keep the old one. Ortho top-down ignores height, so the
// screen-space density is unchanged by the edit: this isolates the region path from
// camera-driven refinement.
TEST_F(CBTScreenSpaceTest, RegionEditReclassifiesAndRefreshesHeights)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr uint32_t kN = 8u;
    constexpr float kBaseline = 0.2f;
    constexpr float kPoke = 0.8f;
    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 0.0f;
    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float kBaseY = kBaseline * kHeightScale + kOriginY; // 20
    const float kPokeY = kPoke * kHeightScale + kOriginY;     // 80

    TextureHandle height = MakeHeightTextureN(*m_Device, kN, kBaseline);
    ASSERT_TRUE(height.IsValid());
    for (uint32_t s = 0; s < kCBTFrameParamsRing; ++s)
        instance.SetHeightSource(s, height); // any frame index samples the real texture

    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    // Split well below the root edge -> a few levels of refinement -> plenty of live
    // corners spread across the UV square.
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, kHeightScale, kOriginY,
                                       kView, kView, edgePx * 0.2f, edgePx * 0.1f);

    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 24u && stable < 2u; ++i, ++frame)
    {
        const uint32_t c = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (c == prev) ? (stable + 1u) : 0u;
        prev = c;
    }
    ASSERT_GE(stable, 2u) << "flat-height refinement never settled";

    // Poke the upper band (rows [4,8) -> uv.v in [0.5,1)) to kPoke and reclassify that
    // UV rect. The texture handle is unchanged (in-place band copy), so the bound
    // descriptor still resolves — VertexEval samples the new texels this update.
    PokeHeightBand(*m_Device, height, kN, kN / 2u, kN, kPoke);
    CBTClassifyDesc dirty = converge;
    dirty.TexelCells.Mark(GameEngine::Mathematics::Rect::FromEdges(0.0f, 0.5f, 1.0f, 1.0f));
    RunClassify(*m_Device, instance, params, dirty, frame);
    ++frame;

    EXPECT_GT(instance.ReadDrawIndexCount(kDrawStreamModified), 0u)
        << "the edited region flagged no bisector MODIFIED — reclassification did not fire";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    // Read every live bisector's corners via the ALL index stream (authoritative live
    // list; slot reuse scatters live slots so a fixed prefix would miss some).
    const uint32_t liveCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
    ASSERT_GT(liveCount, 0u);
    const std::vector<uint32_t> indices =
        instance.DebugReadWords(CBTBinding::IndicesAll, liveCount);
    uint32_t maxSlot = 0;
    for (uint32_t s : indices)
        maxSlot = std::max(maxSlot, s);
    const std::vector<uint32_t> verts =
        instance.DebugReadWords(CBTBinding::CurrentVertex, (maxSlot + 1u) * kVertexWordsPerSlot);

    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    uint32_t pokedSeen = 0;
    uint32_t baseSeen = 0;
    for (uint32_t slot : indices)
    {
        const uint32_t base = slot * kVertexWordsPerSlot;
        if (base + 15u >= verts.size())
            continue;
        for (uint32_t k = 0; k < 3u; ++k)
        {
            const float uvY = asFloat(verts[base + 12u + k]); // meta.[xyz] = uv.y per corner
            const float cy = asFloat(verts[base + k * 4u + 1u]); // corner.y = sampled height
            if (uvY > 0.7f)
            {
                ++pokedSeen;
                EXPECT_NEAR(cy, kPokeY, 1e-2f) << "corner in the poked band kept the old height";
            }
            else if (uvY < 0.3f)
            {
                ++baseSeen;
                EXPECT_NEAR(cy, kBaseY, 1e-2f) << "corner outside the poke changed height";
            }
        }
    }
    EXPECT_GT(pokedSeen, 0u) << "no corners sampled inside the poked band";
    EXPECT_GT(baseSeen, 0u) << "no corners sampled outside the poked band";

    m_Device->DestroyTexture(height);
}

// Under the gated VertexEval only a published dirty rect refreshes changed heights: with no rect a height change stays
// invisible and nothing re-evaluates; with the rect, exactly the MODIFIED bisectors re-sample and their corners heal.
// The CPU side that publishes the rect is CBTRegionConsume's.
TEST_F(CBTScreenSpaceTest, GatedRegionEditRefreshesOnlyWithDirtyRect)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr uint32_t kN = 8u;
    constexpr float kBaseline = 0.2f;
    constexpr float kPoke = 0.8f;
    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 0.0f;
    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float kBaseY = kBaseline * kHeightScale + kOriginY; // 20
    const float kPokeY = kPoke * kHeightScale + kOriginY;     // 80

    TextureHandle height = MakeHeightTextureN(*m_Device, kN, kBaseline);
    ASSERT_TRUE(height.IsValid());
    for (uint32_t s = 0; s < kCBTFrameParamsRing; ++s)
        instance.SetHeightSource(s, height);

    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, kHeightScale, kOriginY,
                                       kView, kView, edgePx * 0.2f, edgePx * 0.1f);

    // Converge with a FULL-pool eval (GateVertexEval=0 — the post-init force pass), so
    // every corner holds the baseline height before we switch to the gated steady state.
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    converge.GateVertexEval = 0u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 24u && stable < 2u; ++i, ++frame)
    {
        const uint32_t c = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (c == prev) ? (stable + 1u) : 0u;
        prev = c;
    }
    ASSERT_GE(stable, 2u) << "flat-height refinement never settled";

    // Steady state: GATED. One quiescent gated frame re-evaluates ZERO vertices (nothing
    // MODIFIED) — the idle-zero-work law under the production gate (the quiescence oracle).
    CBTClassifyDesc gated = converge;
    gated.GateVertexEval = 1u;
    RunClassify(*m_Device, instance, params, gated, frame++);
    EXPECT_EQ(instance.ReadVertexEvalCount(), 0)
        << "a quiescent gated frame re-evaluated vertices — the gate is not holding";

    // ---- CONTROL: poke the upper band (rows [4,8) -> uv.v in [0.5,1)) but publish NO
    // dirty rect. With the gate on nothing is flagged MODIFIED, so the poked band's corners
    // stay FROZEN at the baseline — the streamed-tile staleness the fix must cure.
    PokeHeightBand(*m_Device, height, kN, kN / 2u, kN, kPoke);
    RunClassify(*m_Device, instance, params, gated, frame++); // empty dirty rect + gate on
    {
        const uint32_t modified = instance.ReadDrawIndexCount(kDrawStreamModified);
        const uint32_t allCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
        const std::vector<CornerYUv> corners = ReadLiveCorners(instance, allCount);
        const int32_t evalCount = instance.ReadVertexEvalCount();
        EXPECT_EQ(modified, 0u) << "no dirty rect must flag nothing MODIFIED";
        EXPECT_EQ(evalCount, 0) << "gated frame with no dirty rect re-evaluated vertices";
        uint32_t stalePoked = 0;
        for (const CornerYUv& c : corners)
            if (c.UvY > 0.7f)
            {
                ++stalePoked;
                EXPECT_NEAR(c.Y, kBaseY, 1e-2f) << "control: a poked corner healed without a dirty rect";
            }
        EXPECT_GT(stalePoked, 0u) << "no corners sampled inside the poked band";
    }

    // ---- FIX: publish the matching UV rect. The overlapping bisectors flag MODIFIED,
    // VertexEval re-samples EXACTLY them, and their corners heal to the poked height.
    CBTClassifyDesc dirty = gated;
    dirty.TexelCells.Mark(GameEngine::Mathematics::Rect::FromEdges(0.0f, 0.5f, 1.0f, 1.0f));
    RunClassify(*m_Device, instance, params, dirty, frame++);
    {
        const uint32_t modifiedBisectors = instance.ReadDrawIndexCount(kDrawStreamModified) / 3u;
        const uint32_t allCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
        const uint32_t validationErrors = instance.ReadValidationCounter(kValidationErrorCounter);
        const std::vector<CornerYUv> corners = ReadLiveCorners(instance, allCount);
        const int32_t evalCount = instance.ReadVertexEvalCount();
        EXPECT_GT(modifiedBisectors, 0u) << "the published rect flagged no bisector MODIFIED";
        EXPECT_EQ(static_cast<uint32_t>(evalCount), modifiedBisectors)
            << "VertexEval counter must equal the MODIFIED bisector count under the gate";
        EXPECT_EQ(validationErrors, 0u);
        uint32_t healed = 0, kept = 0;
        for (const CornerYUv& c : corners)
        {
            if (c.UvY > 0.7f)
            {
                ++healed;
                EXPECT_NEAR(c.Y, kPokeY, 1e-2f) << "poked corner not re-sampled under the gate";
            }
            else if (c.UvY < 0.3f)
            {
                ++kept;
                EXPECT_NEAR(c.Y, kBaseY, 1e-2f) << "an outside-rect corner changed height";
            }
        }
        EXPECT_GT(healed, 0u) << "no corners sampled inside the poked band";
        EXPECT_GT(kept, 0u) << "no corners sampled outside the poked band";
    }

    // ---- PAGES: a change of the height pages alone (a page assign, a fade step) changes what VertexEval samples
    // under its cells, so Classify takes the page cells with the texel cells. Poking the band back to the baseline is
    // the observable of that change; only the page cells announce it.
    PokeHeightBand(*m_Device, height, kN, kN / 2u, kN, kBaseline);
    CBTClassifyDesc pages = gated;
    pages.PageCells.Mark(GameEngine::Mathematics::Rect::FromEdges(0.0f, 0.5f, 1.0f, 1.0f));
    RunClassify(*m_Device, instance, params, pages, frame++);
    {
        EXPECT_GT(instance.ReadDrawIndexCount(kDrawStreamModified), 0u) << "the page cells flagged no bisector MODIFIED";
        uint32_t resampled = 0;
        for (const CornerYUv& c : ReadLiveCorners(instance, instance.ReadDrawIndexCount(kDrawStreamAll) / 3u))
            if (c.UvY > 0.7f)
            {
                ++resampled;
                EXPECT_NEAR(c.Y, kBaseY, 1e-2f) << "a corner under the page cells was not re-sampled";
            }
        EXPECT_GT(resampled, 0u) << "no corners sampled inside the page cells";
    }

    m_Device->DestroyTexture(height);
}

// Two changed bands far apart (rows 0 and 7 of 8) whose bounds hold the whole terrain. Under the cells the gated
// VertexEval re-evaluates fewer bisectors than the bounds hold, at least every one whose UV box touches a band, and
// the corners it leaves equal, bit for bit, those of a full re-evaluation: the cells lose no changed corner.
TEST_F(CBTScreenSpaceTest, GatedCellsReevaluateOnlyTheChangedBandsAndMatchAFullReevaluation)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr uint32_t kN = 8u;
    constexpr float kHeightScale = 100.0f;
    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    TextureHandle height = MakeHeightTextureN(*m_Device, kN, 0.2f);
    ASSERT_TRUE(height.IsValid());
    for (uint32_t s = 0; s < kCBTFrameParamsRing; ++s)
        instance.SetHeightSource(s, height);

    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, kHeightScale, 0.0f, kView, kView,
                                       edgePx * 0.2f, edgePx * 0.1f);
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 24u && stable < 2u; ++i, ++frame)
    {
        const uint32_t c = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (c == prev) ? (stable + 1u) : 0u;
        prev = c;
    }
    ASSERT_GE(stable, 2u) << "flat-height refinement never settled";

    // The bands' texels, padded one texel for the bilinear tap (TerrainRenderFeature::MarkHeightChangeTexels).
    PokeHeightBand(*m_Device, height, kN, 0u, 1u, 0.6f);
    PokeHeightBand(*m_Device, height, kN, kN - 1u, kN, 0.9f);
    CBTClassifyDesc gated = converge;
    gated.GateVertexEval = 1u;
    gated.TexelCells.Mark(GameEngine::Mathematics::Rect::FromEdges(0.0f, 0.0f, 1.0f, 2.0f / static_cast<float>(kN)));
    gated.TexelCells.Mark(
        GameEngine::Mathematics::Rect::FromEdges(0.0f, (static_cast<float>(kN) - 2.0f) / static_cast<float>(kN), 1.0f, 1.0f));
    RunClassify(*m_Device, instance, params, gated, frame++);
    const uint32_t evaluated = static_cast<uint32_t>(instance.ReadVertexEvalCount());
    const uint32_t liveCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
    ASSERT_GT(liveCount, 0u);
    const std::vector<uint32_t> indices = instance.DebugReadWords(CBTBinding::IndicesAll, liveCount);
    uint32_t maxSlot = 0;
    for (uint32_t slot : indices)
        maxSlot = std::max(maxSlot, slot);
    const std::vector<uint32_t> underCells =
        instance.DebugReadWords(CBTBinding::CurrentVertex, (maxSlot + 1u) * kVertexWordsPerSlot);

    // The bisectors whose UV box touches a band (the rects themselves, no cell rounding).
    uint32_t touching = 0;
    for (uint32_t slot : indices)
    {
        const uint32_t base = slot * kVertexWordsPerSlot;
        float minV = 1.0f, maxV = 0.0f;
        for (uint32_t k = 0; k < 3u; ++k)
        {
            minV = std::min(minV, std::bit_cast<float>(underCells[base + 12u + k]));
            maxV = std::max(maxV, std::bit_cast<float>(underCells[base + 12u + k]));
        }
        touching += (minV <= 2.0f / static_cast<float>(kN) || maxV >= (static_cast<float>(kN) - 2.0f) / kN) ? 1u : 0u;
    }
    EXPECT_GE(evaluated, touching) << "the cells skipped a bisector over a changed band";
    EXPECT_LT(evaluated, liveCount) << "the cells re-evaluated everything their bounds hold";

    // The oracle: a full re-evaluation of the same tree leaves every corner as the gated update did.
    CBTClassifyDesc full = converge;
    full.GateVertexEval = 0u;
    RunClassify(*m_Device, instance, params, full, frame++);
    ASSERT_EQ(instance.ReadDrawIndexCount(kDrawStreamAll) / 3u, liveCount) << "the tree changed between the updates";
    const std::vector<uint32_t> fullEval =
        instance.DebugReadWords(CBTBinding::CurrentVertex, (maxSlot + 1u) * kVertexWordsPerSlot);
    uint32_t differing = 0;
    for (uint32_t slot : indices)
        for (uint32_t w = 0; w < 16u; ++w) // three corners and the uv.y meta
            differing += underCells[slot * kVertexWordsPerSlot + w] != fullEval[slot * kVertexWordsPerSlot + w] ? 1u : 0u;
    EXPECT_EQ(differing, 0u) << "a corner the cells left stale differs from the full re-evaluation";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    m_Device->DestroyTexture(height);
}

// One texel changes beside the apex of a large bisector, halfway along its box's long side, and only that texel is
// marked. A cell level finer than the box needs reads the box's end cells only: the gated update must re-evaluate the
// bisector anyway, and every corner must equal a full re-evaluation.
TEST_F(CBTScreenSpaceTest, GatedCellsReevaluateABisectorWhoseChangeLiesHalfwayAlongItsBox)
{
    // Two instances converge alike. The oracle re-evaluates in full on the update where `instance` takes the cells, so
    // both trees split and merge on the same old corners: the new heights refine the tree one update later.
    CBTInstance instance;
    CBTInstance oracle;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());
    ASSERT_TRUE(oracle.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(oracle.InitializeRoots());

    constexpr uint32_t kN = kHeightChangeCellSide; // a texel a cell
    constexpr float kHeightScale = 100.0f;
    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    TextureHandle height = MakeHeightTextureN(*m_Device, kN, 0.2f);
    ASSERT_TRUE(height.IsValid());
    for (uint32_t s = 0; s < kCBTFrameParamsRing; ++s)
    {
        instance.SetHeightSource(s, height);
        oracle.SetHeightSource(s, height);
    }

    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, kHeightScale, 0.0f, kView, kView,
                                       edgePx * 0.2f, edgePx * 0.1f);
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 24u && stable < 2u; ++i, ++frame)
    {
        const uint32_t c = RunClassify(*m_Device, instance, params, converge, frame);
        ASSERT_EQ(RunClassify(*m_Device, oracle, params, converge, frame), c) << "the oracle's tree differs";
        stable = (c == prev) ? (stable + 1u) : 0u;
        prev = c;
    }
    ASSERT_GE(stable, 2u) << "flat-height refinement never settled";

    // A bisector away from the grid's edges whose box is twice as long as wide and 4 cells long or more. Its apex, the
    // corner halfway along the long side, lies on the border between the box's two halves on that axis.
    const uint32_t liveCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
    ASSERT_GT(liveCount, 0u);
    const std::vector<uint32_t> indices = instance.DebugReadWords(CBTBinding::IndicesAll, liveCount);
    uint32_t maxSlot = 0;
    for (uint32_t slot : indices)
        maxSlot = std::max(maxSlot, slot);
    const uint32_t vertexWords = (maxSlot + 1u) * kVertexWordsPerSlot;
    const std::vector<uint32_t> converged = instance.DebugReadWords(CBTBinding::CurrentVertex, vertexWords);
    uint32_t apexHeightWord = 0;
    uint32_t texelX = 0;
    uint32_t texelY = 0;
    for (uint32_t slot : indices)
    {
        const uint32_t base = slot * kVertexWordsPerSlot;
        std::array<GameEngine::Mathematics::Vector2, 3> uv;
        for (uint32_t k = 0; k < 3u; ++k)
            uv[k] = GameEngine::Mathematics::Vector2(std::bit_cast<float>(converged[base + k * 4u + 3u]),
                                                     std::bit_cast<float>(converged[base + 12u + k]));
        GameEngine::Mathematics::Vector2 low;
        GameEngine::Mathematics::Vector2 high;
        for (uint32_t axis = 0; axis < 2u; ++axis)
        {
            low[axis] = std::min({uv[0][axis], uv[1][axis], uv[2][axis]});
            high[axis] = std::max({uv[0][axis], uv[1][axis], uv[2][axis]});
        }
        const uint32_t longAxis = high.x - low.x > high.y - low.y ? 0u : 1u;
        const uint32_t shortAxis = 1u - longAxis;
        const float length = high[longAxis] - low[longAxis];
        if (length != 2.0f * (high[shortAxis] - low[shortAxis]) || length * static_cast<float>(kN) < 4.0f ||
            low.x <= 0.0f || low.y <= 0.0f || high.x >= 1.0f || high.y >= 1.0f)
            continue;
        for (uint32_t k = 0; k < 3u; ++k)
        {
            if (uv[k][longAxis] != 0.5f * (low[longAxis] + high[longAxis]))
                continue;
            // The texel past the apex on the long axis and inside the box on the short axis.
            const uint32_t onLongAxis = static_cast<uint32_t>(uv[k][longAxis] * static_cast<float>(kN));
            const uint32_t onShortAxis = static_cast<uint32_t>(uv[k][shortAxis] * static_cast<float>(kN)) -
                                         (uv[k][shortAxis] == high[shortAxis] ? 1u : 0u);
            texelX = longAxis == 0u ? onLongAxis : onShortAxis;
            texelY = longAxis == 0u ? onShortAxis : onLongAxis;
            apexHeightWord = base + k * 4u + 1u;
        }
        if (apexHeightWord != 0u)
            break;
    }
    ASSERT_NE(apexHeightWord, 0u) << "no live bisector box is 4 cells long or more and twice as long as wide";

    // A small change: a large one splits the bisectors around the apex in the same update (64 to 78 leaves).
    PokeHeightRect(*m_Device, height, texelX, texelY, texelX + 1u, texelY + 1u, 0.201f);
    CBTClassifyDesc gated = converge;
    gated.GateVertexEval = 1u;
    gated.TexelCells.Mark(GameEngine::Mathematics::Rect::FromEdges(
        static_cast<float>(texelX) / static_cast<float>(kN), static_cast<float>(texelY) / static_cast<float>(kN),
        static_cast<float>(texelX + 1u) / static_cast<float>(kN),
        static_cast<float>(texelY + 1u) / static_cast<float>(kN)));
    CBTClassifyDesc full = converge;
    full.GateVertexEval = 0u;
    RunClassify(*m_Device, instance, params, gated, frame);
    RunClassify(*m_Device, oracle, params, full, frame);
    ASSERT_EQ(instance.ReadDrawIndexCount(kDrawStreamAll) / 3u, liveCount) << "the gated update changed the tree";
    std::vector<uint32_t> oracleSlots = oracle.DebugReadWords(CBTBinding::IndicesAll, liveCount);
    std::vector<uint32_t> slots = indices;
    std::sort(oracleSlots.begin(), oracleSlots.end());
    std::sort(slots.begin(), slots.end());
    ASSERT_EQ(oracleSlots, slots) << "the oracle's tree differs";
    const std::vector<uint32_t> underCells = instance.DebugReadWords(CBTBinding::CurrentVertex, vertexWords);
    const std::vector<uint32_t> fullEval = oracle.DebugReadWords(CBTBinding::CurrentVertex, vertexWords);
    ASSERT_NE(fullEval[apexHeightWord], converged[apexHeightWord]) << "the changed texel does not reach the apex";
    EXPECT_EQ(underCells[apexHeightWord], fullEval[apexHeightWord]) << "the bisector over the change kept its old apex";
    uint32_t differing = 0;
    for (uint32_t slot : indices)
        for (uint32_t w = 0; w < 16u; ++w) // three corners and the uv.y meta
            differing += underCells[slot * kVertexWordsPerSlot + w] != fullEval[slot * kVertexWordsPerSlot + w] ? 1u : 0u;
    EXPECT_EQ(differing, 0u) << "a corner the cells left stale differs from the full re-evaluation";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    m_Device->DestroyTexture(height);
}

// DISCRIMINATOR (PR #506 R3, device-side): an EDIT into a NON-resident (fallback) tile changes the
// COARSE FIELD (binding 19) content — the modifier bake writes every loaded tile's heightfield and
// the coarse rebuild folds it in. Under the production GateVertexEval that change is INVISIBLE to
// already-cached fallback bisector corners until a dirty rect re-flags them — so if extraction
// rebuilds the coarse field but does not publish the edited region's rect, the fallback bisectors
// keep pre-edit heights while the resident side drops: the seam at the residency boundary inside the
// edit footprint. This locks the binding-19 variant of the gated re-eval the R3 publish drives
// (whole tile non-resident, NoSlot row held constant so the resolve stays on the coarse field):
//   * CONTROL: poke the coarse texture with NO dirty rect -> corners stay FROZEN at pre-edit, EVAL 0.
//   * FIX: poke + publish the matching UV rect -> the overlapping bisectors re-sample the edited
//     coarse EXACTLY, corners outside the rect keep the pre-edit height.
TEST_F(CBTScreenSpaceTest, AtlasCoarseFieldEditRefreshesOnlyWithDirtyRect)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr uint32_t kCoarseDim = 8u;
    constexpr uint32_t kTileRes = 9u;
    constexpr uint32_t kAtlasDim = kTileRes + 2u; // dummy resident geometry (NoSlot -> never sampled)
    constexpr float kBaseline = 0.3f;
    constexpr float kPoke = 0.8f;
    constexpr float kHeightScale = 100.0f;
    constexpr float kOriginY = 0.0f;
    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float kBaseY = kBaseline * kHeightScale + kOriginY; // 30
    const float kPokeY = kPoke * kHeightScale + kOriginY;     // 80

    TextureHandle coarseTex = MakeHeightTextureN(*m_Device, kCoarseDim, kBaseline);
    ASSERT_TRUE(coarseTex.IsValid());
    const std::vector<uint8_t> noSlotRow = MakeRow(/*slot*/ 0xFFFFFFFFu, /*gen*/ 0u); // whole tile fallback
    for (uint32_t s = 0; s < kCBTFrameParamsRing; ++s)
    {
        instance.SetCoarseSource(s, coarseTex);
        instance.UploadAtlasRows(s, noSlotRow.data(), 1u);
    }

    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, kHeightScale, kOriginY,
                                       kView, kView, edgePx * 0.2f, edgePx * 0.1f);
    SetAtlasParams(params, kAtlasDim, kAtlasDim, /*slotsPerRow*/ 1u, kTileRes, 1u, 1u, kCoarseDim);

    // Converge (full eval) so every corner holds the coarse baseline.
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    converge.GateVertexEval = 0u;
    uint32_t frame = 0, prev = 0xFFFFFFFFu, stable = 0;
    for (uint32_t i = 0; i < 24u && stable < 2u; ++i, ++frame)
    {
        const uint32_t c = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (c == prev) ? (stable + 1u) : 0u;
        prev = c;
    }
    ASSERT_GE(stable, 2u) << "coarse-fallback refinement never settled";

    CBTClassifyDesc gated = converge;
    gated.GateVertexEval = 1u;
    RunClassify(*m_Device, instance, params, gated, frame++);
    {
        const uint32_t allCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u; // draw counts first
        const std::vector<CornerYUv> corners = ReadLiveCorners(instance, allCount);
        ASSERT_FALSE(corners.empty());
        ASSERT_NEAR(corners.front().Y, kBaseY, 1e-2f) << "converged fallback corners did not hold the coarse baseline";
        EXPECT_EQ(instance.ReadVertexEvalCount(), 0) << "gated quiescent frame re-evaluated vertices"; // WQ last
    }

    // EDIT: poke the coarse field's upper band (the modifier bake -> coarse rebuild lands here).
    PokeHeightBand(*m_Device, coarseTex, kCoarseDim, kCoarseDim / 2u, kCoarseDim, kPoke);

    // CONTROL: gate on + NO dirty rect -> the coarse change is invisible; the poked band's corners
    // stay FROZEN at the baseline (the seam the fix cures).
    RunClassify(*m_Device, instance, params, gated, frame++);
    {
        const uint32_t allCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
        const std::vector<CornerYUv> corners = ReadLiveCorners(instance, allCount);
        const int32_t evalCount = instance.ReadVertexEvalCount();
        EXPECT_EQ(evalCount, 0) << "gated frame with no dirty rect re-evaluated vertices";
        uint32_t stale = 0;
        for (const CornerYUv& c : corners)
            if (c.UvY > 0.7f)
            {
                ++stale;
                EXPECT_NEAR(c.Y, kBaseY, 1e-2f) << "a coarse-edited corner healed without a dirty rect";
            }
        EXPECT_GT(stale, 0u) << "no corners sampled in the poked band";
    }

    // FIX: publish the edited region's UV rect (upper band). The overlapping bisectors re-sample the
    // edited coarse; corners outside the rect keep the baseline.
    CBTClassifyDesc dirty = gated;
    dirty.TexelCells.Mark(GameEngine::Mathematics::Rect::FromEdges(0.0f, 0.5f, 1.0f, 1.0f));
    RunClassify(*m_Device, instance, params, dirty, frame++);
    {
        const uint32_t modifiedBisectors = instance.ReadDrawIndexCount(kDrawStreamModified) / 3u;
        const uint32_t allCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
        const std::vector<CornerYUv> corners = ReadLiveCorners(instance, allCount);
        const int32_t evalCount = instance.ReadVertexEvalCount();
        EXPECT_GT(modifiedBisectors, 0u) << "the published rect flagged no bisector MODIFIED";
        EXPECT_EQ(static_cast<uint32_t>(evalCount), modifiedBisectors)
            << "VertexEval must re-sample exactly the MODIFIED bisectors under the gate";
        uint32_t healed = 0, kept = 0;
        for (const CornerYUv& c : corners)
        {
            if (c.UvY > 0.7f)
            {
                ++healed;
                EXPECT_NEAR(c.Y, kPokeY, 1e-2f) << "coarse-edited corner not re-sampled under the gate";
            }
            else if (c.UvY < 0.3f)
            {
                ++kept;
                EXPECT_NEAR(c.Y, kBaseY, 1e-2f) << "an outside-rect corner changed height";
            }
        }
        EXPECT_GT(healed, 0u) << "no corners sampled inside the published band";
        EXPECT_GT(kept, 0u) << "no corners sampled outside the published band";
    }

    m_Device->DestroyTexture(coarseTex);
}

// A SUSTAINED edit must not oscillate. Marking a
// CONVERGED region dirty every frame flags it MODIFIED but must NOT churn its
// density — the merge threshold stays at the lower hysteresis bound (screen.w) for
// dirty bisectors, so converged bisectors in the dead-band [screen.w, screen.z]
// neither split nor merge. The pre-fix code raised the dirty merge threshold to
// screen.z, so every converged bisector merged, then re-split next frame: the draw
// count oscillated period-2 and the split/merge counters never reached zero. Hold the
// same full-terrain dirty rect for several frames and assert the density is frozen and
// per-frame work is zero (the MODIFIED stream stays populated — the rect is flagged).
TEST_F(CBTScreenSpaceTest, SustainedDirtyRegionDoesNotOscillate)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    // The area metric splits above 40^2/4 = 400 px^2 and merges a parent below 2 x 20^2/4 = 200 px^2. The finest
    // bisectors land at 256 px^2 with parents at 512 px^2, inside the dead band, so the density stays frozen.
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       40.0f, 20.0f);
    // The shipped keep ceiling holds the off-frustum right half at its depth (no standing merge at the edge).
    params.DemandTuning[1] = kOffFrustumKeepOcc;

    // Converge under the plain screen-space metric (empty dirty rect). The depth cap
    // is deliberately generous (16) so convergence is METRIC-limited, not cap-pinned.
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 16u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    uint32_t converged = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        converged = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (converged == prev) ? (stable + 1u) : 0u;
        prev = converged;
    }
    ASSERT_GE(stable, 2u) << "screen-space refinement never settled";
    ASSERT_GT(converged, kRootIndexCount) << "refinement never grew past the roots";

    // Hold the WHOLE terrain dirty every frame. Density must stay frozen and per-frame
    // split/merge/allocate work must be zero (no period-2 churn); the region is still
    // binned MODIFIED. An oscillation shows up as a draw-count toggle + nonzero counters.
    CBTClassifyDesc dirty = converge;
    dirty.TexelCells.Mark(GameEngine::Mathematics::Rect::FromEdges(0.0f, 0.0f, 1.0f, 1.0f));
    for (uint32_t i = 0; i < 6u; ++i, ++frame)
    {
        const uint32_t draw = RunClassify(*m_Device, instance, params, dirty, frame);
        EXPECT_EQ(draw, converged)
            << "sustained dirty region oscillated the density at frame " << frame;
        EXPECT_EQ(instance.ReadWorkQueueCounter(kWQSplitCounter), 0) << "frame " << frame;
        EXPECT_EQ(instance.ReadWorkQueueCounter(kWQSimplifyClassCounter), 0) << "frame " << frame;
        EXPECT_EQ(instance.ReadWorkQueueCounter(kWQAllocateCounter), 0) << "frame " << frame;
        EXPECT_GT(instance.ReadDrawIndexCount(kDrawStreamModified), 0u)
            << "the held dirty rect flagged no bisector MODIFIED at frame " << frame;
        EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u) << "frame " << frame;
    }
}

// Draw-input oracle: the
// camera forward draw issues DrawIndexedIndirectCount over the VISIBLE record at byte
// offset 20, with the identity index buffer and a one-element count buffer. That is only
// safe if the VISIBLE record is a well-formed VkDrawIndexedIndirectCommand every frame —
// indexCount a multiple of 3 and <= 3*POOL (identity IB length), instanceCount == 1,
// firstIndex/vertexOffset/firstInstance == 0 — INCLUDING frames where the frustum binned
// zero (an uninitialized/garbage record at offset 20 would make the draw walk billions of
// vertices -> TDR). This proves the compute side of the draw contract holds across camera
// motion and a fully-off-screen (zero-visible) camera, and that every IndicesVisible entry
// the draw would index is a LIVE bisector slot (< POOL, HeapID != 0) so gVertex[slot] is
// always an in-bounds live read. It cannot reproduce a descriptor-buffer consumption fault
// (needs the full RenderServices draw path), but it isolates whether the fault is in the
// records the draw reads (this) or downstream in binding/consumption.
TEST_F(CBTScreenSpaceTest, VisibleRecordDrawInputWellFormed)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);

    // Every VkDrawIndexedIndirectCommand field of a record must be within the draw
    // contract (the offset-20 draw + identity IB depend on exactly this).
    auto assertRecordWellFormed = [&](uint32_t stream, const char* name) -> uint32_t {
        const uint32_t indexCount = instance.ReadDrawIndexCount(stream);
        EXPECT_EQ(indexCount % 3u, 0u) << name << ": indexCount not a multiple of 3";
        EXPECT_LE(indexCount, 3u * kDefaultBisectorPoolSize) << name << ": indexCount > 3*POOL (identity IB overrun)";
        EXPECT_EQ(instance.ReadDrawRecordField(stream, kDrawInstanceCountField), 1u) << name << ": instanceCount != 1";
        EXPECT_EQ(instance.ReadDrawRecordField(stream, 2u), 0u) << name << ": firstIndex != 0";
        EXPECT_EQ(instance.ReadDrawRecordField(stream, 3u), 0u) << name << ": vertexOffset != 0";
        EXPECT_EQ(instance.ReadDrawRecordField(stream, 4u), 0u) << name << ": firstInstance != 0";
        return indexCount;
    };

    // Phase 1: terrain in view, refine to convergence.
    CBTFrameParams inView = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       edgePx * 0.15f, edgePx * 0.075f);
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        const uint32_t c = RunClassify(*m_Device, instance, inView, converge, frame);
        stable = (c == prev) ? (stable + 1u) : 0u;
        prev = c;
    }
    ASSERT_GE(stable, 2u) << "refinement never settled";

    const uint32_t allIndex = assertRecordWellFormed(kDrawStreamAll, "ALL");
    const uint32_t visIndex = assertRecordWellFormed(kDrawStreamVisible, "VISIBLE");
    EXPECT_GT(visIndex, 0u) << "in-view camera produced an empty visible stream";
    EXPECT_LE(visIndex, allIndex) << "visible triangles exceed the live tree";

    // Every visible index is a live slot (in-bounds, HeapID != 0) — so the draw's
    // gVertex[IndicesVisible[triangle]] fetch is always an in-bounds live read.
    const uint32_t visCount = visIndex / 3u;
    const std::vector<uint32_t> visIdx =
        instance.DebugReadWords(CBTBinding::IndicesVisible, visCount);
    uint32_t maxSlot = 0;
    for (uint32_t s : visIdx)
        maxSlot = std::max(maxSlot, s);
    const std::vector<uint32_t> heap =
        instance.DebugReadWords(CBTBinding::HeapID, (maxSlot + 1u) * 2u);
    for (uint32_t s : visIdx)
    {
        ASSERT_LT(s, kDefaultBisectorPoolSize) << "visible index out of pool bounds";
        uint64_t h = 0;
        std::memcpy(&h, &heap[s * 2u], sizeof(uint64_t));
        EXPECT_NE(h, 0ull) << "visible stream references a free slot " << s;
    }

    // Phase 2: shift the terrain fully out of the frustum (worldX in [10*size,11*size]
    // -> NDC x in [20,22], right of the frustum). The off-frustum field merges one level per
    // frame and a merged facet draws as modified, so the tree runs until it rests (ALL > 0, the
    // roots at least); then every bisector is culled -> the VISIBLE record must degrade to a
    // safe no-op, not garbage.
    CBTFrameParams offScreen = MakeParams(ortho, kSize, kSize, 10.0f * kSize, 10.0f * kSize, 0.0f,
                                          0.0f, kView, kView, edgePx * 0.15f, edgePx * 0.075f);
    prev = 0xFFFFFFFFu;
    stable = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        const uint32_t c = RunClassify(*m_Device, instance, offScreen, converge, frame);
        const bool merging = instance.ReadWorkQueueCounter(kWQSimplifyClassCounter) != 0;
        stable = (c == prev && !merging) ? (stable + 1u) : 0u;
        prev = c;
    }
    ASSERT_GE(stable, 2u) << "the off-screen tree never came to rest";

    EXPECT_EQ(instance.ReadDrawIndexCount(kDrawStreamVisible), 0u)
        << "fully off-screen terrain did not cull to an empty visible stream";
    assertRecordWellFormed(kDrawStreamVisible, "VISIBLE(zero)"); // instanceCount 1, offsets 0 at count 0
    EXPECT_GT(instance.ReadDrawIndexCount(kDrawStreamAll), 0u)
        << "ALL stream lost the live tree when the camera looked away (shadows would break)";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);
}

// C6 frustum-cull oracle (plan §8 C6): Classify bins the camera-visible bisectors into
// the VISIBLE draw stream (the forward camera draw rides it; shadows ride ALL). A camera
// whose frustum excludes half the terrain must produce visibleCount < allCount AND every
// triangle in the visible stream must intersect the frustum. The OLD behavior (flags =
// CBT_FLAG_VISIBLE unconditionally, visible == all) fails BOTH assertions — a signal the
// pre-C6 renderer could not produce.
//
// The ortho-top-down maps worldX in [0, size] to NDC x in [0, 2]; NDC's valid x is
// [-1, 1], so worldX in (size/2, size] is right-of-frustum. With the terrain at origin 0
// exactly half the domain is culled — deterministic, no perspective needed.
TEST_F(CBTScreenSpaceTest, FrustumCullingBinsVisibleSubset)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize; // worldX in [0,size] -> NDC [0,2]; right half culled
    float ortho[16];
    MakeOrthoTopDown(a, ortho);

    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    // Refine several levels so the terrain spreads across the whole UV square and both
    // frustum halves carry many bisectors.
    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       edgePx * 0.15f, edgePx * 0.075f);
    // The shipped keep ceiling holds the culled half at its depth, so the converged tree is quiescent.
    params.DemandTuning[1] = kOffFrustumKeepOcc;

    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    uint32_t allIdx = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        allIdx = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (allIdx == prev) ? (stable + 1u) : 0u;
        prev = allIdx;
    }
    ASSERT_GE(stable, 2u) << "screen-space refinement never settled";
    // Two extra quiescent frames so the final VISIBLE flags reflect the frustum test on
    // converged corners (no in-flight split/merge overwriting flags to VIS_MOD).
    for (uint32_t i = 0; i < 2u; ++i, ++frame)
        allIdx = RunClassify(*m_Device, instance, params, converge, frame);

    const uint32_t allCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
    const uint32_t visCount = instance.ReadDrawIndexCount(kDrawStreamVisible) / 3u;
    const uint32_t validationErrors = instance.ReadValidationCounter(kValidationErrorCounter);

    // Quiescence guarantees the final VISIBLE flags are the frustum test on converged
    // corners (no split/merge force-flagged VIS_MOD this frame). Reuses the shared
    // readback, so it runs after the draw/validation reads above.
    ASSERT_EQ(instance.ReadWorkQueueCounter(kWQSplitCounter), 0) << "not quiescent — split churn";
    ASSERT_EQ(instance.ReadWorkQueueCounter(kWQSimplifyClassCounter), 0)
        << "not quiescent — merge churn";

    ASSERT_GT(allCount, kRootHalfedgeCount) << "refinement never grew past the roots";
    EXPECT_GT(visCount, 0u) << "the whole terrain was culled — visible stream is empty";
    EXPECT_LT(visCount, allCount)
        << "visibleCount == allCount — Classify did not frustum-cull (pre-C6 behavior)";

    // Pull the ALL + VISIBLE index streams and every live bisector's corners.
    const std::vector<uint32_t> allIndices =
        instance.DebugReadWords(CBTBinding::IndicesAll, allCount);
    const std::vector<uint32_t> visIndices =
        instance.DebugReadWords(CBTBinding::IndicesVisible, visCount);
    uint32_t maxSlot = 0;
    for (uint32_t s : allIndices)
        maxSlot = std::max(maxSlot, s);
    const std::vector<uint32_t> verts =
        instance.DebugReadWords(CBTBinding::CurrentVertex, (maxSlot + 1u) * kVertexWordsPerSlot);

    auto asFloat = [](uint32_t bits) { float f; std::memcpy(&f, &bits, sizeof(f)); return f; };
    auto corner = [&](uint32_t slot, uint32_t k) {
        const uint32_t base = slot * kVertexWordsPerSlot + k * 4u;
        return GameEngine::Mathematics::Vector3(asFloat(verts[base + 0u]), asFloat(verts[base + 1u]),
                                                asFloat(verts[base + 2u]));
    };

    std::set<uint32_t> visibleSet(visIndices.begin(), visIndices.end());

    // Every VISIBLE triangle must intersect the frustum (the core oracle — the pre-C6
    // unconditional-VISIBLE binning would put culled triangles here and fail this).
    for (uint32_t slot : visIndices)
    {
        ASSERT_LE((slot + 1u) * kVertexWordsPerSlot, verts.size());
        EXPECT_TRUE(TriangleInFrustum(ortho, corner(slot, 0), corner(slot, 1), corner(slot, 2)))
            << "a fully-outside triangle (slot " << slot << ") leaked into the visible stream";
    }

    // The camera really excludes geometry: some ALL bisector is fully outside AND absent
    // from the visible stream.
    uint32_t culledSeen = 0;
    for (uint32_t slot : allIndices)
    {
        if ((slot + 1u) * kVertexWordsPerSlot > verts.size())
            continue;
        if (!TriangleInFrustum(ortho, corner(slot, 0), corner(slot, 1), corner(slot, 2)))
        {
            ++culledSeen;
            EXPECT_EQ(visibleSet.count(slot), 0u)
                << "a frustum-culled triangle (slot " << slot << ") was still marked visible";
        }
    }
    EXPECT_GT(culledSeen, 0u) << "no ALL triangle was outside the frustum — test exercised nothing";
    EXPECT_EQ(validationErrors, 0u);
}

// Each cull view draws the leaves it sees: one Classify culls the tree for the claiming view (VISIBLE) and
// for each extra view of the table, each into its own stream. The two views see opposite quadrants; every
// leaf in a view's frustum is in that view's stream, and each stream holds only leaves of its own frustum.
TEST_F(CBTScreenSpaceTest, EachCullViewDrawsTheLeavesOfItsFrustum)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());
    ASSERT_TRUE(instance.GetResources().ProvisionCullViewStreams(2u));

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize; // world [0, size] -> NDC [0, 2]: the claiming view sees x, z < size / 2
    GameEngine::Mathematics::Matrix4x4 claimingViewProj;
    MakeOrthoTopDown(a, claimingViewProj.Data());
    // The second view: NDC = a * world - 2, so it sees x, z > size / 2.
    GameEngine::Mathematics::Matrix4x4 secondViewProj = claimingViewProj;
    secondViewProj[3][0] = -2.0f;
    secondViewProj[3][1] = -2.0f;

    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);
    CBTFrameParams params = MakeParams(claimingViewProj.Data(), kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView,
                                       kView, edgePx * 0.15f, edgePx * 0.075f);
    params.DemandTuning[1] = kOffFrustumKeepOcc;
    params.CullViewProjRel[0] = secondViewProj;
    params.CullViewInfo[0] = 1u;

    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        const uint32_t allIdx = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (allIdx == prev) ? (stable + 1u) : 0u;
        prev = allIdx;
    }
    ASSERT_GE(stable, 2u) << "screen-space refinement never settled";
    // Two quiescent frames, so the flags are the frustum tests on converged corners.
    for (uint32_t i = 0; i < 2u; ++i, ++frame)
        RunClassify(*m_Device, instance, params, converge, frame);
    ASSERT_EQ(instance.ReadWorkQueueCounter(kWQSplitCounter), 0) << "not quiescent — split churn";
    ASSERT_EQ(instance.ReadWorkQueueCounter(kWQSimplifyClassCounter), 0) << "not quiescent — merge churn";

    const CBTTreeSnapshot snapshot = ReadTreeSnapshot(instance, true);
    ASSERT_GT(snapshot.AllCount, kRootHalfedgeCount) << "refinement never grew past the roots";
    const uint32_t secondCount = snapshot.CullViewCounts[0];
    EXPECT_GT(snapshot.VisibleCount, 0u);
    EXPECT_GT(secondCount, 0u) << "the second view's stream is empty: it would draw no ground";
    EXPECT_LT(secondCount, snapshot.AllCount) << "the second view's stream is not culled";

    const GameEngine::Mathematics::Vector3Int origin{};
    EXPECT_EQ(CountFrustumLeavesMissingFromStream(snapshot, snapshot.IndicesVisible, claimingViewProj, origin), 0u)
        << "a leaf in the claiming view's frustum is missing from the VISIBLE stream";
    EXPECT_EQ(CountFrustumLeavesMissingFromStream(snapshot, snapshot.IndicesCullViews[0], params.CullViewProjRel[0],
                                                  origin),
              0u)
        << "a leaf in the second view's frustum is missing from the stream that view draws";

    // Each stream holds only leaves of its own frustum.
    const auto corner = [&snapshot](uint32_t slot, uint32_t k) {
        const float* c = k == 0u ? snapshot.Vertices[slot].Corner0
                                 : k == 1u ? snapshot.Vertices[slot].Corner1 : snapshot.Vertices[slot].Corner2;
        return GameEngine::Mathematics::Vector3(c[0], c[1], c[2]);
    };
    for (const uint32_t slot : snapshot.IndicesCullViews[0])
    {
        ASSERT_LT(slot, snapshot.PoolSize);
        EXPECT_TRUE(TriangleInFrustum(secondViewProj.Data(), corner(slot, 0u), corner(slot, 1u), corner(slot, 2u)))
            << "slot " << slot << " is outside the second view's frustum and in its stream";
    }
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);
}

// A leaf wholly past the far plane is not in the visible stream. Reverse-Z puts the far plane at clip z = 0
// (Rendering::ExtractFrustumPlanes). A flat plane is seen along +Z with the far plane at a quarter of its depth.
TEST_F(CBTScreenSpaceTest, LeafWhollyPastTheFarPlaneIsNotVisible)
{
    using GameEngine::Mathematics::Matrix4x4;
    using GameEngine::Mathematics::Vector3;
    using GameEngine::Mathematics::Vector4;
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    constexpr float kFarM = 64.0f;
    // A corner counts as past the far plane only beyond this distance (m), so rounding at the plane decides nothing.
    constexpr float kPlaneMarginM = 0.01f;
    const Vector3 eye(kSize * 0.5f, 10.0f, 0.0f);
    const Matrix4x4 viewProj = GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.05f, 1.0f, 0.5f, kFarM) *
                               GameEngine::Mathematics::MakeLookAtLH(eye, eye + Vector3(0, 0, 1), Vector3(0, 1, 0));
    CBTFrameParams params = MakeParams(viewProj.Data(), kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView, 16.0f,
                                       8.0f);
    params.CameraPos[0] = eye.x;
    params.CameraPos[1] = eye.y;
    params.CameraPos[2] = eye.z;
    params.CameraPos[3] = 1.0f;
    params.DemandTuning[1] = kOffFrustumKeepOcc;

    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    uint32_t frame = 0;
    uint32_t prev = 0xFFFFFFFFu;
    uint32_t stable = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        const uint32_t allIdx = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (allIdx == prev) ? (stable + 1u) : 0u;
        prev = allIdx;
    }
    ASSERT_GE(stable, 2u) << "screen-space refinement never settled";
    for (uint32_t i = 0; i < 2u; ++i, ++frame)
        RunClassify(*m_Device, instance, params, converge, frame);

    Vector4 planes[6];
    ExtractFrustumPlanes(viewProj, planes);
    const Vector4& farPlane = planes[5];
    const CBTTreeSnapshot snapshot = ReadTreeSnapshot(instance, true);
    uint32_t pastFarLeaves = 0;
    for (const uint32_t slot : snapshot.IndicesAll)
        pastFarLeaves += CornersOutsidePlane(snapshot.Vertices[slot], farPlane, kPlaneMarginM) ? 1u : 0u;
    uint32_t pastFarVisible = 0;
    for (const uint32_t slot : snapshot.IndicesVisible)
        pastFarVisible += CornersOutsidePlane(snapshot.Vertices[slot], farPlane, kPlaneMarginM) ? 1u : 0u;
    std::printf("[far-plane] live=%u visible=%u pastFar=%u pastFarVisible=%u\n", snapshot.AllCount,
                snapshot.VisibleCount, pastFarLeaves, pastFarVisible);

    ASSERT_GT(pastFarLeaves, 0u) << "no leaf lies past the far plane: the test exercises nothing";
    EXPECT_EQ(pastFarVisible, 0u) << pastFarVisible << " of " << pastFarLeaves
                                  << " leaves past the far plane are in the visible stream";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);
}

// ===========================================================================
// Earth-scale slice 1b — render-origin-relative Classify oracles.
//
// gVertex stores WORLD-space corners (VertexEval is origin-INDEPENDENT and untouched
// by slice 1b). Classify's frustum + screen-space metric subtract the render origin
// (originWorld = renderOriginSector * CBT_SECTOR_SIZE) from each corner and project the
// small camera-relative result through the rebased viewProjRel — a precision
// reassociation of viewProjRel*(corner-origin) == worldVP*corner. These oracles pin:
//   (1) reconstruction exactness at Earth radius (CPU, the fp32-exact-bound claim);
//   (2) the active path == the world path where both are fp32-accurate (GPU equivalence);
//   (3) an origin sector STEP is transparent — no re-eval, no churn (GPU, the design's
//       open decision: neither full-pool re-seed nor incremental, because world corners
//       are camera-independent).
// The dark-ship (origin inactive) path is covered by every other test in this file (all
// run RenderOriginSector == 0, so viewProjRel == the world viewProj and every subtraction
// is an IEEE-exact no-op — byte-identical to the pre-slice build).
// ===========================================================================
namespace
{
constexpr float kEarthRadiusM = 6371000.0f;
constexpr float kCbtSectorSizeF = 1024.0f; // mirror kWorldSectorSize / CBT_SECTOR_SIZE

// Rebase a column-major viewProj so it consumes render-origin-relative positions:
// out = vp * translate(originWorld). Mirror of RenderOrigin.h::RebaseTranslationColumn —
// the runtime builds viewProjRel this way from the camera at the ResolveCameraData
// chokepoint. viewProjRel*(corner-originWorld) then equals vp*corner (a precision
// reassociation), so the metric is identical to the world path where fp32 is exact.
void RebaseViewProj(const float vp[16], float ox, float oy, float oz, float out[16])
{
    for (int i = 0; i < 16; ++i)
        out[i] = vp[i];
    out[12] = vp[0] * ox + vp[4] * oy + vp[8] * oz + vp[12];
    out[13] = vp[1] * ox + vp[5] * oy + vp[9] * oz + vp[13];
    out[14] = vp[2] * ox + vp[6] * oy + vp[10] * oz + vp[14];
    out[15] = vp[3] * ox + vp[7] * oy + vp[11] * oz + vp[15];
}

// Activate a render origin at sector (sx,sy,sz): rebase the params' viewProjRel (which
// still holds the world matrix MakeParams stored) by originWorld and record the sector —
// exactly what CBTRenderFeature::BuildFrameParams does from CameraData at runtime.
void SetRenderOrigin(CBTFrameParams& p, int32_t sx, int32_t sy, int32_t sz)
{
    float worldVP[16];
    std::memcpy(worldVP, p.ViewProjRel, sizeof(worldVP));
    RebaseViewProj(worldVP, static_cast<float>(sx) * kCbtSectorSizeF,
                   static_cast<float>(sy) * kCbtSectorSizeF,
                   static_cast<float>(sz) * kCbtSectorSizeF, p.ViewProjRel);
    p.RenderOriginSector[0] = static_cast<float>(sx);
    p.RenderOriginSector[1] = static_cast<float>(sy);
    p.RenderOriginSector[2] = static_cast<float>(sz);
    p.RenderOriginSector[3] = kCbtSectorSizeF;
}

// Converge a screen-space instance until the ALL-stream draw count settles (two identical
// frames) or the budget runs out; returns the settled count and advances `frame`.
uint32_t ConvergeAll(IDevice& device, CBTInstance& instance, const CBTFrameParams& params,
                     uint32_t maxDepth, uint32_t& frame)
{
    uint32_t prev = 0xFFFFFFFFu, stable = 0, count = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        count = RunScreenSpace(device, instance, params, maxDepth, frame);
        stable = (count == prev) ? (stable + 1u) : 0u;
        prev = count;
    }
    return count;
}
} // namespace

// (1) Reconstruction exactness at Earth radius (CPU). The shader computes
// relC = worldCorner - originWorld with originWorld = sector * CBT_SECTOR_SIZE (an exact
// integer < 2^24). At 6.4e6 both operands sit on the same fp32 grid (ULP ~0.5 m), so the
// subtraction is EXACT (its result is representable) and round-trips: relC + originWorld ==
// worldCorner bit-for-bit. The reconstruction therefore adds NO error beyond the corner's
// own fp32 granularity (the "fp32-exact bound where slice-1 math promises it") while
// collapsing the projected magnitude from ~6.4e6 to a small camera-relative coordinate.
TEST(CBTOriginReconstruction, RelativeCornerExactAtEarthRadius)
{
    // Camera on the +X shell; its nearest sector is the render origin.
    const float camWorld[3] = {kEarthRadiusM, 0.0f, 0.0f};
    const int32_t sector[3] = {
        static_cast<int32_t>(std::lround(camWorld[0] / kCbtSectorSizeF)),
        static_cast<int32_t>(std::lround(camWorld[1] / kCbtSectorSizeF)),
        static_cast<int32_t>(std::lround(camWorld[2] / kCbtSectorSizeF))};
    const float originWorld[3] = {static_cast<float>(sector[0]) * kCbtSectorSizeF,
                                  static_cast<float>(sector[1]) * kCbtSectorSizeF,
                                  static_cast<float>(sector[2]) * kCbtSectorSizeF};
    ASSERT_LT(std::fabs(originWorld[0]), 16777216.0f) << "originWorld must stay < 2^24 for exactness";

    // A spread of surface corners ~0.1..3 km from the camera on the shell (the near geometry
    // a surface camera renders), each displaced by a few km of relief like VertexEval does.
    const float dirs[5][3] = {{1.0f, 0.0f, 0.0f},        {1.0f, 0.0004f, 0.0f},
                              {1.0f, 0.0f, 0.00047f},    {1.0f, -0.0003f, 0.00025f},
                              {1.0f, 0.00018f, -0.0004f}};
    const float reliefs[5] = {0.0f, 1200.0f, -800.0f, 3000.0f, -2500.0f};
    for (int c = 0; c < 5; ++c)
    {
        const float len = std::sqrt(dirs[c][0] * dirs[c][0] + dirs[c][1] * dirs[c][1] +
                                    dirs[c][2] * dirs[c][2]);
        const float r = kEarthRadiusM + reliefs[c];
        const float corner[3] = {dirs[c][0] / len * r, dirs[c][1] / len * r, dirs[c][2] / len * r};
        for (int k = 0; k < 3; ++k)
        {
            const float relC = corner[k] - originWorld[k];         // the shader's subtraction (fp32)
            const float roundTrip = relC + originWorld[k];          // reconstruct the world coord
            EXPECT_EQ(std::memcmp(&roundTrip, &corner[k], sizeof(float)), 0)
                << "corner " << c << " axis " << k
                << ": relC + originWorld != worldCorner (subtraction was not exact)";
        }
        // The reconstructed corner is small (camera-relative), not ~6.4e6 — the whole point.
        const float relLen = std::sqrt((corner[0] - originWorld[0]) * (corner[0] - originWorld[0]) +
                                       (corner[1] - originWorld[1]) * (corner[1] - originWorld[1]) +
                                       (corner[2] - originWorld[2]) * (corner[2] - originWorld[2]));
        EXPECT_LT(relLen, 10000.0f) << "corner " << c << " relative magnitude not small — "
                                        "reconstruction did not cancel the planetary radius";
    }
}

// (2) Active-origin Classify == world-space Classify where both are fp32-accurate. Two runs
// of the SAME planar scene: sector 0 (world), and an ACTIVE origin (sector 48 ~ 49 km,
// still fp32-crisp) whose viewProjRel is the same ortho rebased
// by that origin. viewProjRel*(corner-origin) == ortho*corner exactly at this scale, so the
// screen-space split metric and the ALL-stream tessellation must match — proving the rebased
// path reconstructs the world decision (and that the active branch does not perturb the decode).
TEST_F(CBTScreenSpaceTest, OriginRelativeClassifyMatchesWorldSpace)
{
    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);

    CBTFrameParams worldParams = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView,
                                            kView, edgePx * 0.2f, edgePx * 0.1f);
    CBTFrameParams activeParams = worldParams; // same scene…
    SetRenderOrigin(activeParams, 48, 0, 48);  // …but at an active render origin (~49 km)
    ASSERT_NE(std::memcmp(worldParams.ViewProjRel, activeParams.ViewProjRel, sizeof(ortho)), 0)
        << "SetRenderOrigin did not rebase the matrix — the active path would be untested";

    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));

    ASSERT_TRUE(instance.InitializeRoots());
    uint32_t wf = 0;
    const uint32_t worldCount = ConvergeAll(*m_Device, instance, worldParams, 12u, wf);
    ASSERT_GT(worldCount, kRootIndexCount) << "world run never refined past the roots";
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    ASSERT_TRUE(instance.InitializeRoots()); // re-seed to roots for an independent active run
    uint32_t af = 0;
    const uint32_t activeCount = ConvergeAll(*m_Device, instance, activeParams, 12u, af);
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);

    EXPECT_EQ(activeCount, worldCount)
        << "active-origin tessellation diverged from the world path where fp32 is exact — "
           "the render-origin reconstruction is wrong";
}

// (3) An origin sector STEP is transparent — no re-eval, no churn. Converge with an ACTIVE
// origin (full eval), switch to the production GATED steady state and confirm a parked frame
// re-evaluates ZERO vertices, then STEP the render origin by one sector (rebasing viewProjRel
// to match — the camera representation changed, the geometry did not). Because gVertex stores
// camera-INDEPENDENT world corners, the step flags nothing MODIFIED: VertexEval stays 0, the
// ALL-stream draw count is unchanged, and validation stays clean. This is the design's open
// decision resolved — an origin step is NEITHER a full-pool re-seed NOR incremental re-eval;
// it is free, and quiescence (#490) is preserved across the boundary crossing.
TEST_F(CBTScreenSpaceTest, OriginSectorStepIsTransparentNoReseed)
{
    constexpr float kSize = 256.0f;
    constexpr float kView = 1024.0f;
    const float a = 2.0f / kSize;
    float ortho[16];
    MakeOrthoTopDown(a, ortho);
    const auto p0 = ProjectPixels(a, kSize, 0.0f, kView, kView);
    const auto p2 = ProjectPixels(a, 0.0f, kSize, kView, kView);
    const float edgePx = std::hypot(p0[0] - p2[0], p0[1] - p2[1]);

    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());

    CBTFrameParams params = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                       edgePx * 0.2f, edgePx * 0.1f);
    SetRenderOrigin(params, 48, 0, 48); // active render origin (~49 km)

    // Converge with a full-pool eval (GateVertexEval = 0) so every corner is settled.
    CBTClassifyDesc converge{};
    converge.Mode = kClassifyScreenSpace;
    converge.TargetDepth = 12u;
    converge.GateVertexEval = 0u;
    uint32_t frame = 0, prev = 0xFFFFFFFFu, stable = 0, settledCount = 0;
    for (uint32_t i = 0; i < 32u && stable < 2u; ++i, ++frame)
    {
        settledCount = RunClassify(*m_Device, instance, params, converge, frame);
        stable = (settledCount == prev) ? (stable + 1u) : 0u;
        prev = settledCount;
    }
    ASSERT_GE(stable, 2u) << "active-origin refinement never settled";
    ASSERT_GT(settledCount, kRootIndexCount) << "active-origin refinement never grew past the roots";

    // Gated steady state: a parked frame at the active origin re-evaluates zero vertices.
    CBTClassifyDesc gated = converge;
    gated.GateVertexEval = 1u;
    RunClassify(*m_Device, instance, params, gated, frame++);
    EXPECT_EQ(instance.ReadDrawIndexCount(kDrawStreamAll), settledCount)
        << "a parked active-origin frame changed the tessellation";
    EXPECT_EQ(instance.ReadVertexEvalCount(), 0)
        << "a parked active-origin frame re-evaluated vertices — quiescence broke under the origin";

    // STEP the render origin by one sector (X and Z), rebasing viewProjRel so the camera-
    // relative projection is continuous across the crossing. World corners are unchanged.
    CBTFrameParams stepped = MakeParams(ortho, kSize, kSize, 0.0f, 0.0f, 0.0f, 0.0f, kView, kView,
                                        edgePx * 0.2f, edgePx * 0.1f);
    SetRenderOrigin(stepped, 49, 0, 49);
    RunClassify(*m_Device, instance, stepped, gated, frame++);
    const uint32_t afterStepDraw = instance.ReadDrawIndexCount(kDrawStreamAll);
    const uint32_t afterStepModified = instance.ReadDrawIndexCount(kDrawStreamModified);
    const uint32_t stepValidation = instance.ReadValidationCounter(kValidationErrorCounter);
    const int32_t stepEval = instance.ReadVertexEvalCount();
    EXPECT_EQ(stepEval, 0)
        << "the origin sector step re-evaluated vertices — a re-seed the world-corner design avoids";
    EXPECT_EQ(afterStepModified, 0u) << "the origin step flagged bisectors MODIFIED (spurious churn)";
    EXPECT_EQ(afterStepDraw, settledCount) << "the origin step changed the tessellation (not transparent)";
    EXPECT_EQ(stepValidation, 0u) << "the origin step corrupted neighbor links";
}

namespace
{
// The sorted HeapIDs of the live bisectors of `instance`.
std::vector<uint64_t> LiveHeapIds(CBTInstance& instance)
{
    const uint32_t pool = instance.GetResources().GetPoolSize();
    const std::vector<uint32_t> words = instance.DebugReadWords(CBTBinding::HeapID, pool * 2u);
    std::vector<uint64_t> live;
    for (uint32_t slot = 0; slot < pool && slot * 2u + 1u < words.size(); ++slot)
    {
        const uint64_t h = static_cast<uint64_t>(words[slot * 2u]) | (static_cast<uint64_t>(words[slot * 2u + 1u]) << 32);
        if (h != 0u)
            live.push_back(h);
    }
    std::sort(live.begin(), live.end());
    return live;
}

// The planar terrain of PlanarClassifyBoxTakesTheExactCornerHoweverItSplits: 1,500 m a side on a 257 x 257 height
// texture (so the planar criterion decides it) with a 20 m step across the rows from 64 to 192, its exact corner X
// at 9,000,001.5 m given as the 32-bit corner `cornerX` plus the residual. The eye is 3 m above the terrain's middle
// on X at its near edge on Z, looking along +Z and down; the render origin is the eye's sector.
constexpr double kFarExactCornerX = 9000001.5;
constexpr float kFarEyeWorldX = 9000752.0f;
constexpr int32_t kFarOriginSectorX = 8790; // 8,790 x 1,024 m = 9,000,960 m

// The live HeapIDs after 48 screen-space updates of that terrain, from the roots.
std::vector<uint64_t> ConvergeFarPlanar(IDevice& device, CBTKernelSet& kernels, float cornerX)
{
    using namespace GameEngine::Mathematics;
    constexpr float kTerrain = 1500.0f;
    constexpr uint32_t kTexels = 257u;
    constexpr float kHeightScale = 20.0f;
    constexpr float kEyeHeight = 3.0f;
    constexpr uint32_t kCap = 20u;
    constexpr uint32_t kFrames = 48u;
    const Vector3 eyeRel(kFarEyeWorldX - static_cast<float>(kFarOriginSectorX) * kCbtSectorSizeF, kEyeHeight, 0.0f);
    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(1.0f, 16.0f / 9.0f, 0.1f, 15000.0f);
    const Matrix4x4 viewProjRel =
        proj * MakeLookAtLH(eyeRel, eyeRel + Vector3(0.0f, -1.0f, 3.0f), Vector3(0.0f, 1.0f, 0.0f));
    float unused[16];
    MakeOrthoTopDown(1.0f, unused);
    CBTFrameParams p =
        MakeParams(unused, kTerrain, kTerrain, 0.0f, 0.0f, kHeightScale, 0.0f, 1600.0f, 900.0f, 12.0f, 6.0f);
    SetPlanarTerrainCorner(p, kFarExactCornerX, 0.0, cornerX, 0.0f);
    std::memcpy(p.ViewProjRel, &viewProjRel.GetGLM()[0][0], sizeof(p.ViewProjRel));
    p.RenderOriginSector[0] = static_cast<float>(kFarOriginSectorX);
    p.RenderOriginSector[3] = kCbtSectorSizeF;
    p.CameraPos[0] = kFarEyeWorldX;
    p.CameraPos[1] = kEyeHeight;
    p.CameraPos[3] = 1.0f;
    CBTClassifyDesc classify{};
    classify.Mode = kClassifyScreenSpace;
    classify.TargetDepth = kCap;
    CBTInstance instance;
    EXPECT_TRUE(instance.Initialize(device, kernels));
    EXPECT_TRUE(instance.InitializeRoots(kDomainPlanar));
    TextureHandle height = MakeHeightTextureN(device, kTexels, 0.0f);
    PokeHeightBand(device, height, kTexels, 64u, 192u, 1.0f);
    for (uint32_t frame = 0; frame < kFrames; ++frame)
    {
        instance.SetHeightSource(frame, height);
        RunClassify(device, instance, p, classify, frame);
    }
    EXPECT_EQ(instance.ReadValidationCounter(kValidationErrorCounter), 0u);
    std::vector<uint64_t> live = LiveHeapIds(instance);
    device.DestroyTexture(height);
    return live;
}
} // namespace

// The planar classify box of a terrain outside the near band takes its exact corner, the 32-bit corner plus the
// residual (cbt_kernels.comp CBT_PlanarTerrainCornerRel), so the split decisions do not depend on how the corner
// splits into the two. A terrain whose exact corner is X = 9,000,001.5 m is given as 9,000,002 - 0.5 and as
// 9,000,001 + 0.5; with the eye 3 m above it, a box that took the 32-bit corner alone would sit 1 m apart in the two
// runs and the near field would split differently. The same split run twice is the control.
TEST_F(CBTScreenSpaceTest, PlanarClassifyBoxTakesTheExactCornerHoweverItSplits)
{
    const std::vector<uint64_t> above = ConvergeFarPlanar(*m_Device, m_KernelSet, 9000002.0f);
    const std::vector<uint64_t> aboveAgain = ConvergeFarPlanar(*m_Device, m_KernelSet, 9000002.0f);
    const std::vector<uint64_t> below = ConvergeFarPlanar(*m_Device, m_KernelSet, 9000001.0f);
    std::printf("[planar-classify-corner] live %zu (control %zu), other split %zu\n", above.size(), aboveAgain.size(),
                below.size());
    ASSERT_GT(above.size(), 1000u) << "the near field did not refine";
    ASSERT_EQ(above, aboveAgain) << "the control: one split converged to two trees, so the test cannot compare";
    EXPECT_EQ(above, below) << "the classify box moved with the 32-bit corner";
}

// The view-prioritized split metric on the planar domain: at a 3 px target, 1600x900 px of ground asks for more
// facets than the pool holds. With the bias on, the far band coarsens, the field fits with no refused split, and the near
// patch is at most one LEB level coarser than with the bias off. The area metric holds the near patch at the target,
// so the oracle pins "not coarser", a weaker pin than "finer".
TEST_F(CBTScreenSpaceTest, ViewPriorityNearPatchPlanar)
{
    using namespace GameEngine::Mathematics;
    // A BOUNDED plane (~1.5 km): an unbounded plane refines its whole recession to the far clip and
    // spreads the pool so thin the near patch never refines (whole median stuck ~330 m); bounding the
    // far extent lets the near/mid field freeze at a fine uniform size (like the sphere's horizon cap),
    // so the near disc holds enough facets to measure and the far band the bias coarsens is finite.
    constexpr float kTerrain = 1500.0f;
    constexpr float kOriginX = -kTerrain * 0.5f;
    constexpr float kOriginZ = 0.0f;          // near edge AT the eye's Z=0 — the whole plane is in FRONT
                                              // (a centered plane would put half the domain BEHIND the
                                              // +Z-looking camera, where the metric force-splits every
                                              // behind-eye bisector to the cap and exhausts the pool on
                                              // geometry that is never drawn — the sphere has no such
                                              // half because the whole globe sits in front of the eye).
    constexpr float kLookX = 0.0f, kLookZ = 214.0f; // near-patch centre on the plane (Y=0, ~261 m out)
    constexpr double kNearDiscM = 120.0;
    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(1.0f, 16.0f / 9.0f, 0.1f, 15000.0f);
    const uint32_t cap = kDefaultBaseDepth + kMaxDecodeSubdiv;

    // RefusedNeed: the refused split need summed over the updates at the final pose; the descent refuses splits in bursts.
    struct Result { PlanarScan Scan; int64_t RefusedNeed; uint32_t ValErr; uint32_t Zombie; };
    auto converge = [&](bool biasOn) -> Result {
        Result r{};
        CBTInstance instance;
        EXPECT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
        EXPECT_TRUE(instance.InitializeRoots(kDomainPlanar));

        // Flat plane at Y=0: heightScale 0, originY 0. Aggressive TPE (3/1.5 px) to force saturation.
        float dummy[16];
        MakeOrthoTopDown(1.0f, dummy);
        CBTFrameParams p = MakeParams(dummy, kTerrain, kTerrain, kOriginX, kOriginZ, 0.0f, 0.0f, 1600.0f,
                                      900.0f, 3.0f, 1.5f);
        p.TerrainOrigin[2] = static_cast<float>(cap);
        if (biasOn)
        {
            p.NearBias[0] = 1.0f;    // enabled
            p.NearBias[1] = 450.0f;  // near radius (m) — contains the 120 m disc around the ~261 m look-at
            p.NearBias[2] = 800.0f;  // far radius (m) — coarsens the outer visible band (~800-1340 m)
            p.NearBias[3] = 8.0f;    // max coarsen factor
        }

        CBTClassifyDesc classify{};
        classify.Mode = kClassifyScreenSpace;
        classify.TargetDepth = cap;
        // Both arms hold the pool-pressure scale at 1x: the near-bias is characterised on a PINNED
        // pool (its redistribution is what this oracle measures), which the scale would un-pin.
        classify.PoolPressure = 0u;

        auto poseAt = [&](float alt) {
            // Look down the plane at ~35deg pitch (steeper than halfFOV, so the whole visible field is
            // BOUNDED — ground from ~0.5*alt to ~9*alt — giving a compact near patch AND a finite outer
            // band for the bias to coarsen; a grazing pose spreads the pool too thin to refine the near
            // patch at all). The eye stays at Z=0 (the near edge) so nothing is behind it; the look-at
            // scales with altitude to hold the pitch on descent.
            const Vector3 eye(0.0f, alt, 0.0f);
            const Matrix4x4 vp = proj * MakeLookAtLH(eye, Vector3(0.0f, 0.0f, alt * 1.43f),
                                                     Vector3(0.0f, 1.0f, 0.0f));
            std::memcpy(p.ViewProjRel, &vp.GetGLM()[0][0], sizeof(p.ViewProjRel));
            p.CameraPos[0] = eye.x; p.CameraPos[1] = eye.y; p.CameraPos[2] = eye.z; p.CameraPos[3] = 1.0f;
        };

        // Graded descent 1200 -> 150 m (a cold grazing close-up mis-saturates), then settle at 150 m.
        constexpr uint32_t kDescend = 140u;
        for (uint32_t f = 0; f < kDescend; ++f)
        {
            poseAt(std::max(150.0f, 1200.0f * std::pow(0.96f, static_cast<float>(f))));
            RunClassify(*m_Device, instance, p, classify, f);
        }
        poseAt(150.0f);
        for (uint32_t f = 0; f < 64u; ++f)
        {
            RunClassify(*m_Device, instance, p, classify, kDescend + f);
            r.RefusedNeed += instance.ReadWorkQueueCounter(kWQSplitRefusedNeed);
        }

        r.Scan = ScanPlanar(instance, kLookX, kLookZ, kNearDiscM);
        r.ValErr = instance.ReadValidationCounter(kValidationErrorCounter);
        r.Zombie = instance.ReadValidationCounter(kValidationZombieCounter);
        return r;
    };

    const Result off = converge(false);
    const Result on = converge(true);

    std::printf("[view-priority-planar] OFF near(<%.0fm) live=%u medEdge=%.2fm | whole live=%u (%.1f%%) "
                "medEdge=%.2fm refusedNeed=%lld\n",
                kNearDiscM, off.Scan.NearLive, off.Scan.NearMedEdge, off.Scan.Live,
                100.0 * off.Scan.Live / kDefaultBisectorPoolSize, off.Scan.MedEdge,
                static_cast<long long>(off.RefusedNeed));
    std::printf("[view-priority-planar] ON  near(<%.0fm) live=%u medEdge=%.2fm | whole live=%u (%.1f%%) "
                "medEdge=%.2fm refusedNeed=%lld\n",
                kNearDiscM, on.Scan.NearLive, on.Scan.NearMedEdge, on.Scan.Live,
                100.0 * on.Scan.Live / kDefaultBisectorPoolSize, on.Scan.MedEdge,
                static_cast<long long>(on.RefusedNeed));

    ASSERT_GT(off.Scan.NearLive, 16u) << "OFF planar near disc captured too few facets for a median";
    ASSERT_GT(on.Scan.NearLive, 16u) << "ON planar near disc captured too few facets for a median";
    // Saturation premise: the large plane fills the pool at the grazing pose (else there is nothing
    // to redistribute and the oracle is vacuous).
    EXPECT_GT(off.Scan.Live, kDefaultBisectorPoolSize * 85u / 100u)
        << "the planar pose did not saturate the pool — enlarge the terrain / lower the TPE";
    // Redistribution. The area metric holds the near patch at the screen target in both arms, so the bias
    // cannot make it finer; it frees the far band instead. The ON arm fits the pool with no refused split, and its
    // near median is no coarser than the OFF arm's by more than one LEB level (sqrt 2): the saturated arm's
    // allocation order moves its near median by up to one level between runs.
    EXPECT_EQ(on.RefusedNeed, 0) << "the planar near-bias did not bring the saturated field under the pool";
    EXPECT_LE(on.Scan.NearMedEdge, off.Scan.NearMedEdge * 1.41421356 * 1.01)
        << "view-priority coarsened the planar near patch under saturation (gate 5, planar)";
    // Still saturated (redistributed, not un-saturated) and conformity/validation green both ways.
    EXPECT_GT(on.Scan.Live, kDefaultBisectorPoolSize / 2u)
        << "the planar near-bias un-saturated the pool — re-tune the contention ramp";
    EXPECT_EQ(off.ValErr, 0u);
    EXPECT_EQ(on.ValErr, 0u) << "planar near-bias corrupted the neighbor links";
    EXPECT_EQ(off.Zombie, 0u);
    EXPECT_EQ(on.Zombie, 0u) << "planar near-bias produced zombie bisectors";
}

namespace
{
// The plane of SubmergedSeabedStaysCoarseWhileShorelineRefines: 4 m samples (256 texels over 1024 m), a seabed at
// -20 m and land at +20 m, the water at 0 m with a 2 m margin, filling a 1024 px viewport (1 px == 1 m).
constexpr uint32_t kSeabedTexels = 256u;
constexpr float kSeabedTerrainM = 1024.0f;
constexpr float kSeabedOriginM = -kSeabedTerrainM * 0.5f;
constexpr float kSeabedHeightScaleM = 40.0f;
constexpr float kSeabedOriginYM = -20.0f; // texel 0 -> -20 m (seabed), texel 1 -> +20 m (land)
constexpr float kSeabedWaterYM = 0.0f;
constexpr float kSeabedMarginM = 2.0f;
constexpr float kSeabedNoOpaqueDepthM = 1.0e6f; // deeper than any seabed of these tests
// A root hypotenuse is 1024*sqrt(2) px and each LEB level divides the edge by sqrt(2): 14 px lands the land on
// 11.3 px (level 14) and the coarse half on 90.5 px (level 8), neither near a threshold.
constexpr float kSeabedSplitPx = 14.0f;
constexpr float kSeabedMergePx = 7.0f;
constexpr uint32_t kSeabedFrames = 48u; // 14 split levels + settle
// Conformity grades the deep half from the shore's 8 m legs to the coarse 64 m legs over about 135 m, so the
// seabed is judged past that: every corner farther than this from the shore (Z = 0).
constexpr float kSeabedInteriorZM = -160.0f;
// The bands of SeabedThatTheWaterShowsFaintlyAlongTheRayStaysCoarse, in eye depth along -Z: short of kSeabedNearM the
// seabed lies short of the faint path; past kSeabedFarM it lies past the path and the conformity rings.
constexpr float kSeabedNearM = 180.0f;
constexpr float kSeabedFarM = 400.0f;

// The height source of the seabed plane: a height texture (the planar criterion) or the atlas (the area metric).
enum class SeabedHeightSource : uint8_t
{
    Texture,
    Atlas
};

// Edge lengths (px) of the drawn leaves, by class: all corners hidden (and those past the interior line),
// straddling the hidden depth, or on land.
struct SeabedEdgeScan
{
    uint32_t Submerged = 0, Interior = 0, Straddling = 0, Land = 0;
    float SubmergedMax = 0.0f, InteriorMin = 1e9f, InteriorMax = 0.0f;
    float StraddlingMax = 0.0f, LandMax = 0.0f;
    // Submerged leaves by their corners' eye depth along -Z from the eye at Z = 0: all short of kSeabedNearM, or all
    // past kSeabedFarM and the interior line (clear of the shore's conformity rings).
    uint32_t Near = 0, Far = 0;
    float NearMax = 0.0f, FarMin = 1e9f;
};

SeabedEdgeScan ScanSeabedEdges(CBTInstance& instance)
{
    const uint32_t allCount = instance.ReadDrawIndexCount(kDrawStreamAll) / 3u;
    const std::vector<uint32_t> indices = instance.DebugReadWords(CBTBinding::IndicesAll, allCount);
    uint32_t maxSlot = 0;
    for (uint32_t s : indices)
        maxSlot = std::max(maxSlot, s);
    const std::vector<uint32_t> verts =
        instance.DebugReadWords(CBTBinding::CurrentVertex, (maxSlot + 1u) * kVertexWordsPerSlot);
    SeabedEdgeScan es{};
    for (uint32_t slot : indices)
    {
        const uint32_t base = slot * kVertexWordsPerSlot;
        float y[3], z[3];
        for (uint32_t k = 0; k < 3u; ++k)
        {
            y[k] = std::bit_cast<float>(verts[base + k * 4u + 1u]);
            z[k] = std::bit_cast<float>(verts[base + k * 4u + 2u]);
        }
        const float dx = std::bit_cast<float>(verts[base + 0u]) - std::bit_cast<float>(verts[base + 8u]);
        const float dz = std::bit_cast<float>(verts[base + 2u]) - std::bit_cast<float>(verts[base + 10u]);
        const float edgePx = std::sqrt(dx * dx + dz * dz); // 1 px == 1 m under this camera
        const float hiddenBelow = kSeabedWaterYM - kSeabedMarginM;
        const bool allBelow = y[0] < hiddenBelow && y[1] < hiddenBelow && y[2] < hiddenBelow;
        const bool anyBelow = y[0] < hiddenBelow || y[1] < hiddenBelow || y[2] < hiddenBelow;
        if (allBelow)
        {
            ++es.Submerged;
            es.SubmergedMax = std::max(es.SubmergedMax, edgePx);
            if (std::max(z[0], std::max(z[1], z[2])) < kSeabedInteriorZM)
            {
                ++es.Interior;
                es.InteriorMin = std::min(es.InteriorMin, edgePx);
                es.InteriorMax = std::max(es.InteriorMax, edgePx);
            }
            const float nearest = -std::max(z[0], std::max(z[1], z[2]));
            const float farthest = -std::min(z[0], std::min(z[1], z[2]));
            if (farthest < kSeabedNearM)
            {
                ++es.Near;
                es.NearMax = std::max(es.NearMax, edgePx);
            }
            if (nearest > kSeabedFarM && std::max(z[0], std::max(z[1], z[2])) < kSeabedInteriorZM)
            {
                ++es.Far;
                es.FarMin = std::min(es.FarMin, edgePx);
            }
        }
        else if (anyBelow)
        {
            ++es.Straddling;
            es.StraddlingMax = std::max(es.StraddlingMax, edgePx);
        }
        else
        {
            ++es.Land;
            es.LandMax = std::max(es.LandMax, edgePx);
        }
    }
    return es;
}

// One instance converged through one camera height per phase, kSeabedFrames each, scanned at the end; a second phase
// tests the merge from the tree that the first refined. The eye looks level along `axisZ`. WaterPlane y = `waterPathM`
// (0 = opaque); WaterShore x, y, z, w = `shoreDepthM`, `coarsenReach`, `coarsenRayDrop`, `opaqueDepthM`.
SeabedEdgeScan ConvergeSeabed(IDevice& device, CBTKernelSet& kernelSet, float coarsen,
                              std::initializer_list<float> cameraYs, uint32_t texels, uint32_t depthCap,
                              SeabedHeightSource source, float waterPathM = 0.0f, float axisZ = -1.0f,
                              float shoreDepthM = kSeabedMarginM, float coarsenReach = 0.0f,
                              float coarsenRayDrop = 0.0f, float opaqueDepthM = kSeabedNoOpaqueDepthM)
{
    CBTInstance instance;
    EXPECT_TRUE(instance.Initialize(device, kernelSet));
    EXPECT_TRUE(instance.InitializeRoots(kDomainPlanar));
    // Rows [0, texels/2) stay at texel 0 (seabed), the rest become texel 1 (land): the shore runs along the
    // plane's Z midline, one texel of linear ramp wide. The atlas lattice puts its samples on the cell corners.
    TextureHandle height;
    std::optional<ReliefAtlasSource> atlas;
    if (source == SeabedHeightSource::Atlas)
    {
        const uint32_t samples = texels + 1u;
        std::vector<float> lattice(static_cast<size_t>(samples) * samples, 0.0f);
        std::fill(lattice.begin() + static_cast<std::ptrdiff_t>((texels / 2u + 1u) * samples), lattice.end(), 1.0f);
        atlas.emplace(device, instance, samples, lattice);
        EXPECT_TRUE(atlas->IsArmed()) << "the atlas bound no height source";
    }
    else
    {
        height = MakeHeightTextureN(device, texels, 0.0f);
        PokeHeightBand(device, height, texels, texels / 2u, texels, 1.0f);
    }

    float vp[16];
    MakeOrthoTopDown(2.0f / kSeabedTerrainM, vp); // the whole plane fills the viewport
    CBTFrameParams p = MakeParams(vp, kSeabedTerrainM, kSeabedTerrainM, kSeabedOriginM, kSeabedOriginM,
                                  kSeabedHeightScaleM, kSeabedOriginYM, kSeabedTerrainM, kSeabedTerrainM,
                                  kSeabedSplitPx, kSeabedMergePx);
    p.CameraPos[3] = 1.0f;
    p.WaterPlane[0] = kSeabedWaterYM;
    p.WaterPlane[1] = waterPathM;
    p.WaterPlane[2] = coarsen;
    p.WaterShore = GameEngine::Mathematics::Vector4(shoreDepthM, coarsenReach, coarsenRayDrop, opaqueDepthM);
    p.SeabedCover[0] = GameEngine::Mathematics::Vector4(0.0f, 0.0f, axisZ, 0.0f);
    // The cull's refraction reach, which no seabed ray clears: the coarsen takes its own (WaterShore y).
    p.SeabedRefractionReach[0] = 0.1f;
    if (atlas)
        atlas->Apply(p);

    CBTClassifyDesc classify{};
    classify.Mode = kClassifyScreenSpace;
    classify.TargetDepth = depthCap;
    uint32_t frame = 0;
    for (float cameraY : cameraYs)
    {
        p.CameraPos[1] = cameraY;
        for (uint32_t f = 0; f < kSeabedFrames; ++f, ++frame)
        {
            if (!atlas)
                instance.SetHeightSource(frame, height);
            RunClassify(device, instance, p, classify, frame);
        }
    }
    SeabedEdgeScan es = ScanSeabedEdges(instance);
    EXPECT_EQ(instance.ReadValidationErrorCount(), 0u);
    if (height.IsValid())
        device.DestroyTexture(height);
    return es;
}
} // namespace

// The water plane (#1413): under a top-down ortho camera above the water (1 px == 1 m), the deep half of the plane
// settles on the coarsen factor and the land and shore on the base target; under the water or with the term off,
// the plane refines uniformly. The atlas source runs the same plane on the projected-area metric.
TEST_F(CBTScreenSpaceTest, SubmergedSeabedStaysCoarseWhileShorelineRefines)
{
    // The height range of the samples a facet covers bounds its split, so on the shore's ramp the cap at the
    // sample spacing (a leaf's hypotenuse 4 m x sqrt(2)), not the target, stops the facets.
    constexpr float kCoarsen = 8.0f;
    constexpr uint32_t kDepthCap = 17u; // root hypotenuse 1024 x sqrt(2) m, sqrt(2) shorter per level

    const SeabedEdgeScan on = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f},
                                             kSeabedTexels, kDepthCap, SeabedHeightSource::Texture);
    const SeabedEdgeScan under = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {kSeabedWaterYM - 10.0f},
                                                kSeabedTexels, kDepthCap, SeabedHeightSource::Texture);
    const SeabedEdgeScan off = ConvergeSeabed(*m_Device, m_KernelSet, 0.0f, {50.0f},
                                              kSeabedTexels, kDepthCap, SeabedHeightSource::Texture);
    // Refined uniformly from under the surface, then the camera climbs out: the merge side has to
    // coarsen the hidden seabed back, which is what the coarsened MERGE threshold is for.
    const SeabedEdgeScan resurfaced = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {kSeabedWaterYM - 10.0f, 50.0f},
                                                     kSeabedTexels, kDepthCap, SeabedHeightSource::Texture);
    // The same on the projected-area metric, whose merge asks the parent's area: a hidden diamond merges
    // at the coarsened bound, and the land beside it holds the base target.
    const SeabedEdgeScan resurfacedArea = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {kSeabedWaterYM - 10.0f, 50.0f},
                                                         kSeabedTexels, kDepthCap, SeabedHeightSource::Atlas);
    std::printf("[water-plane] on: submerged=%u (max %.1f px) interior=%u [%.1f..%.1f px] "
                "straddling=%u (max %.1f px) land=%u (max %.1f px) | under: submerged max %.1f px | "
                "off: submerged max %.1f px | resurfaced: interior=%u [%.1f..%.1f px] land max %.1f px\n",
                on.Submerged, on.SubmergedMax, on.Interior, on.InteriorMin, on.InteriorMax,
                on.Straddling, on.StraddlingMax, on.Land, on.LandMax, under.SubmergedMax,
                off.SubmergedMax, resurfaced.Interior, resurfaced.InteriorMin, resurfaced.InteriorMax,
                resurfaced.LandMax);

    ASSERT_GT(on.Interior, 16u) << "the deep interior captured too few bisectors to judge";
    ASSERT_GT(on.Straddling, 4u) << "no bisector straddles the shore — the ramp is not where expected";
    ASSERT_GT(on.Land, 16u);
    // Land and the shoreline converge on the pixel target exactly as without the term.
    EXPECT_LE(on.LandMax, kSeabedSplitPx);
    EXPECT_LE(on.StraddlingMax, kSeabedSplitPx);
    // The hidden seabed past the conformity rings stops above the target — the mutation that drops
    // the water term refines it to <= kSeabedSplitPx like the land — and never past the coarse target.
    EXPECT_GT(on.InteriorMin, kSeabedSplitPx);
    EXPECT_LE(on.SubmergedMax, kCoarsen * kSeabedSplitPx);
    // The deep half as a whole is a small fraction of the land half's population: 1/64 of it at
    // the coarse target plus the shoreline's grading rings (the mutation makes the halves equal).
    EXPECT_LE(on.Submerged, on.Land / 4u);
    // A camera under the surface sees the seabed: everything refines to the base target.
    EXPECT_LE(under.SubmergedMax, kSeabedSplitPx);
    // Term disabled (zero coarsen, the default every other test runs with): uniform refinement.
    EXPECT_LE(off.SubmergedMax, kSeabedSplitPx);
    // An ocean with no cover of the camera keeps the seabed its visible depth under the sea level at full detail: a
    // shore depth past the 20 m seabed refines it to the base target.
    const SeabedEdgeScan visible = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f}, kSeabedTexels, kDepthCap,
                                                  SeabedHeightSource::Texture, 0.0f, -1.0f, 25.0f);
    EXPECT_LE(visible.SubmergedMax, kSeabedSplitPx);
    // Resurfacing coarsens the hidden interior back above the target — the mutation that leaves the
    // merge threshold uncoarsened keeps it at the target — without overshooting the coarse one, and
    // leaves the land alone.
    ASSERT_GT(resurfaced.Interior, 16u);
    EXPECT_GT(resurfaced.InteriorMin, kSeabedSplitPx);
    EXPECT_LE(resurfaced.SubmergedMax, kCoarsen * kSeabedSplitPx);
    EXPECT_LE(resurfaced.LandMax, kSeabedSplitPx);
    std::printf("[water-plane] area metric, resurfaced: interior=%u [%.1f..%.1f px] land=%u (max %.1f px)\n",
                resurfacedArea.Interior, resurfacedArea.InteriorMin, resurfacedArea.InteriorMax, resurfacedArea.Land,
                resurfacedArea.LandMax);
    ASSERT_GT(resurfacedArea.Interior, 16u);
    ASSERT_GT(resurfacedArea.Land, 16u);
    EXPECT_GT(resurfacedArea.InteriorMin, kSeabedSplitPx) << "the hidden seabed holds the depth it refined to under water";
    EXPECT_LE(resurfacedArea.SubmergedMax, kCoarsen * kSeabedSplitPx);
    EXPECT_LE(resurfacedArea.LandMax, kSeabedSplitPx);

    // A depth cap far finer than the data (16 m samples, the decode cap), as a paged terrain or an
    // override sets it: a facet smaller than a cell reads a range that shrinks with it (the steepest
    // step times its extent), so the shore's facets stop at the target instead of the cap. Reading the
    // whole cell's range instead drives the ramp's legs down to 2 px.
    const SeabedEdgeScan fineCap = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f},
                                                  64u, kDefaultBaseDepth + kMaxDecodeSubdiv, SeabedHeightSource::Texture);
    std::printf("[water-plane] cap finer than the data: straddling=%u (max %.1f px) land=%u (max %.1f px)\n",
                fineCap.Straddling, fineCap.StraddlingMax, fineCap.Land, fineCap.LandMax);
    ASSERT_GT(fineCap.Straddling, 4u);
    EXPECT_GT(fineCap.StraddlingMax, 2.5f) << "the shore refines to the cap where the cap is finer than the data";
    EXPECT_LE(fineCap.StraddlingMax, kSeabedSplitPx);
    EXPECT_LE(fineCap.LandMax, kSeabedSplitPx);
}

// The water plane follows the view (Ocean::OceanSeabedCover): the eye 50 m over the water looks level along -Z at a
// seabed 20 m under it. A ray to it is 20 / 70 under the water, so past 245 m of eye depth it lies past the faint path
// of 70 m: short of kSeabedNearM it refines to the target, past kSeabedFarM it stays coarser, from either direction,
// with no refraction reach.
TEST_F(CBTScreenSpaceTest, SeabedThatTheWaterShowsFaintlyAlongTheRayStaysCoarse)
{
    constexpr float kCoarsen = 8.0f;
    constexpr uint32_t kDepthCap = 17u;
    constexpr float kFaintPathM = 70.0f;
    const SeabedEdgeScan criterion = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f}, kSeabedTexels,
                                                    kDepthCap, SeabedHeightSource::Texture, kFaintPathM);
    const SeabedEdgeScan area =
        ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {kSeabedWaterYM - 10.0f, 50.0f}, kSeabedTexels, kDepthCap,
                       SeabedHeightSource::Atlas, kFaintPathM);
    for (const SeabedEdgeScan* scan : {&criterion, &area})
    {
        SCOPED_TRACE(scan == &criterion ? "planar criterion" : "area metric, resurfaced");
        std::printf("[water-ray] near=%u (max %.1f px) far=%u (min %.1f px) submerged max %.1f px land max %.1f px\n",
                    scan->Near, scan->NearMax, scan->Far, scan->FarMin, scan->SubmergedMax, scan->LandMax);
        ASSERT_GT(scan->Near, 16u) << "too few leaves short of the bound to judge";
        ASSERT_GT(scan->Far, 8u) << "too few leaves past the bound to judge";
        EXPECT_LE(scan->NearMax, kSeabedSplitPx);
        EXPECT_GT(scan->FarMin, kSeabedSplitPx);
        EXPECT_LE(scan->SubmergedMax, kCoarsen * kSeabedSplitPx);
        EXPECT_LE(scan->LandMax, kSeabedSplitPx);
    }
}

// A refracted read measures its path from the surface of its own fragment, so the faint path counts the refraction
// reach (WaterShore y): with a reach of 0.1, a read reaches the seabed 20 m under the water over less than 17 m of eye
// depth from every fragment, short of the faint path of 70 m, and the whole seabed refines to the target.
TEST_F(CBTScreenSpaceTest, SeabedThatARefractionReadCanReachRefinesAtFullDetail)
{
    constexpr float kCoarsen = 8.0f;
    constexpr uint32_t kDepthCap = 17u;
    constexpr float kFaintPathM = 70.0f;
    constexpr float kReach = 0.1f;
    const SeabedEdgeScan reached = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f}, kSeabedTexels, kDepthCap,
                                                  SeabedHeightSource::Texture, kFaintPathM, -1.0f, kSeabedMarginM,
                                                  kReach);
    std::printf("[water-reach] far=%u (min %.1f px) submerged max %.1f px land max %.1f px\n", reached.Far,
                reached.FarMin, reached.SubmergedMax, reached.LandMax);
    ASSERT_GT(reached.Far, 8u) << "too few leaves past the bound without the reach to judge";
    EXPECT_LE(reached.SubmergedMax, kSeabedSplitPx);
    EXPECT_LE(reached.LandMax, kSeabedSplitPx);
}

// A read lands on a ray of the view (WaterShore z): when the steepest ray drops 0.01 m a meter of eye depth, no ray
// meets the seabed 20 m under the water short of 2 km, past the whole plane, and the seabed that the reach kept at
// full detail stays coarse.
TEST_F(CBTScreenSpaceTest, SeabedThatNoRayOfTheViewReachesStaysCoarse)
{
    constexpr float kCoarsen = 8.0f;
    constexpr uint32_t kDepthCap = 17u;
    constexpr float kFaintPathM = 70.0f;
    constexpr float kReach = 0.1f;
    constexpr float kRayDrop = 0.01f;
    const SeabedEdgeScan unreached =
        ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f}, kSeabedTexels, kDepthCap,
                       SeabedHeightSource::Texture, kFaintPathM, -1.0f, kSeabedMarginM, kReach, kRayDrop);
    std::printf("[water-raydrop] interior=%u (min %.1f px) submerged max %.1f px land max %.1f px\n",
                unreached.Interior, unreached.InteriorMin, unreached.SubmergedMax, unreached.LandMax);
    ASSERT_GT(unreached.Interior, 8u) << "too few interior leaves to judge";
    EXPECT_GT(unreached.InteriorMin, kSeabedSplitPx);
    EXPECT_LE(unreached.SubmergedMax, kCoarsen * kSeabedSplitPx);
    EXPECT_LE(unreached.LandMax, kSeabedSplitPx);
}

// No ray shows the seabed past the ocean's visible depth (WaterShore w): with an opaque depth of 10 m, the seabed 20 m
// under the water stays coarse, though every read can reach it short of the faint path.
TEST_F(CBTScreenSpaceTest, SeabedPastTheOpaqueDepthStaysCoarseOnEveryRay)
{
    constexpr float kCoarsen = 8.0f;
    constexpr uint32_t kDepthCap = 17u;
    constexpr float kFaintPathM = 70.0f;
    constexpr float kReach = 0.1f;
    constexpr float kOpaqueDepthM = 10.0f;
    const SeabedEdgeScan opaque =
        ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f}, kSeabedTexels, kDepthCap,
                       SeabedHeightSource::Texture, kFaintPathM, -1.0f, kSeabedMarginM, kReach, 0.0f, kOpaqueDepthM);
    std::printf("[water-opaque] interior=%u (min %.1f px) submerged max %.1f px land max %.1f px\n", opaque.Interior,
                opaque.InteriorMin, opaque.SubmergedMax, opaque.LandMax);
    ASSERT_GT(opaque.Interior, 8u) << "too few interior leaves to judge";
    EXPECT_GT(opaque.InteriorMin, kSeabedSplitPx);
    EXPECT_LE(opaque.SubmergedMax, kCoarsen * kSeabedSplitPx);
    EXPECT_LE(opaque.LandMax, kSeabedSplitPx);
}

// No fragment of the view reads seabed wholly behind its eye's plane, so it stays coarse wherever it lies: the eye
// 50 m over the water looks level along +Z, away from the seabed half of the plane, whose interior refines coarser.
TEST_F(CBTScreenSpaceTest, SeabedBehindTheEyesPlaneStaysCoarse)
{
    constexpr float kCoarsen = 8.0f;
    constexpr uint32_t kDepthCap = 17u;
    constexpr float kFaintPathM = 70.0f;
    const SeabedEdgeScan behind = ConvergeSeabed(*m_Device, m_KernelSet, kCoarsen, {50.0f}, kSeabedTexels, kDepthCap,
                                                 SeabedHeightSource::Texture, kFaintPathM, 1.0f);
    std::printf("[water-behind] interior=%u (min %.1f px) submerged max %.1f px land max %.1f px\n", behind.Interior,
                behind.InteriorMin, behind.SubmergedMax, behind.LandMax);
    ASSERT_GT(behind.Interior, 8u) << "too few interior leaves to judge";
    EXPECT_GT(behind.InteriorMin, kSeabedSplitPx);
    EXPECT_LE(behind.SubmergedMax, kCoarsen * kSeabedSplitPx);
    EXPECT_LE(behind.LandMax, kSeabedSplitPx);
}

namespace
{
// One cull view of the covered seabed: its eye, the unit axis it looks along, its hidden path (m of eye depth under
// kSeabedWaterYM) and its refraction reach (CBTFrameParams SeabedCover and SeabedRefractionReach).
struct SeabedCoverView
{
    GameEngine::Mathematics::Vector3 Eye;
    GameEngine::Mathematics::Vector3 Axis{0.0f, 0.0f, -1.0f};
    float HiddenPathM = 0.0f;
    float Reach = 0.0f;
};

// The tree of the seabed plane flat at kSeabedOriginYM (20 m under the water at kSeabedWaterYM), converged under the
// top-down camera for the claiming view views[0] and, when given, an extra cull view views[1] with the same frustum,
// each with its own ocean cover under the water's lowest surface at kSeabedWaterYM.
CBTTreeSnapshot ConvergeCoveredSeabed(IDevice& device, CBTKernelSet& kernelSet,
                                      std::initializer_list<SeabedCoverView> views)
{
    constexpr uint32_t kDepthCap = 13u; // 11 m legs: enough leaves on each side of the bound
    CBTInstance instance;
    EXPECT_TRUE(instance.Initialize(device, kernelSet));
    EXPECT_TRUE(instance.InitializeRoots(kDomainPlanar));
    EXPECT_TRUE(instance.GetResources().ProvisionCullViewStreams(static_cast<uint32_t>(views.size())));
    const TextureHandle height = MakeHeightTextureN(device, kSeabedTexels, 0.0f);
    GameEngine::Mathematics::Matrix4x4 viewProj;
    MakeOrthoTopDown(2.0f / kSeabedTerrainM, viewProj.Data());
    CBTFrameParams p = MakeParams(viewProj.Data(), kSeabedTerrainM, kSeabedTerrainM, kSeabedOriginM, kSeabedOriginM,
                                  kSeabedHeightScaleM, kSeabedOriginYM, kSeabedTerrainM, kSeabedTerrainM,
                                  kSeabedSplitPx, kSeabedMergePx);
    p.WaterPlane[0] = kSeabedWaterYM;
    uint32_t view = 0;
    for (const SeabedCoverView& cover : views)
    {
        const GameEngine::Mathematics::Vector4 eye(cover.Eye.x, cover.Eye.y, cover.Eye.z, 1.0f);
        if (view == 0u)
            std::memcpy(p.CameraPos, &eye, sizeof(p.CameraPos));
        else
        {
            p.CullViewProjRel[view - 1u] = viewProj;
            p.CullViewEye[view - 1u] = eye;
        }
        p.SeabedCover[view] = GameEngine::Mathematics::Vector4(cover.Axis.x, cover.Axis.y, cover.Axis.z,
                                                               cover.HiddenPathM);
        p.SeabedRefractionReach[view] = cover.Reach;
        ++view;
    }
    p.CullViewInfo[0] = view - 1u;
    CBTClassifyDesc classify{};
    classify.Mode = kClassifyScreenSpace;
    classify.TargetDepth = kDepthCap;
    for (uint32_t frame = 0; frame < kSeabedFrames; ++frame)
    {
        instance.SetHeightSource(frame, height);
        RunClassify(device, instance, p, classify, frame);
    }
    EXPECT_EQ(instance.ReadValidationErrorCount(), 0u);
    CBTTreeSnapshot snapshot = ReadTreeSnapshot(instance, true);
    device.DestroyTexture(height);
    return snapshot;
}

// OceanSeabedCoverHidesBox on the CPU for the box of the leaf at `slot`: the least eye-depth path under the floor
// kSeabedWaterYM from a surface fragment that can read it, at the box's top and its least and most eye depth; -1 where
// a fragment's ray does not drop.
double ReadPathUnderFloor(const CBTTreeSnapshot& snapshot, uint32_t slot, const SeabedCoverView& view)
{
    double low[3] = {1e30, 1e30, 1e30};
    double high[3] = {-1e30, -1e30, -1e30};
    for (uint32_t corner = 0; corner < 3u; ++corner)
    {
        const GameEngine::Mathematics::WorldPosition w = CornerWorldPosition(snapshot.Vertices[slot], corner);
        const double c[3] = {w.X, w.Y, w.Z};
        for (uint32_t axis = 0; axis < 3u; ++axis)
        {
            low[axis] = std::min(low[axis], c[axis]);
            high[axis] = std::max(high[axis], c[axis]);
        }
    }
    const double floorY = kSeabedWaterYM;
    if (!(high[1] < floorY) || !(view.Eye.y > floorY))
        return -1.0;
    double leastDepth = 1e30;
    double mostDepth = -1e30;
    for (uint32_t corner = 0; corner < 8u; ++corner)
    {
        const double x = (corner & 1u) != 0u ? high[0] : low[0];
        const double y = (corner & 2u) != 0u ? high[1] : low[1];
        const double z = (corner & 4u) != 0u ? high[2] : low[2];
        const double depth = view.Axis.x * (x - view.Eye.x) + view.Axis.y * (y - view.Eye.y) +
                             view.Axis.z * (z - view.Eye.z);
        leastDepth = std::min(leastDepth, depth);
        mostDepth = std::max(mostDepth, depth);
    }
    if (!(leastDepth > 0.0))
        return -1.0;
    const double drop = view.Eye.y - high[1];
    double least = 1e30;
    for (const double depth : {leastDepth, mostDepth})
    {
        const double rise = drop - view.Reach * depth;
        if (!(rise > 0.0))
            return -1.0;
        least = std::min(least, depth - (view.Eye.y - floorY) * depth / rise);
    }
    return least;
}

// The leaves of the stream `drawn` judged by the cover of `view`: a leaf past the hidden path by 0.1% is not in it, and
// a leaf short of it by 0.1% is. Counts both kinds.
struct CoverJudgement
{
    uint32_t Hidden = 0;
    uint32_t Shown = 0;
};
CoverJudgement JudgeStreamByCover(const CBTTreeSnapshot& snapshot, const std::vector<uint32_t>& drawn,
                                  const SeabedCoverView& view)
{
    const std::set<uint32_t> inStream(drawn.begin(), drawn.end());
    CoverJudgement judged;
    for (const uint32_t slot : snapshot.IndicesAll)
    {
        const double path = ReadPathUnderFloor(snapshot, slot, view);
        if (path >= view.HiddenPathM * 1.001)
        {
            ++judged.Hidden;
            EXPECT_EQ(inStream.count(slot), 0u) << "slot " << slot << ": " << path << " m of water hides it";
        }
        else if (path <= view.HiddenPathM * 0.999)
        {
            ++judged.Shown;
            EXPECT_EQ(inStream.count(slot), 1u) << "slot " << slot << ": " << path << " m of water shows it";
        }
    }
    return judged;
}

// The view of the covered-seabed tests: the eye 80 m over the water at the plane's center looks level along -Z at the
// seabed 20 m under the water, with a hidden path of 40 m. A ray to the seabed is 20 / 100 under the water, so the
// seabed past 200 m of eye depth hides.
constexpr float kCoverEyeY = 80.0f;
constexpr float kCoverHiddenPathM = 40.0f;
} // namespace

// The ocean hides the seabed from a view above it (CBTLayout.h SeabedCover): a leaf that lies the hidden path past
// where every ray to it meets the water leaves the view's stream, and a leaf short of it stays. A camera under the
// water, or a view the ocean covers nothing of, draws every leaf.
TEST_F(CBTScreenSpaceTest, SeabedThatTheOceanHidesLeavesTheViewStream)
{
    const SeabedCoverView view{{0.0f, kCoverEyeY, 0.0f}, {0.0f, 0.0f, -1.0f}, kCoverHiddenPathM, 0.0f};
    const CBTTreeSnapshot covered = ConvergeCoveredSeabed(*m_Device, m_KernelSet, {view});
    const CoverJudgement judged = JudgeStreamByCover(covered, covered.IndicesVisible, view);
    std::printf("[seabed-cover] leaves %u, visible %u, hidden past the bound %u, shown short of it %u\n",
                covered.AllCount, covered.VisibleCount, judged.Hidden, judged.Shown);
    ASSERT_GT(judged.Hidden, 16u) << "too few leaves past the bound to judge";
    ASSERT_GT(judged.Shown, 16u) << "too few leaves short of the bound to judge";

    SeabedCoverView underwater = view;
    underwater.Eye.y = kSeabedWaterYM - 5.0f;
    const CBTTreeSnapshot under = ConvergeCoveredSeabed(*m_Device, m_KernelSet, {underwater});
    EXPECT_EQ(under.VisibleCount, under.AllCount) << "a camera under the water sees the whole seabed";
    SeabedCoverView uncovered = view;
    uncovered.HiddenPathM = 0.0f;
    const CBTTreeSnapshot none = ConvergeCoveredSeabed(*m_Device, m_KernelSet, {uncovered});
    EXPECT_EQ(none.VisibleCount, none.AllCount) << "a view the ocean covers nothing of draws every leaf";
}

// The surface's refraction read turns a fragment's ray by up to the view's reach (CBTLayout.h SeabedRefractionReach):
// a leaf that a ray turned that far reads short of the hidden path stays in the stream, though its own rays hide it.
// With a reach of 0.01, the seabed hides from about 220 m of eye depth, not 200 m.
TEST_F(CBTScreenSpaceTest, SeabedThatARefractionReadCanReachStaysInTheViewStream)
{
    const SeabedCoverView view{{0.0f, kCoverEyeY, 0.0f}, {0.0f, 0.0f, -1.0f}, kCoverHiddenPathM, 0.01f};
    const CBTTreeSnapshot covered = ConvergeCoveredSeabed(*m_Device, m_KernelSet, {view});
    const CoverJudgement judged = JudgeStreamByCover(covered, covered.IndicesVisible, view);
    SeabedCoverView noReach = view;
    noReach.Reach = 0.0f;
    uint32_t keptByTheReach = 0;
    for (const uint32_t slot : covered.IndicesVisible)
        keptByTheReach += ReadPathUnderFloor(covered, slot, noReach) >= kCoverHiddenPathM * 1.001 ? 1u : 0u;
    std::printf("[seabed-cover] reach 0.01: hidden %u, shown %u, kept by the reach alone %u\n", judged.Hidden,
                judged.Shown, keptByTheReach);
    ASSERT_GT(judged.Hidden, 16u) << "too few leaves past the bound to judge";
    EXPECT_GT(keptByTheReach, 16u) << "the reach keeps no leaf that the view's own rays hide";
}

// Each cull view tests the seabed from its own eye (CBTLayout.h CullViewEye): an extra view 300 m along +Z of the
// claiming view, looking the same way, hides the seabed from 100 m in front of the claiming eye, which shows it.
TEST_F(CBTScreenSpaceTest, AnExtraCullViewCullsTheSeabedByItsOwnEye)
{
    const SeabedCoverView claiming{{0.0f, kCoverEyeY, 0.0f}, {0.0f, 0.0f, -1.0f}, kCoverHiddenPathM, 0.0f};
    const SeabedCoverView extra{{0.0f, kCoverEyeY, 300.0f}, {0.0f, 0.0f, -1.0f}, kCoverHiddenPathM, 0.0f};
    const CBTTreeSnapshot covered = ConvergeCoveredSeabed(*m_Device, m_KernelSet, {claiming, extra});
    const CoverJudgement first = JudgeStreamByCover(covered, covered.IndicesVisible, claiming);
    const CoverJudgement second = JudgeStreamByCover(covered, covered.IndicesCullViews[0], extra);
    uint32_t hiddenFromTheExtraEyeOnly = 0;
    for (const uint32_t slot : covered.IndicesAll)
        hiddenFromTheExtraEyeOnly += ReadPathUnderFloor(covered, slot, extra) >= kCoverHiddenPathM * 1.001 &&
                                             ReadPathUnderFloor(covered, slot, claiming) <= kCoverHiddenPathM * 0.999
                                         ? 1u
                                         : 0u;
    std::printf("[seabed-cover] claiming hidden %u shown %u, extra hidden %u shown %u, hidden from the extra eye only "
                "%u\n",
                first.Hidden, first.Shown, second.Hidden, second.Shown, hiddenFromTheExtraEyeOnly);
    EXPECT_GT(hiddenFromTheExtraEyeOnly, 16u) << "the two eyes judge too few leaves apart to tell them apart";
}
