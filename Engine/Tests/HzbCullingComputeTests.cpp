// GPU-executed tests for hzb_culling.comp (R2.1 P2): dispatch the two-phase
// occlusion cull through the real pipeline over a synthetic scene + HZB and
// verify the visibility output, the prevVisible history rewrite (design §5-A2),
// and the per-slice stats against CPU expectations.
//
//   Mode 1 (phase A): visibility = frustum ∧ prevVisible (prevVisible read-only).
//   Mode 2 (phase B): draws only what A didn't (h ∧ ¬(f ∧ prevVisibleOld)) and
//                     rewrites prevVisible = h (occluded persistents DROP,
//                     revealed instances RECOVER, near-plane crossings force
//                     visible).
//
// The synthetic HZB is a uniform reverse-Z depth so the discriminator is each
// instance's distance (its nearest NDC depth vs the occluder depth) — a clean,
// deterministic exercise of the occlusion comparison; the pyramid MIN reduction
// itself is covered by HzbBuildComputeTests.

#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/CullingStrategy.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "Mathematics/Geometry.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/VectorOps.h"
#include "Mathematics/WorldPosition.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "ECSModules/Rendering/SkeletonStore.h"

#include "SharedHeadlessDevice.h"

#include <cmath>
#include <cstring>
#include <numbers>
#include <optional>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

// Mirrors GPUCulling.cpp's HzbCullPC.
struct HzbCullPC
{
    uint32_t instanceCount;
    uint32_t sliceOffset;
    uint32_t collectStats;
};

// Mirrors hzb_culling.comp's OcclusionStatsBuffer / GPUCullingPipeline::OcclusionStats.
struct OcclusionStats
{
    uint32_t frustumPassed;
    uint32_t hzbCulled;
    uint32_t recovered;
    uint32_t prevVisibleNew;
};

constexpr uint32_t kHzbModePhaseA = 1u;
constexpr uint32_t kHzbModePhaseB = 2u;

constexpr uint32_t kHzbWidth = 8u;
constexpr uint32_t kHzbHeight = 8u;

// Reverse-Z occluder depth seeded uniformly into the synthetic HZB. Instances
// whose nearest NDC depth is >= this are "in front" (visible); < this are
// occluded. Chosen to cleanly separate the near (viewZ≈3) and far (viewZ≈50)
// instances below.
constexpr float kOccluderDepth = 0.02f;

// Half width and half height of the orthographic test view, in world units.
constexpr float kOrthographicHalfExtent = 10.0f;

enum class CullProjection
{
    Perspective,
    Orthographic,
};

struct CullResult
{
    std::vector<uint32_t> visibility;
    std::vector<uint32_t> prevVisible;
    OcclusionStats stats{};
};

// A culled view other than the identity view: matrices relative to the origin of its sector.
struct CullView
{
    Mathematics::Matrix4x4 View;
    Mathematics::Matrix4x4 Proj;
    Mathematics::Matrix4x4 ViewProj;
    Vector3 Forward;
};

// The 300 km edge row of the large-world window (scene S3b300): the eye at (300000, h, -299016) looks
// along +Z, pitched 10 degrees down, vertical field of view 60 degrees, aspect 955/524. Sphere i is
// 5 cm wide, 8 + 0.25 i m ahead at the eye height; its signed distance to the right plane is
// -0.025 + (i - 20) * 0.002 m.
constexpr double kEdgeRowEyeX = 300000.0;
constexpr double kEdgeRowEyeZ = -299016.0;
constexpr double kEdgeRowHeight = 3.5;
constexpr double kEdgeRowPitchRadians = 10.0 * std::numbers::pi / 180.0;
constexpr double kEdgeRowTanHalfFovY = 0.57735026918962576; // tan(30 degrees)
constexpr double kEdgeRowAspect = 955.0 / 524.0;
constexpr uint32_t kEdgeRowCount = 41u;
constexpr float kEdgeRowScale = 0.05f;

CullView MakeEdgeRowView(double eyeHeight, Mathematics::Vector3Int& outOriginSector)
{
    const Vector3 forward(0.0f, static_cast<float>(-std::sin(kEdgeRowPitchRadians)),
                          static_cast<float>(std::cos(kEdgeRowPitchRadians)));
    const float fovY = static_cast<float>(2.0 * std::atan(kEdgeRowTanHalfFovY));
    const Mathematics::Matrix4x4 view =
        Mathematics::MakeLookAtLH(Vector3(0.0f, 0.0f, 0.0f), forward, Vector3(0.0f, 1.0f, 0.0f));
    const Mathematics::Matrix4x4 proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(
        fovY, static_cast<float>(kEdgeRowAspect), 0.1f, 1000.0f);
    const Mathematics::WorldPosition eye{kEdgeRowEyeX, eyeHeight, kEdgeRowEyeZ};
    CullView out{};
    out.Proj = proj;
    out.Forward = forward;
    int32 sector[4]{};
    Engine::Renderer::ComputeRebasedView(view, proj, proj * view, eye, out.View, out.ViewProj, sector);
    outOriginSector = Mathematics::Vector3Int{sector[0], sector[1], sector[2]};
    return out;
}

// Each center is split from its double world position into a sector and a local point, as extraction
// splits a WorldTransform (SectorLocalMatrix). The radius is the primitive sphere's box radius times
// the scale, as extraction sets it.
std::vector<GPUInstance> MakeEdgeRowAt300Km()
{
    const double tanHalfFovX = kEdgeRowTanHalfFovY * kEdgeRowAspect;
    const double planeNormalLength = std::sqrt(1.0 + tanHalfFovX * tanHalfFovX);
    const double sphereRadius = 0.5 * kEdgeRowScale;
    std::vector<GPUInstance> row;
    for (uint32_t i = 0; i < kEdgeRowCount; ++i)
    {
        const double ahead = 8.0 + 0.25 * i;
        const double signedDistance = -sphereRadius + (static_cast<double>(i) - 20.0) * 0.002;
        const double viewDepth = ahead * std::cos(kEdgeRowPitchRadians);
        const double right = tanHalfFovX * viewDepth - signedDistance * planeNormalLength;
        const Mathematics::WorldPosition center{kEdgeRowEyeX + right, kEdgeRowHeight, kEdgeRowEyeZ + ahead};
        Mathematics::Vector3Int sector;
        GPUInstance inst{};
        center.ToSector(sector, inst.boundingCenter);
        PackSector(sector.x, sector.y, sector.z, inst.sectorPacked[0], inst.sectorPacked[1]);
        inst.boundingRadius = Mathematics::BoundingBox{}.Radius() * kEdgeRowScale;
        row.push_back(inst);
    }
    return row;
}

class HzbCullingComputeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/hzb_culling.shaderpkg", ShaderSourceKind::SpirV, pkg, &err))
            FAIL() << "hzb_culling.shaderpkg not available: " << err;
        auto itCs = pkg.stageBytes.find("cs");
        ASSERT_NE(itCs, pkg.stageBytes.end());

        m_Layout = MakeLayout();
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(itCs->second);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.PushConstants.Size = sizeof(HzbCullPC);
        cd.PushConstants.StageMask = kShaderStageCompute;
        cd.DebugName = "HzbCullTest";
        const auto id = m_Device->InternComputePipeline(cd);
        m_Pipeline = m_Device->GetOrCreateComputePipeline(id);
        ASSERT_TRUE(m_Pipeline.IsValid());

        m_Sampler = m_Device->CreateSampler(SamplerDesc::PointClamp("HzbCullTestSampler"));
        ASSERT_TRUE(m_Sampler.IsValid());
    }

    void TearDown() override
    {
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        for (TextureHandle& t : m_Textures)
            if (t.IsValid())
                m_Device->DestroyTexture(t);
        for (BufferHandle& b : m_Buffers)
            if (b.IsValid())
                m_Device->DestroyBuffer(b);
        if (m_Device)
            m_Device->Shutdown();
    }

    static DescriptorSetLayoutDesc MakeLayout()
    {
        DescriptorSetLayoutDesc layout{};
        layout.debugName = "HzbCullTest_SetLayout";
        auto addStorage = [&](uint32_t binding)
        {
            DescriptorBinding b{};
            b.binding = binding;
            b.type = DescriptorType::StorageBuffer;
            b.count = 1;
            b.shaderStages = kShaderStageCompute;
            layout.bindings.push_back(b);
        };
        addStorage(0);
        addStorage(1);
        addStorage(2);
        addStorage(3);
        DescriptorBinding hzb{};
        hzb.binding = 4;
        hzb.type = DescriptorType::CombinedImageSampler;
        hzb.count = 1;
        hzb.shaderStages = kShaderStageCompute;
        layout.bindings.push_back(hzb);
        addStorage(5);
        addStorage(6);
        return layout;
    }

    BufferHandle MakeHostBuffer(size_t bytes, const char* name)
    {
        BufferDesc d{};
        d.size = std::max<size_t>(bytes, 16);
        d.usage = static_cast<uint32_t>(BufferUsage::Storage) |
                  static_cast<uint32_t>(BufferUsage::TransferDst);
        // Readback, not Upload: the test seeds these once and then reads the
        // dispatch results back, and Readback is the class that asks for a
        // host-cached type rather than a write-combined one.
        d.memoryUsage = BufferMemoryUsage::Readback;
        d.debugName = name;
        BufferHandle h = m_Device->CreateBuffer(d);
        m_Buffers.push_back(h);
        return h;
    }

    template <typename T>
    void Write(BufferHandle h, const std::vector<T>& data)
    {
        void* mapped = m_Device->MapBuffer(h);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(mapped, data.data(), data.size() * sizeof(T));
        m_Device->UnmapBuffer(h);
    }

    void WriteOne(BufferHandle h, const GPUCullingData& cd)
    {
        void* mapped = m_Device->MapBuffer(h);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(mapped, &cd, sizeof(cd));
        m_Device->UnmapBuffer(h);
    }

    template <typename T>
    std::vector<T> Read(BufferHandle h, size_t count)
    {
        std::vector<T> out(count);
        void* mapped = m_Device->MapBuffer(h);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(out.data(), mapped, count * sizeof(T));
        m_Device->UnmapBuffer(h);
        return out;
    }

    // 8x8 R32F, single mip, uniform depth. Left in ShaderResource layout.
    TextureHandle MakeHzb(float depth)
    {
        return UploadHzb(std::vector<float>(kHzbWidth * kHzbHeight, depth));
    }

    // 8x8 R32F, single mip: the central 2x2 texels at depth, the far plane (0) elsewhere.
    TextureHandle MakeCentralOccluderHzb(float depth)
    {
        std::vector<float> texels(kHzbWidth * kHzbHeight, 0.0f);
        for (uint32_t y = kHzbHeight / 2u - 1u; y <= kHzbHeight / 2u; ++y)
            for (uint32_t x = kHzbWidth / 2u - 1u; x <= kHzbWidth / 2u; ++x)
                texels[y * kHzbWidth + x] = depth;
        return UploadHzb(texels);
    }

    TextureHandle UploadHzb(const std::vector<float>& texels)
    {
        TextureDesc td{};
        td.width = kHzbWidth;
        td.height = kHzbHeight;
        td.depth = 1u;
        td.mipLevels = 1u;
        td.arrayLayers = 1u;
        td.sampleCount = 1u;
        td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) |
                   static_cast<uint32_t>(TextureUsage::TransferDst);
        td.debugName = "HzbCullTest.HZB";
        TextureHandle tex = m_Device->CreateTexture(td);
        m_Textures.push_back(tex);

        BufferDesc ud{};
        ud.size = texels.size() * sizeof(float);
        ud.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
        ud.memoryUsage = BufferMemoryUsage::Upload;
        ud.debugName = "HzbCullTest.HzbUpload";
        BufferHandle upload = m_Device->CreateBuffer(ud);
        m_Buffers.push_back(upload);
        void* mapped = m_Device->MapBuffer(upload);
        std::memcpy(mapped, texels.data(), ud.size);
        m_Device->UnmapBuffer(upload);

        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->CopyBufferToTextureSubresource(upload, tex, 0u, 0u, kHzbWidth, kHzbHeight);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest,
                                                          ResourceState::ShaderResource));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        return tex;
    }

    // A centered instance at (0,0,viewZ) with the given world radius.
    static GPUInstance MakeInstance(float viewZ, float radius)
    {
        GPUInstance inst{};
        inst.boundingCenter = Vector3(0.0f, 0.0f, viewZ);
        inst.boundingRadius = radius;
        return inst;
    }

    // Reverse-Z perspective culling data; identity view so world == view.
    static GPUCullingData MakeCullingData(uint32_t instanceCount, uint32_t mode,
                                          float margin0 = 1.0f)
    {
        constexpr float kNear = 0.1f, kFar = 100.0f;
        GPUCullingData cd{};
        cd.viewMatrix = Mathematics::Matrix4x4::Identity();
        cd.projMatrix = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f /*60°*/, 1.0f, kNear, kFar);
        cd.viewProjMatrix = cd.projMatrix; // view is identity
        GPUCullingUtils::ExtractFrustumPlanes(cd.viewProjMatrix, &cd.frustumPlanes[0][0]);
        cd.originSector = Mathematics::Vector3Int{0, 0, 0};
        cd.cameraForward = Vector3(0.0f, 0.0f, 1.0f);
        cd.nearPlane = kNear;
        cd.farPlane = kFar;
        cd.firstInstance = 0u;
        cd.instanceCount = instanceCount;
        cd.passFlags = 0u;
        cd.cullMargins[0] = margin0;
        for (uint32_t m = 1; m < 4u; ++m)
            cd.cullMargins[m] = 1.0f;
        cd.hzbMode = mode;
        cd.hzbMipCount = 1u;
        return cd;
    }

    CullResult RunCull(uint32_t mode, const std::vector<GPUInstance>& instances,
                       const std::vector<uint32_t>& prevVisibleSeed, TextureHandle hzb,
                       float margin0 = 1.0f, uint32_t layerMask = 0xFFFFFFFFu,
                       uint32_t passFlags = 0u, const std::vector<float>& deformationMargins = {0.0f},
                       CullProjection projection = CullProjection::Perspective)
    {
        const uint32_t n = static_cast<uint32_t>(instances.size());

        BufferHandle instanceBuf = MakeHostBuffer(n * sizeof(GPUInstance), "HzbCull.Instances");
        Write(instanceBuf, instances);

        GPUCullingData cd = MakeCullingData(n, mode, margin0);
        if (projection == CullProjection::Orthographic)
        {
            const float halfExtent = kOrthographicHalfExtent;
            cd.projMatrix = Mathematics::MakeOrthographicLH_ZO_ReverseZ(-halfExtent, halfExtent, -halfExtent, halfExtent,
                                                                        cd.nearPlane, cd.farPlane);
            cd.viewProjMatrix = cd.projMatrix;
            GPUCullingUtils::ExtractFrustumPlanes(cd.viewProjMatrix, &cd.frustumPlanes[0][0]);
        }
        cd.renderLayerMask = layerMask;
        cd.passFlags = passFlags;
        cd.originSector = m_OriginSector;
        if (m_View)
        {
            cd.viewMatrix = m_View->View;
            cd.projMatrix = m_View->Proj;
            cd.viewProjMatrix = m_View->ViewProj;
            GPUCullingUtils::ExtractFrustumPlanes(cd.viewProjMatrix, &cd.frustumPlanes[0][0]);
            cd.cameraForward = m_View->Forward;
        }
        BufferHandle cullingBuf = MakeHostBuffer(sizeof(GPUCullingData), "HzbCull.CullingData");
        WriteOne(cullingBuf, cd);

        BufferHandle visBuf = MakeHostBuffer(n * sizeof(uint32_t), "HzbCull.Visibility");
        Write(visBuf, std::vector<uint32_t>(n, 0xDEADBEEFu));

        BufferHandle prevBuf = MakeHostBuffer(n * sizeof(uint32_t), "HzbCull.PrevVisible");
        Write(prevBuf, prevVisibleSeed);

        BufferHandle statsBuf = MakeHostBuffer(sizeof(OcclusionStats), "HzbCull.Stats");
        Write(statsBuf, std::vector<uint32_t>{0u, 0u, 0u, 0u});

        const size_t marginBytes = deformationMargins.size() * sizeof(float);
        BufferHandle marginBuf = MakeHostBuffer(marginBytes, "HzbCull.DeformationMargins");
        Write(marginBuf, deformationMargins);

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "HzbCullTest.DS";
        DescriptorSetHandle ds = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, instanceBuf, 0, n * sizeof(GPUInstance));
        m_Device->UpdateStorageBufferBinding(ds, 1, cullingBuf, 0, sizeof(GPUCullingData));
        m_Device->UpdateStorageBufferBinding(ds, 2, visBuf, 0, n * sizeof(uint32_t));
        m_Device->UpdateStorageBufferBinding(ds, 3, prevBuf, 0, n * sizeof(uint32_t));
        m_Device->UpdateCombinedImageSamplerBinding(ds, 4, hzb, m_Sampler);
        m_Device->UpdateStorageBufferBinding(ds, 5, statsBuf, 0, sizeof(OcclusionStats));
        m_Device->UpdateStorageBufferBinding(ds, 6, marginBuf, 0, marginBytes);

        HzbCullPC pc{};
        pc.instanceCount = n;
        pc.sliceOffset = 0u;
        pc.collectStats = m_CollectStats ? 1u : 0u;

        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->SetPushConstants(pc);
        cl->Dispatch((n + 63u) / 64u, 1, 1);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();

        CullResult r;
        r.visibility = Read<uint32_t>(visBuf, n);
        r.prevVisible = Read<uint32_t>(prevBuf, n);
        const auto s = Read<uint32_t>(statsBuf, 4);
        r.stats = {s[0], s[1], s[2], s[3]};
        return r;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    SamplerHandle m_Sampler{};
    std::vector<TextureHandle> m_Textures;
    std::vector<BufferHandle> m_Buffers;
    // The render origin sector of the culled view. The kernel composes each center against it.
    Mathematics::Vector3Int m_OriginSector{0, 0, 0};
    // The culled view; unset is the identity view of MakeCullingData.
    std::optional<CullView> m_View;
    bool m_CollectStats = true;
};

// Phase B (mode 2): the full §5-A2 rule end to end.
//   inst0 far  + prevVisible=1  -> occluded persistent DROPS       (vis 0, prev 0)
//   inst1 near + prevVisible=0  -> revealed RECOVERS this frame     (vis 1, prev 1)
//   inst2 near + prevVisible=1  -> already drawn in A, no re-draw   (vis 0, prev 1)
//   inst3 near-plane crossing   -> forced visible, recovers         (vis 1, prev 1)
TEST_F(HzbCullingComputeTest, PhaseBAppliesCorrectedPrevVisibleRule)
{
    TextureHandle hzb = MakeHzb(kOccluderDepth);

    const std::vector<GPUInstance> instances = {
        MakeInstance(/*viewZ=*/50.0f, /*radius=*/1.0f), // occluded (far behind occluder)
        MakeInstance(/*viewZ=*/3.0f, /*radius=*/1.0f),  // in front of occluder
        MakeInstance(/*viewZ=*/3.0f, /*radius=*/1.0f),  // in front of occluder
        MakeInstance(/*viewZ=*/0.5f, /*radius=*/1.0f),  // crosses the near plane
    };
    const std::vector<uint32_t> prevSeed = {1u, 0u, 1u, 0u};

    const CullResult r = RunCull(kHzbModePhaseB, instances, prevSeed, hzb);

    EXPECT_EQ(r.visibility[0], 0u) << "occluded persistent must not draw in phase B";
    EXPECT_EQ(r.visibility[1], 1u) << "revealed instance must recover this frame";
    EXPECT_EQ(r.visibility[2], 0u) << "instance already drawn in phase A must not re-draw";
    EXPECT_EQ(r.visibility[3], 1u) << "near-plane crossing must be forced visible + recovered";

    EXPECT_EQ(r.prevVisible[0], 0u) << "§5-A2: occluded persistent DROPS out of prevVisible";
    EXPECT_EQ(r.prevVisible[1], 1u);
    EXPECT_EQ(r.prevVisible[2], 1u);
    EXPECT_EQ(r.prevVisible[3], 1u);

    EXPECT_EQ(r.stats.frustumPassed, 4u);
    EXPECT_EQ(r.stats.hzbCulled, 1u);      // inst0
    EXPECT_EQ(r.stats.recovered, 2u);      // inst1, inst3
    EXPECT_EQ(r.stats.prevVisibleNew, 3u); // inst1, inst2, inst3 (h == true)

    m_CollectStats = false;
    const CullResult unread = RunCull(kHzbModePhaseB, instances, prevSeed, hzb);
    EXPECT_EQ(unread.visibility, r.visibility);
    EXPECT_EQ(unread.prevVisible, r.prevVisible);
    EXPECT_EQ(unread.stats.frustumPassed, 0u);
    EXPECT_EQ(unread.stats.hzbCulled, 0u);
    EXPECT_EQ(unread.stats.recovered, 0u);
    EXPECT_EQ(unread.stats.prevVisibleNew, 0u);
}

// Phase B tests a drawn instance at its draw radius. Here the rigid sphere is occluded
// at 1.05 and an unclassified mesh keeps the view margin, clearing the occluder.
//
// Geometry (near=0.1, far=100, occluder depth 0.02 ⇔ viewZ≈4.77):
//   inst0 viewZ=6, r=1: margin 2 nearest z=4 → ndc≈0.0240 ≥ 0.02 (visible).
//   inst1 viewZ=6, r=1, rigid: margin 1.05 nearest z=4.95 → ndc≈0.0192 < 0.02 (occluded).
//   inst2 viewZ=50, r=1: occluded even with margin (nearest z=48 → ndc≈0.0011).
TEST_F(HzbCullingComputeTest, PhaseBOcclusionTestUsesTheDrawRadius)
{
    TextureHandle hzb = MakeHzb(kOccluderDepth);

    std::vector<GPUInstance> instances = {
        MakeInstance(/*viewZ=*/6.0f, /*radius=*/1.0f),
        MakeInstance(/*viewZ=*/6.0f, /*radius=*/1.0f),
        MakeInstance(/*viewZ=*/50.0f, /*radius=*/1.0f),
    };
    instances[1].flags = kInstanceFlagRigidBounds;
    const std::vector<uint32_t> prevSeed = {0u, 0u, 0u};

    const CullResult r = RunCull(kHzbModePhaseB, instances, prevSeed, hzb, /*margin0=*/2.0f);

    EXPECT_EQ(r.visibility, (std::vector<uint32_t>{1u, 0u, 0u}))
        << "the margined sphere clears the occluder; the rigid sphere and the deep one do not";
    EXPECT_EQ(r.prevVisible, (std::vector<uint32_t>{1u, 0u, 0u}));

    EXPECT_EQ(r.stats.frustumPassed, 3u);
    EXPECT_EQ(r.stats.hzbCulled, 2u);
    EXPECT_EQ(r.stats.recovered, 1u);
    EXPECT_EQ(r.stats.prevVisibleNew, 1u);
}

TEST_F(HzbCullingComputeTest, BoundedMotionNeedsThePositiveEnvelopeBeforeTightening)
{
    // The wall at z=4.77 hides a radius of 1.05 * (1 + 0.2) at z=6.15.
    // A larger sway reaches the viewer's side. A missing margin must retain the original safety factor.
    std::vector<GPUInstance> instances(5u, MakeInstance(6.15f, 1.0f));
    for (GPUInstance& instance : instances)
    {
        instance.transform = Mathematics::Matrix4x4::Identity();
        instance.flags = kInstanceFlagBoundedMotion;
    }
    instances[1].materialIndex = 1u;
    instances[2].materialIndex = 2u;
    instances[3].materialIndex = 3u;
    instances[4].flags = 0u;
    const std::vector<float> margins{0.2f, 0.5f, 0.0f};
    const std::vector<uint32_t> hidden(instances.size(), 0u);
    const auto result = RunCull(kHzbModePhaseB, instances, hidden, MakeHzb(kOccluderDepth),
                                kCullMarginConservative, 0xFFFFFFFFu, 0u, margins);
    EXPECT_EQ(result.visibility, (std::vector<uint32_t>{0u, 1u, 1u, 1u, 1u}));
    EXPECT_EQ(result.prevVisible, result.visibility);
    EXPECT_EQ(result.stats.hzbCulled, 1u);
}

TEST_F(HzbCullingComputeTest, BoundedMotionKeepsCameraHistoryAndTheShadowMargin)
{
    // The center is 0.25 m past the right plane. The 0.2 m expanded sphere
    // reaches the plane only with the 1.5 margin used for history and shadows.
    constexpr float kViewZ = 3.0f;
    constexpr float kHalfFov = 1.0472f * 0.5f;
    GPUInstance instance = MakeInstance(kViewZ, 0.1f);
    instance.transform = Mathematics::Matrix4x4::Identity();
    instance.flags = kInstanceFlagBoundedMotion | kInstanceFlagCastsShadows;
    instance.boundingCenter.x = kViewZ * std::tan(kHalfFov) + 0.25f / std::cos(kHalfFov);
    const auto hzb = MakeHzb(0.0f);
    const auto cull = [&](uint32_t mode, uint32_t previous, uint32_t pass)
    {
        return RunCull(mode, {instance}, {previous}, hzb, kCullMarginConservative, 0xFFFFFFFFu, pass, {0.1f});
    };
    const auto a = cull(kHzbModePhaseA, 1u, 0u);
    const auto b = cull(kHzbModePhaseB, 0u, 0u);
    EXPECT_EQ(a.visibility, (std::vector<uint32_t>{2u}));
    EXPECT_EQ(b.visibility, a.visibility);
    EXPECT_EQ(b.prevVisible, (std::vector<uint32_t>{1u}));
    EXPECT_EQ(cull(kHzbModePhaseB, 0u, kCullPassShadowDispatch).visibility, (std::vector<uint32_t>{1u}));
}

TEST_F(HzbCullingComputeTest, BothPhasesKeepRigidBoundsInHistoryBeyondTheDrawMargin)
{
    constexpr float kViewZ = 3.0f;
    constexpr float kHalfFov = 1.0472f * 0.5f;
    std::vector<GPUInstance> instances(3u, MakeInstance(kViewZ, 0.1f));
    for (auto& instance : instances)
        instance.boundingCenter.x = kViewZ * std::tan(kHalfFov) + 0.125f / std::cos(kHalfFov);
    instances[0].flags = kInstanceFlagRigidBounds;
    instances[1].flags = kInstanceFlagRigidBounds;
    instances[1].boundingCenter.x = kViewZ * std::tan(kHalfFov) + 0.102f / std::cos(kHalfFov);
    const auto hzb = MakeHzb(0.0f);
    const auto a = RunCull(kHzbModePhaseA, instances, {1u, 1u, 1u}, hzb, kCullMarginConservative);
    const auto b = RunCull(kHzbModePhaseB, instances, {0u, 0u, 0u}, hzb, kCullMarginConservative);
    // The outer rigid sphere still participates in the next frame's HZB and LOD history.
    const std::vector<uint32_t> expected{2u, 1u, 1u};
    EXPECT_EQ(a.visibility, expected);
    EXPECT_EQ(b.visibility, expected);
    EXPECT_EQ(b.prevVisible, (std::vector<uint32_t>{1u, 1u, 1u}));
}

// A rigid sphere in the LOD-only band tests occlusion with the view margin, so its level and fade
// stay current behind an occluder that hides only its draw sphere. The occluder depth 0.0338 lies
// between the nearest depths of the 1.5 sphere (0.0341) and the 1.05 sphere (0.0336).
TEST_F(HzbCullingComputeTest, LodOnlyBandTestsOcclusionWithTheViewMargin)
{
    constexpr float kViewZ = 3.0f;
    constexpr float kHalfFov = 1.0472f * 0.5f;
    GPUInstance instance = MakeInstance(kViewZ, 0.1f);
    instance.boundingCenter.x = kViewZ * std::tan(kHalfFov) + 0.125f / std::cos(kHalfFov);
    instance.flags = kInstanceFlagRigidBounds;
    const CullResult b = RunCull(kHzbModePhaseB, {instance}, {0u}, MakeHzb(0.0338f), kCullMarginConservative);
    EXPECT_EQ(b.visibility, (std::vector<uint32_t>{2u}));
    EXPECT_EQ(b.prevVisible, (std::vector<uint32_t>{1u}));
}

// The deformation margin reaches both phases the way it reaches the frustum
// cull: material 0 deforms, material 1 does not. Four spheres sit 0.75 past the
// right plane at viewZ 3 with radius 0.1 and a view cull margin of 1.5; only the
// deforming ones whose largest axis scale carries 1.5 x (R + envelope x scale)
// across the plane come back. One of those is yawed 45 degrees with the scale
// (3, 0.5, 1): its columns are 3, 0.5 and 1 long, its rows at most 2.24, so it
// comes back only when the axis scale is read from the columns. Phase A would
// otherwise drop them before the HZB is built and phase B would never recover
// them; phase B also tests occlusion with the widened sphere.
TEST_F(HzbCullingComputeTest, DeformationMarginWidensTheSphereInBothPhases)
{
    constexpr float kViewZ = 3.0f;
    constexpr float kOutside = 0.75f;
    constexpr float kViewMargin = 1.5f;
    const float halfFov = 1.0472f * 0.5f;
    const float x = kViewZ * std::tan(halfFov) + kOutside / std::cos(halfFov);
    struct Placement
    {
        uint32_t material;
        Vector3 scale;
        float yawRadians;
    };
    const Placement placements[] = {{0u, Vector3(3.0f, 1.0f, 1.5f), 0.0f},
                                    {0u, Vector3(1.0f, 1.0f, 0.5f), 0.0f},
                                    {1u, Vector3(3.0f, 1.0f, 1.5f), 0.0f},
                                    {0u, Vector3(3.0f, 0.5f, 1.0f), 0.25f * Mathematics::Pi}};
    std::vector<GPUInstance> instances;
    for (const Placement& p : placements)
    {
        GPUInstance inst = MakeInstance(kViewZ, 0.1f);
        inst.boundingCenter.x = x;
        inst.materialIndex = p.material;
        // Columns: the yawed basis vectors scaled per axis.
        const float c = std::cos(p.yawRadians);
        const float s = std::sin(p.yawRadians);
        inst.transform = Mathematics::Matrix4x4::Identity();
        inst.transform.Data()[0] = p.scale.x * c;
        inst.transform.Data()[2] = -p.scale.x * s;
        inst.transform.Data()[5] = p.scale.y;
        inst.transform.Data()[8] = p.scale.z * s;
        inst.transform.Data()[10] = p.scale.z * c;
        instances.push_back(inst);
    }
    // 1.5 x (0.1 + 0.15 x 3) = 0.825 reaches the plane. 1.5 x (0.1 + 0.15) =
    // 0.375 and the undeclared 0.15 do not; neither do 1.5 x 0.1 + 0.15 x 3 = 0.60
    // (the margin added after the view's multiplier) and 1.5 x (0.1 + 0.15 x 2.24)
    // = 0.65 (the axis scale read from the rows).
    const std::vector<float> margins = {0.15f, 0.0f};
    const TextureHandle hzb = MakeHzb(kOccluderDepth);
    const std::vector<uint32_t> allVisible(instances.size(), 1u);
    const std::vector<uint32_t> noneVisible(instances.size(), 0u);

    const CullResult aBefore =
        RunCull(kHzbModePhaseA, instances, allVisible, MakeHzb(0.0f), kViewMargin);
    const CullResult a = RunCull(kHzbModePhaseA, instances, allVisible, MakeHzb(0.0f), kViewMargin,
                                 0xFFFFFFFFu, 0u, margins);
    const CullResult b =
        RunCull(kHzbModePhaseB, instances, noneVisible, hzb, kViewMargin, 0xFFFFFFFFu, 0u, margins);

    EXPECT_EQ(aBefore.visibility, (std::vector<uint32_t>{0u, 0u, 0u, 0u}));
    EXPECT_EQ(a.visibility, (std::vector<uint32_t>{1u, 0u, 0u, 1u}));
    EXPECT_EQ(b.visibility, (std::vector<uint32_t>{1u, 0u, 0u, 1u}));
    EXPECT_EQ(b.prevVisible, (std::vector<uint32_t>{1u, 0u, 0u, 1u}));
}

// Phase A (mode 1): visibility = frustum ∧ prevVisible, prevVisible untouched.
TEST_F(HzbCullingComputeTest, LowerGeometryRemainsVisibleAcrossFormerFrustumBoundary)
{
    Mesh mesh;
    mesh.Vertices.resize(3);
    mesh.Vertices[0].Position[0] = -0.1f;
    mesh.Vertices[0].Position[1] = -0.1f;
    mesh.Vertices[1].Position[0] = 0.1f;
    mesh.Vertices[1].Position[1] = -0.1f;
    mesh.Vertices[2].Position[1] = 0.1f;
    mesh.Indices = {0, 1, 2};
    for (int axis = 0; axis < 3; ++axis) {
        mesh.MinBounds[axis] = -0.1f;
        mesh.MaxBounds[axis] = 0.1f;
    }
    mesh.ExtraLODs = {{0, 1, 2}};
    mesh.ExtraLODVertices = {mesh.Vertices};
    mesh.ExtraLODVertices[0][0].Position[0] = -3.0f;
    const auto geometry = ResolveMeshLODGeometry(mesh);
    ASSERT_EQ(geometry.LevelCount, 2u);
    GPUInstance old = MakeInstance(5.0f, geometry.ReferenceBounds.Radius());
    old.boundingCenter.x = 5.0f;
    GPUInstance corrected = old;
    corrected.boundingRadius = geometry.Bounds.Radius();
    // At z=5 the right frustum edge is x≈2.89. LOD0's small box is
    // outside, but the lower level reaches x=2 and must remain a candidate.
    const auto result = RunCull(kHzbModePhaseA, {old, corrected}, {1u, 1u}, MakeHzb(0.0f));
    ASSERT_EQ(result.visibility.size(), 2u);
    EXPECT_EQ(result.visibility[0], 0u);
    EXPECT_EQ(result.visibility[1], 1u);
}

// Phase A (mode 1) with the view about 125 km from the world origin on X and Z. Each center is local
// to its own sector: the kernel subtracts the view sector before the frustum test.
TEST_F(HzbCullingComputeTest, CentersComposeAgainstTheViewOriginSector)
{
    const Mathematics::Vector3Int origin{122, -3, -123};
    m_OriginSector = origin;
    GPUInstance sameSector = MakeInstance(/*viewZ=*/3.0f, /*radius=*/0.5f);
    PackSector(origin.x, origin.y, origin.z, sameSector.sectorPacked[0], sameSector.sectorPacked[1]);
    GPUInstance nextSector = MakeInstance(3.0f - static_cast<float>(Mathematics::kWorldSectorSize), 0.5f);
    PackSector(origin.x, origin.y, origin.z + 1, nextSector.sectorPacked[0], nextSector.sectorPacked[1]);
    GPUInstance previousSector = MakeInstance(3.0f, 0.5f);
    PackSector(origin.x, origin.y, origin.z - 1, previousSector.sectorPacked[0], previousSector.sectorPacked[1]);

    const CullResult r =
        RunCull(kHzbModePhaseA, {sameSector, nextSector, previousSector}, {1u, 1u, 1u}, MakeHzb(0.0f));

    // 3 m in front of the eye, 3 m in front through the next sector, 1021 m behind.
    EXPECT_EQ(r.visibility, (std::vector<uint32_t>{1u, 1u, 0u}));
}

// With the 1.5 cull margin, sphere 0 of the edge row is 0.048 mm outside the right plane at the eye
// height 3.5 m and 0.078 mm inside 1 mm higher; every other sphere is 2 mm or more from the edge.
// A center composed in world fp32 has a spacing of 31 mm at 300 km and cannot place these spheres.
TEST_F(HzbCullingComputeTest, EdgeRowAt300KmPassesExactlyTheSpheresInsideTheFrustum)
{
    const std::vector<GPUInstance> row = MakeEdgeRowAt300Km();
    const std::vector<uint32_t> noneVisible(kEdgeRowCount, 0u);
    TextureHandle hzb = MakeHzb(0.0f);

    m_View = MakeEdgeRowView(3.5, m_OriginSector);
    const CullResult atEyeHeight = RunCull(kHzbModePhaseB, row, noneVisible, hzb, kCullMarginConservative);
    m_View = MakeEdgeRowView(3.501, m_OriginSector);
    const CullResult raised = RunCull(kHzbModePhaseB, row, noneVisible, hzb, kCullMarginConservative);

    EXPECT_EQ(atEyeHeight.stats.frustumPassed, kEdgeRowCount - 1u);
    EXPECT_EQ(atEyeHeight.visibility[0], 0u) << "sphere 0 is outside the right plane by 0.048 mm";
    EXPECT_EQ(raised.stats.frustumPassed, kEdgeRowCount);
}

// Both culling strategies submit the origin sector of the view: without it the kernels compose
// every center against sector (0,0,0).
TEST(ViewCullingInput, CarriesTheOriginSectorOfTheView)
{
    ViewCullingContext context{};
    context.OriginSector = Mathematics::Vector3Int{122, -3, -123};
    EXPECT_EQ(MakeViewCullingInput(context).originSector, context.OriginSector);
}

// After a camera cut an instance that the last frame did not see is absent from the history. Phase A leaves it out,
// phase B draws it in the same frame, and the history then holds it: no frame drops it.
TEST_F(HzbCullingComputeTest, AnInstanceThatACutRevealsIsInTheSliceOfPhaseBInTheSameFrame)
{
    const std::vector<GPUInstance> instances = {MakeInstance(/*viewZ=*/3.0f, /*radius=*/0.5f)};
    const TextureHandle emptyDepth = MakeHzb(0.0f);

    CullView away{};
    away.Forward = Vector3(0.0f, 0.0f, -1.0f);
    away.View = Mathematics::MakeLookAtLH(Vector3(0.0f, 0.0f, 0.0f), away.Forward, Vector3(0.0f, 1.0f, 0.0f));
    away.Proj = MakeCullingData(1u, kHzbModePhaseB).projMatrix;
    away.ViewProj = away.Proj * away.View;
    m_View = away;
    const CullResult beforeTheCut = RunCull(kHzbModePhaseB, instances, {1u}, emptyDepth);
    ASSERT_EQ(beforeTheCut.prevVisible[0], 0u) << "the instance is behind the camera before the cut";

    m_View.reset();
    const CullResult phaseA = RunCull(kHzbModePhaseA, instances, beforeTheCut.prevVisible, emptyDepth);
    const CullResult phaseB = RunCull(kHzbModePhaseB, instances, phaseA.prevVisible, emptyDepth);
    EXPECT_EQ(phaseA.visibility[0], 0u) << "phase A draws only what the last frame saw";
    EXPECT_EQ(phaseB.visibility[0], 1u) << "phase B must draw the revealed instance in the frame of the cut";
    EXPECT_EQ(phaseB.prevVisible[0], 1u);
}

TEST_F(HzbCullingComputeTest, PhaseAGatesOnPrevVisible)
{
    TextureHandle hzb = MakeHzb(kOccluderDepth);

    const std::vector<GPUInstance> instances = {
        MakeInstance(/*viewZ=*/3.0f, /*radius=*/1.0f), // in frustum, prevVisible=0 -> not drawn
        MakeInstance(/*viewZ=*/3.0f, /*radius=*/1.0f), // in frustum, prevVisible=1 -> drawn
    };
    const std::vector<uint32_t> prevSeed = {0u, 1u};

    const CullResult r = RunCull(kHzbModePhaseA, instances, prevSeed, hzb);

    EXPECT_EQ(r.visibility[0], 0u) << "prevVisible=0 inside frustum must not draw in phase A";
    EXPECT_EQ(r.visibility[1], 1u) << "prevVisible=1 inside frustum must draw in phase A";

    // Mode 1 is read-only over prevVisible.
    EXPECT_EQ(r.prevVisible[0], 0u);
    EXPECT_EQ(r.prevVisible[1], 1u);

    // Mode 1 writes no stats.
    EXPECT_EQ(r.stats.frustumPassed, 0u);
    EXPECT_EQ(r.stats.hzbCulled, 0u);
    EXPECT_EQ(r.stats.recovered, 0u);
    EXPECT_EQ(r.stats.prevVisibleNew, 0u);
}

} // namespace

TEST_F(HzbCullingComputeTest, RenderLayersGateBothPhasesAndDropHiddenHistory)
{
    const auto hzb = MakeHzb(0.0f);
    std::vector<GPUInstance> instances(4, MakeInstance(3.0f, .1f));
    instances[0].renderLayerMask = 0;
    instances[1].renderLayerMask = 1;
    instances[2].renderLayerMask = 0x80000000u;
    instances[3].renderLayerMask = 0xFFFFFFFFu;
    for (uint32_t mask : {0u, 1u, 0x80000000u, 0xFFFFFFFFu})
    {
        std::vector<uint32_t> expected;
        for (const auto& i : instances)
            expected.push_back((i.renderLayerMask & mask) != 0 ? 1u : 0u);
        auto a = RunCull(kHzbModePhaseA, instances, {1, 1, 1, 1}, hzb, 1.0f, mask);
        EXPECT_EQ(a.visibility, expected);
        auto b = RunCull(kHzbModePhaseB, instances, {1, 1, 1, 1}, hzb, 1.0f, mask);
        EXPECT_EQ(b.visibility, (std::vector<uint32_t>{0, 0, 0, 0}));
        EXPECT_EQ(b.prevVisible, expected);
        auto reveal = RunCull(kHzbModePhaseB, instances, {0, 0, 0, 0}, hzb, 1.0f, mask);
        EXPECT_EQ(reveal.visibility, expected);
        EXPECT_EQ(reveal.prevVisible, expected);
    }
}

// The HZB cull serves color views only, so a shadows-only instance draws in neither phase and
// leaves no history; the caster beside it is the control.
TEST_F(HzbCullingComputeTest, ShadowsOnlyInstancesDropFromBothPhases)
{
    const auto hzb = MakeHzb(0.0f);
    std::vector<GPUInstance> instances(2, MakeInstance(3.0f, .1f));
    instances[0].flags = 1u;
    instances[1].flags = 1u | kInstanceFlagShadowsOnly;
    const std::vector<uint32_t> expected = {1u, 0u};
    EXPECT_EQ(RunCull(kHzbModePhaseA, instances, {1, 1}, hzb).visibility, expected);
    const auto reveal = RunCull(kHzbModePhaseB, instances, {0, 0}, hzb);
    EXPECT_EQ(reveal.visibility, expected);
    EXPECT_EQ(reveal.prevVisible, expected);
}

// The HZB cull of the Scene View (kCullPassDropEditorHidden) leaves out what its eye hides in both
// phases and keeps no history for it; the same cull without the bit, as the Game View runs it, keeps it.
TEST_F(HzbCullingComputeTest, EditorHiddenInstancesDropFromBothPhasesOfTheSceneViewOnly)
{
    const auto hzb = MakeHzb(0.0f);
    std::vector<GPUInstance> instances(2, MakeInstance(3.0f, .1f));
    instances[0].flags = 1u;
    instances[1].flags = 1u | kInstanceFlagEditorHidden;
    for (uint32_t drop : {0u, kCullPassDropEditorHidden})
    {
        SCOPED_TRACE(::testing::Message() << "passFlags=" << drop);
        const std::vector<uint32_t> expected = {1u, drop != 0u ? 0u : 1u};
        EXPECT_EQ(RunCull(kHzbModePhaseA, instances, {1, 1}, hzb, 1.0f, 0xFFFFFFFFu, drop).visibility, expected);
        const auto reveal = RunCull(kHzbModePhaseB, instances, {0, 0}, hzb, 1.0f, 0xFFFFFFFFu, drop);
        EXPECT_EQ(reveal.visibility, expected);
        EXPECT_EQ(reveal.prevVisible, expected);
    }
}

// An orthographic foreground sphere must recover in front of a background plane.
// With near=0.1 and far=100, depth 0.5 lies at viewZ=50.05.
TEST_F(HzbCullingComputeTest, OrthographicForegroundRecoversWithoutRevealingOccludedGeometry)
{
    const auto hzb = MakeHzb(0.5f);
    const std::vector<GPUInstance> instances = {
        MakeInstance(20.0f, 1.0f),
        MakeInstance(70.0f, 1.0f),
        MakeInstance(50.5f, 1.0f),
    };
    const auto result = RunCull(kHzbModePhaseB, instances, {0u, 0u, 0u}, hzb,
                                1.0f, 0xFFFFFFFFu, 0u, {0.0f}, CullProjection::Orthographic);
    EXPECT_EQ(result.visibility, (std::vector<uint32_t>{1u, 0u, 1u}));
    EXPECT_EQ(result.prevVisible, (std::vector<uint32_t>{1u, 0u, 1u}));
    EXPECT_EQ(result.stats.hzbCulled, 1u);
    EXPECT_EQ(result.stats.recovered, 2u);
}

TEST_F(HzbCullingComputeTest, OrthographicBoundsDoNotShrinkWithDistance)
{
    // The center is hidden, but a radius-three sphere extends past the central
    // occluder in a twenty-unit-wide orthographic view, even at viewZ=70.
    const auto hzb = MakeCentralOccluderHzb(0.8f);
    const auto result = RunCull(kHzbModePhaseB, {MakeInstance(70.0f, 3.0f)}, {0u}, hzb,
                                1.0f, 0xFFFFFFFFu, 0u, {0.0f}, CullProjection::Orthographic);
    EXPECT_EQ(result.visibility, (std::vector<uint32_t>{1u}));
    EXPECT_EQ(result.stats.recovered, 1u);
}

// A seated person's hair: the pose takes it 0.5 m below its bind place, into the view, while its bind sphere lies
// outside the top plane by more than the view's margin. The pose reach that its model's registration wrote keeps it
// drawn. The same part 4 m up, with its whole figure out of the picture, stays culled.
TEST_F(HzbCullingComputeTest, ASeatedPersonsHairIsDrawnWhereThePoseTookIt)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    MeshGPURegistry registry;
    registry.Initialize(m_Device.get());
    registry.SetGPUScene(&scene);

    // Two joints: the hips at 1.0 m and the head at 1.6 m. The hair is a skinned triangle about 1.725 m.
    auto& store = GameEngine::Engine::Renderer::SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(2);
    const float jointY[2] = {1.0f, 1.6f};
    for (uint32_t bone = 0; bone < 2; ++bone)
    {
        float* inverseBind = store.Get(skeletonId)->InverseBind.data() + bone * 16;
        std::fill(inverseBind, inverseBind + 16, 0.0f);
        inverseBind[0] = inverseBind[5] = inverseBind[10] = inverseBind[15] = 1.0f;
        inverseBind[13] = -jointY[bone];
    }
    Mesh hair{};
    hair.Vertices.resize(3);
    const float xs[3] = {-0.1f, 0.1f, 0.0f};
    const float ys[3] = {1.65f, 1.65f, 1.8f};
    for (uint32_t i = 0; i < 3; ++i)
    {
        hair.Vertices[i].Position[0] = xs[i];
        hair.Vertices[i].Position[1] = ys[i];
        hair.Vertices[i].Normal[2] = 1.0f;
    }
    hair.Indices = {0, 1, 2};
    hair.MinBounds[0] = -0.1f;
    hair.MinBounds[1] = 1.65f;
    hair.MaxBounds[0] = 0.1f;
    hair.MaxBounds[1] = 1.8f;
    hair.Skinned = true;
    hair.Joints0.assign(12, 1u);
    hair.Weights0.assign(12, 0.0f);
    for (uint32_t i = 0; i < 3; ++i)
        hair.Weights0[i * 4] = 1.0f;
    const GUID guid = GUID::Generate();
    ModelAsset asset(guid, "synthetic://seated.glb");
    asset.SetMeshesForTest({std::move(hair)});
    asset.SetSkeletonIdForTest(skeletonId);
    const std::vector<MeshGPUHandle> handles = registry.RegisterModelMeshes(guid, asset);
    ASSERT_EQ(handles.size(), 1u);
    const MeshGPUEntry* entry = registry.Find(handles[0]);
    ASSERT_NE(entry, nullptr);

    // The camera is 1 m away; the 60 degree view's top plane passes y = tan(30 degrees) = 0.577 there.
    constexpr float kBindY = 0.9f;
    constexpr float kSeatedDrop = 0.5f;
    const float radius = entry->bounds.Radius();
    const float topY = std::tan(1.0472f * 0.5f);
    ASSERT_LT(kBindY - kSeatedDrop + radius, topY) << "precondition: the seated hair is in the picture";
    ASSERT_GT((kBindY - topY) * std::cos(1.0472f * 0.5f), radius * kCullMarginConservative)
        << "precondition: the bind sphere is outside the top plane with the view's margin";
    const auto row = [&](float y) {
        GPUInstance inst = MakeInstance(1.0f, radius);
        inst.boundingCenter.y = y;
        inst.transform = Mathematics::Matrix4x4::Identity();
        inst.normalMatrixCol1.w = entry->poseReach;
        inst.skinPaletteOffset = 64u;
        return inst;
    };
    const CullResult r = RunCull(kHzbModePhaseA, {row(kBindY), row(4.0f)}, {1u, 1u}, MakeHzb(0.0f),
                                 kCullMarginConservative);
    EXPECT_EQ(r.visibility, (std::vector<uint32_t>{1u, 0u}));

    registry.Shutdown();
    scene.Shutdown();
}
