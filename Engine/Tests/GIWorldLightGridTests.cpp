// CPU temporal tracker, production gather, and GPU compute/trace tests for GIWorldLightGrid.
#include <gtest/gtest.h>

#include "Assets/ModelAsset.h"
#include "DDGIProbeFeatureTestAccess.h"
#include "Engine/Rendering/DDGIEmitterAreas.h"
#include "Engine/Rendering/DDGIEmitterMaterials.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/GIWorldLightGrid.h"
#include "Engine/Rendering/GIWorldRadianceCache.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "GIWorldLightGridTestAccess.h"
#include "GIWorldRadianceCacheTestAccess.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/VectorOps.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/PassPhase.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Types/Color.h"
#include "Types/FlatSet.h"
#include "Types/StringId.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
namespace RG = GameEngine::Rendering::RenderGraph;

namespace
{

struct CellMetaReadback
{
    uint32_t MetaX = 0u;
    uint32_t LastResetFrame = 0u;
};

GIWorldLightGrid::LightInput MakePointLight(uint64_t key, uint32_t index,
                                            const Mathematics::Vector3& pos, float range,
                                            float intensity)
{
    GIWorldLightGrid::LightInput light{};
    light.StableKey = key;
    light.LightIndex = index;
    light.Type = 1u;
    light.PositionWS = pos;
    light.Range = range;
    light.Color = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
    light.Intensity = intensity;
    light.CastsLight = true;
    return light;
}

GIWorldLightGrid::LightInput MakeDirectionalLight(uint64_t key, uint32_t index, float intensity,
                                                  bool castsLight = true,
                                                  const ColorLinear& color = ColorLinear(1.0f, 1.0f, 1.0f,
                                                                                         1.0f))
{
    GIWorldLightGrid::LightInput light{};
    light.StableKey = key;
    light.LightIndex = index;
    light.Type = 0u;
    light.DirectionWS = Mathematics::Vector3(0.0f, -1.0f, 0.0f);
    light.Color = color;
    light.Intensity = intensity;
    light.CastsLight = castsLight;
    return light;
}

ExtractedLight MakeExtractedPointLight(uint64_t sortId, const Mathematics::Vector3& pos, float range,
                                       float intensity)
{
    ExtractedLight light{};
    light.type = Components::LightType::Point;
    light.positionWS = Mathematics::WorldPosition(pos.x, pos.y, pos.z);
    light.range = range;
    light.intensity = intensity;
    light.color[0] = 1.0f;
    light.color[1] = 1.0f;
    light.color[2] = 1.0f;
    light.castsLight = 1u;
    light.castsShadows = 0u;
    light.falloff = Components::LightFalloff::PhysicalInverseSquare;
    light.decay = 2.0f;
    light.SortId = sortId;
    return light;
}

Mesh MakeFlatFloorQuad(float halfExtent)
{
    Mesh mesh{};
    mesh.Vertices.resize(4u);
    const Mathematics::Vector3 positions[4] = {
        Mathematics::Vector3(-halfExtent, 0.0f, -halfExtent),
        Mathematics::Vector3(halfExtent, 0.0f, -halfExtent),
        Mathematics::Vector3(halfExtent, 0.0f, halfExtent),
        Mathematics::Vector3(-halfExtent, 0.0f, halfExtent),
    };
    const float uvs[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
    for (size_t i = 0u; i < 4u; ++i)
    {
        mesh.Vertices[i].Position[0] = positions[i].x;
        mesh.Vertices[i].Position[1] = positions[i].y;
        mesh.Vertices[i].Position[2] = positions[i].z;
        mesh.Vertices[i].Normal[0] = 0.0f;
        mesh.Vertices[i].Normal[1] = 1.0f;
        mesh.Vertices[i].Normal[2] = 0.0f;
        mesh.Vertices[i].TexCoords[0] = uvs[i][0];
        mesh.Vertices[i].TexCoords[1] = uvs[i][1];
    }
    mesh.Indices = {0u, 2u, 1u, 0u, 3u, 2u};
    return mesh;
}

double SumHitRedRadiance(const std::vector<Mathematics::Vector4>& rays, uint32_t& outHits)
{
    outHits = 0u;
    double sum = 0.0;
    for (const Mathematics::Vector4& ray : rays)
    {
        if (ray.w > 0.0f)
        {
            ++outHits;
            sum += static_cast<double>(ray.x);
        }
    }
    return sum;
}

GIWorldLightGrid::LightHistoryState TickSinglePointHistory(GIWorldLightGrid& grid, uint64_t key,
                                                           float intensity)
{
    const GIWorldLightGrid::LightInput light =
        MakePointLight(key, 0u, Mathematics::Vector3(0.0f, 0.0f, 0.0f), 8.0f, intensity);
    GIWorldLightGridTestAccess::UpdateLightHistory(
        grid, std::span<const GIWorldLightGrid::LightInput>(&light, 1u));
    return *GIWorldLightGridTestAccess::FindLightHistory(grid, key);
}

class GIWorldLightGridGpuTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
        if (!m_Device)
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        if (m_Device->GetAPI() == GraphicsAPI::Vulkan && !m_Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        m_Device->ResetValidationStats();
        m_ValidationReady = true;

        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));

        m_PersistentPool = std::make_unique<RG::RGResourcePool>(m_Device.get());
        m_TransientPool = std::make_unique<RG::RGTransientPool>(m_Device.get());
        m_UploadRing = std::make_unique<RG::RGUploadRing>(m_Device.get(), 3u, 2u * 1024u * 1024u);
        m_Frame = std::make_unique<RG::RGFrame>(m_Device.get(), m_PersistentPool.get(),
                                                m_TransientPool.get(), m_UploadRing.get());

        ASSERT_TRUE(m_Grid.Initialize(m_Device.get()));
        GIWorldLightGridTestAccess::SetTier(m_Grid, GIWorldLightGrid::Tier::T3);
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (!IsSkipped() && m_ValidationReady && m_Device->GetAPI() == GraphicsAPI::Vulkan)
        {
            const ValidationStats stats = m_Device->GetValidationStats();
            EXPECT_TRUE(stats.Enabled);
            EXPECT_EQ(stats.ErrorCount, 0u);
        }
        m_Grid.Shutdown();
        m_Frame.reset();
        m_UploadRing.reset();
        m_TransientPool.reset();
        m_PersistentPool.reset();
        for (BufferHandle buf : m_ReadbackBuffers)
        {
            if (buf.IsValid())
                m_Device->DestroyBuffer(buf);
        }
        m_ReadbackBuffers.clear();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device->Shutdown();
        m_Device.reset();
    }

    struct GridReadback
    {
        std::vector<CellMetaReadback> Meta;
        std::vector<uint32_t> Indices;
    };

    GridReadback RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput> lights,
                                     const Mathematics::Vector3& anchorWS, bool readIndices = false,
                                     uint64_t worldId = 0u)
    {
        GridReadback out{};
        m_Frame->BeginFrame(++m_RgFrameIndex);
        const GIWorldLightGrid::FrameBindings bindings =
            m_Grid.DeclareBuildPassWithLights(*m_Frame, lights, anchorWS, worldId);
        EXPECT_TRUE(bindings.Valid);

        BufferHandle metaRb = m_Device->CreateReadbackBuffer(bindings.CellMetaBytes, "Test.GridMetaRb");
        m_ReadbackBuffers.push_back(metaRb);
        const RG::RGBuffer metaRbRG =
            m_Frame->ImportExternalBuffer("Test.GridMetaRb", metaRb, bindings.CellMetaBytes);

        BufferHandle indicesRb{};
        RG::RGBuffer indicesRbRG{};
        if (readIndices)
        {
            indicesRb =
                m_Device->CreateReadbackBuffer(bindings.CellIndicesBytes, "Test.GridIndicesRb");
            m_ReadbackBuffers.push_back(indicesRb);
            indicesRbRG = m_Frame->ImportExternalBuffer("Test.GridIndicesRb", indicesRb,
                                                        bindings.CellIndicesBytes);
        }

        m_Frame->AddPass(
            "Test.ReadbackLightGrid", PassPhase::kDefault,
            [bindings, metaRbRG, indicesRbRG, readIndices](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Read(bindings.CellMetaRG, RG::RGBufferRead::CopySrc);
                p.Write(metaRbRG, RG::RGBufferWrite::CopyDst);
                if (readIndices)
                {
                    p.Read(bindings.CellIndicesRG, RG::RGBufferRead::CopySrc);
                    p.Write(indicesRbRG, RG::RGBufferWrite::CopyDst);
                }
            },
            [bindings, metaRb, indicesRb, readIndices](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(ctx.GetBuffer(bindings.CellMetaRG), metaRb, bindings.CellMetaBytes);
                if (readIndices)
                {
                    ctx.Cmd->CopyBuffer(ctx.GetBuffer(bindings.CellIndicesRG), indicesRb,
                                        bindings.CellIndicesBytes);
                }
            });

        m_Frame->Execute();
        m_Device->WaitForIdle();

        out.Meta.resize(bindings.CellMetaBytes / sizeof(CellMetaReadback));
        if (void* mapped = m_Device->MapBuffer(metaRb))
        {
            std::memcpy(out.Meta.data(), mapped, bindings.CellMetaBytes);
            m_Device->UnmapBuffer(metaRb);
        }
        if (readIndices && indicesRb.IsValid())
        {
            out.Indices.resize(bindings.CellIndicesBytes / sizeof(uint32_t));
            if (void* mapped = m_Device->MapBuffer(indicesRb))
            {
                std::memcpy(out.Indices.data(), mapped, bindings.CellIndicesBytes);
                m_Device->UnmapBuffer(indicesRb);
            }
        }
        return out;
    }

    std::vector<Mathematics::Vector4> StepHardwareTraceAndReadRays(
        DDGIProbeFeature& feature, SceneAccelerationStructureService& sceneAS,
        const std::vector<ExtractedLight>& frameLights, uint32_t& writePoolFrame)
    {
        std::vector<Mathematics::Vector4> outRays;
        m_Services->BeginWorldDrawFrame();
        m_Services->GetPerFrameWritePool().BeginFrame(writePoolFrame++);
        m_Services->Materials().FinalizeFrameBuffers();
        m_Services->GetGPUScene()->FlushGPUBuffers();
        for (const ExtractedLight& l : frameLights)
            m_Services->SubmitLight(0u, l);
        m_Services->FinalizeWorldLights(0u);

        sceneAS.BeginFrame();
        m_Frame->BeginFrame(++m_RgFrameIndex);
        feature.DeclareProbePasses(*m_Frame, *m_Services, 1.0f / 60.0f, sceneAS.BlasBecameReadyThisFrame());

        const BufferHandle rayBuf = DDGIProbeFeatureTestAccess::GetC0RayBuffer(feature);
        const uint64_t rayBytes = DDGIProbeFeatureTestAccess::GetC0RayBufferBytes(feature);
        BufferHandle rayRb{};
        if (rayBuf.IsValid() && rayBytes > 0u)
        {
            rayRb = m_Device->CreateReadbackBuffer(rayBytes, "Test.DDGIRayRb");
            m_ReadbackBuffers.push_back(rayRb);
            const RG::RGBuffer rayRG = m_Frame->ImportExternalBuffer("DDGI.C0.RayBuffer", rayBuf, rayBytes);
            const RG::RGBuffer rbRG = m_Frame->ImportExternalBuffer("Test.DDGIRayRb", rayRb, rayBytes);
            m_Frame->AddPass(
                "Test.CopyDDGIRays", PassPhase::kDefault,
                [rayRG, rbRG](RG::RGPassBuilder& p)
                {
                    p.PreventCulling();
                    p.Read(rayRG, RG::RGBufferRead::CopySrc);
                    p.Write(rbRG, RG::RGBufferWrite::CopyDst);
                },
                [rayBuf, rayRb, rayBytes](RG::RGContext& ctx)
                {
                    ctx.Cmd->CopyBuffer(rayBuf, rayRb, rayBytes);
                });
        }
        m_Frame->Execute();
        feature.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();

        if (rayRb.IsValid())
        {
            outRays.resize(rayBytes / sizeof(Mathematics::Vector4));
            if (void* mapped = m_Device->MapBuffer(rayRb))
            {
                std::memcpy(outRays.data(), mapped, rayBytes);
                m_Device->UnmapBuffer(rayRb);
            }
        }
        return outRays;
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    std::unique_ptr<RG::RGResourcePool> m_PersistentPool;
    std::unique_ptr<RG::RGTransientPool> m_TransientPool;
    std::unique_ptr<RG::RGUploadRing> m_UploadRing;
    std::unique_ptr<RG::RGFrame> m_Frame;
    GIWorldLightGrid m_Grid;
    std::vector<BufferHandle> m_ReadbackBuffers;
    uint64_t m_RgFrameIndex = 0u;
    bool m_ValidationReady = false;
};

}  // namespace

TEST(GIWorldLightGridUnitTests, TierMemoryBudgetsMatchDesignExactEightMiBOnT3)
{
    constexpr uint64_t kMiB = 1024ull * 1024ull;
    GIWorldLightGrid grid;

    GIWorldLightGridTestAccess::SetTier(grid, GIWorldLightGrid::Tier::T3);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).CascadeCount, 8u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).MaxLightsPerCell, 64u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetCellIndicesBytes(grid), 8ull * kMiB);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetCellMetaBytes(grid), 8ull * 4096ull * 8ull);

    GIWorldLightGridTestAccess::SetTier(grid, GIWorldLightGrid::Tier::T2);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).CascadeCount, 6u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).MaxLightsPerCell, 64u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetCellIndicesBytes(grid), 6ull * kMiB);

    GIWorldLightGridTestAccess::SetTier(grid, GIWorldLightGrid::Tier::T1);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).CascadeCount, 4u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).MaxLightsPerCell, 32u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetCellIndicesBytes(grid), 2ull * kMiB);

    GIWorldLightGridTestAccess::SetTier(grid, GIWorldLightGrid::Tier::T0);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).CascadeCount, 4u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetConfig(grid).MaxLightsPerCell, 16u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetCellIndicesBytes(grid), 1ull * kMiB);
}

TEST(GIWorldLightGridUnitTests, SelectTierForCapabilitiesCoversAllDeviceClasses)
{
    constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;

    RenderingDeviceCapabilities webgpu{};
    webgpu.supportsBindlessResources = false;
    webgpu.supportsRayQuery = false;
    webgpu.maxTextureArrayLayers = 256u;
    EXPECT_EQ(GIWorldLightGrid::SelectTierForCapabilities(webgpu), GIWorldLightGrid::Tier::T0);

    RenderingDeviceCapabilities lowVram{};
    lowVram.supportsBindlessResources = true;
    lowVram.supportsRayQuery = true;
    lowVram.maxTextureArrayLayers = 2048u;
    lowVram.dedicatedVideoMemory = 3ull * kGiB;
    EXPECT_EQ(GIWorldLightGrid::SelectTierForCapabilities(lowVram), GIWorldLightGrid::Tier::T0);

    RenderingDeviceCapabilities noRayQuery{};
    noRayQuery.supportsBindlessResources = true;
    noRayQuery.supportsRayQuery = false;
    noRayQuery.maxTextureArrayLayers = 2048u;
    noRayQuery.dedicatedVideoMemory = 16ull * kGiB;
    EXPECT_EQ(GIWorldLightGrid::SelectTierForCapabilities(noRayQuery), GIWorldLightGrid::Tier::T1);

    RenderingDeviceCapabilities midVramRt{};
    midVramRt.supportsBindlessResources = true;
    midVramRt.supportsRayQuery = true;
    midVramRt.maxTextureArrayLayers = 2048u;
    midVramRt.dedicatedVideoMemory = 8ull * kGiB;
    EXPECT_EQ(GIWorldLightGrid::SelectTierForCapabilities(midVramRt), GIWorldLightGrid::Tier::T2);

    RenderingDeviceCapabilities highRt{};
    highRt.supportsBindlessResources = true;
    highRt.supportsRayQuery = true;
    highRt.maxTextureArrayLayers = 2048u;
    highRt.dedicatedVideoMemory = 16ull * kGiB;
    EXPECT_EQ(GIWorldLightGrid::SelectTierForCapabilities(highRt), GIWorldLightGrid::Tier::T3);

    // memoryTopology overrides dedicatedVideoMemory when reported.
    DeviceMemoryTopology topo{};
    topo.deviceLocalHeapBytesTotal = 5ull * kGiB;
    highRt.memoryTopology = topo;
    EXPECT_EQ(GIWorldLightGrid::SelectTierForCapabilities(highRt), GIWorldLightGrid::Tier::T1);
}

TEST(GIWorldLightGridUnitTests, IdleWorldCpuStatePrunedAfter300Frames)
{
    constexpr uint64_t kWorldA = 11u;
    constexpr uint64_t kWorldB = 22u;
    GIWorldLightGrid grid;
    const auto lightA = MakePointLight(1100u, 0u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 4.0f, 5.0f);
    const auto lightB = MakePointLight(2200u, 0u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 4.0f, 5.0f);

    GIWorldLightGridTestAccess::UpdateLightHistory(
        grid, std::span<const GIWorldLightGrid::LightInput>(&lightA, 1u), kWorldA);
    ASSERT_EQ(GIWorldLightGridTestAccess::GetWorldCount(grid), 1u);

    for (uint64_t tick = 0u; tick < GIWorldLightGrid::kWorldMaxIdleFrames; ++tick)
    {
        GIWorldLightGridTestAccess::UpdateLightHistory(
            grid, std::span<const GIWorldLightGrid::LightInput>(&lightB, 1u), kWorldB);
    }
    EXPECT_NE(GIWorldLightGridTestAccess::FindLightHistory(grid, 1100u, kWorldA), nullptr)
        << "world A must survive up to exactly kWorldMaxIdleFrames idle frames";
    EXPECT_EQ(GIWorldLightGridTestAccess::GetWorldCount(grid), 2u);

    // One frame past the 300-frame idle window evicts world A's CPU state while retaining world B.
    GIWorldLightGridTestAccess::UpdateLightHistory(
        grid, std::span<const GIWorldLightGrid::LightInput>(&lightB, 1u), kWorldB);
    EXPECT_EQ(GIWorldLightGridTestAccess::FindLightHistory(grid, 1100u, kWorldA), nullptr)
        << "stale per-world CPU state must be pruned after 300 idle frames";
    EXPECT_EQ(GIWorldLightGridTestAccess::GetWorldCount(grid), 1u);
    EXPECT_NE(GIWorldLightGridTestAccess::FindLightHistory(grid, 2200u, kWorldB), nullptr);
}

TEST(GIWorldLightGridUnitTests, DisabledDirectionalLightsDoNotEvictActiveSun)
{
    GIWorldLightGrid grid;
    const std::vector<GIWorldLightGrid::LightInput> lights = {
        MakeDirectionalLight(1u, 0u, 5.0f, /*castsLight=*/false),
        MakeDirectionalLight(2u, 1u, 0.0f, /*castsLight=*/true),
        MakeDirectionalLight(3u, 2u, 5.0f, /*castsLight=*/true, ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
        MakeDirectionalLight(4u, 3u, 10.0f, /*castsLight=*/false),
        MakeDirectionalLight(5u, 4u, 8.0f, /*castsLight=*/true),
        MakePointLight(6u, GIWorldLightGrid::kMaxGridLights, Mathematics::Vector3(0.0f, 0.0f, 0.0f), 5.0f,
                       10.0f),
    };

    GIWorldLightGridTestAccess::UpdateLightHistory(grid, lights);
    ASSERT_EQ(GIWorldLightGridTestAccess::GetLastFrameDirectionalCount(grid), 1u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetLastFrameDirectionalIndices(grid)[0], 4u)
        << "disabled directional lights must not fill directional slots ahead of an active sun";
    EXPECT_LE(GIWorldLightGridTestAccess::GetLastFrameTemporal(grid).size(),
              GIWorldLightGrid::kMaxGridLights);
    EXPECT_EQ(GIWorldLightGridTestAccess::FindLightHistory(grid, 6u), nullptr);
}

TEST(GIWorldLightGridUnitTests, AmbientSkippedAndVolumeMapsToPointWithoutCollidingWithEmitterProxyType3)
{
    uint32_t mappedType = GIWorldLightGrid::kInvalidLightType;
    EXPECT_TRUE(GIWorldLightGrid::TryMapAnalyticLightType(Components::LightType::Directional, mappedType));
    EXPECT_EQ(mappedType, 0u);
    EXPECT_TRUE(GIWorldLightGrid::TryMapAnalyticLightType(Components::LightType::Point, mappedType));
    EXPECT_EQ(mappedType, 1u);
    EXPECT_TRUE(GIWorldLightGrid::TryMapAnalyticLightType(Components::LightType::Spot, mappedType));
    EXPECT_EQ(mappedType, 2u);
    EXPECT_TRUE(GIWorldLightGrid::TryMapAnalyticLightType(Components::LightType::Area, mappedType));
    EXPECT_EQ(mappedType, 4u);
    EXPECT_TRUE(GIWorldLightGrid::TryMapAnalyticLightType(Components::LightType::Volume, mappedType));
    EXPECT_EQ(mappedType, 1u);
    EXPECT_NE(mappedType, 3u) << "LightType::Volume must map to Point (1) and never collide with emitter proxy 3";
    EXPECT_FALSE(GIWorldLightGrid::TryMapAnalyticLightType(Components::LightType::Ambient, mappedType));
    EXPECT_EQ(mappedType, GIWorldLightGrid::kInvalidLightType);
    EXPECT_NE(mappedType, 3u) << "LightType::Ambient must never collide with emitter-proxy type 3";

    ExtractedLight ambient{};
    ambient.type = Components::LightType::Ambient;
    ambient.positionWS = Mathematics::WorldPosition(0.5, 0.5, 0.5);
    ambient.range = 10.0f;
    ambient.intensity = 5.0f;
    ambient.castsLight = 1u;
    ambient.SortId = 9001u;

    ExtractedLight volume{};
    volume.type = Components::LightType::Volume;
    volume.positionWS = Mathematics::WorldPosition(0.5, 0.5, 0.5);
    volume.range = 10.0f;
    volume.intensity = 7.0f;
    volume.castsLight = 1u;
    volume.SortId = 9002u;

    ExtractedLight point{};
    point.type = Components::LightType::Point;
    point.positionWS = Mathematics::WorldPosition(0.5, 0.5, 0.5);
    point.range = 10.0f;
    point.intensity = 5.0f;
    point.castsLight = 1u;
    point.SortId = 9003u;

    ExtractedLight area{};
    area.type = Components::LightType::Area;
    area.positionWS = Mathematics::WorldPosition(0.5, 0.5, 0.5);
    area.range = 10.0f;
    area.intensity = 3.0f;
    area.castsLight = 1u;
    area.SortId = 9004u;

    const GIWorldLightGrid::LightInput ambientInput = GIWorldLightGrid::MakeAnalyticLightInput(ambient, 0u);
    const GIWorldLightGrid::LightInput volumeInput = GIWorldLightGrid::MakeAnalyticLightInput(volume, 1u);
    const GIWorldLightGrid::LightInput pointInput = GIWorldLightGrid::MakeAnalyticLightInput(point, 2u);
    const GIWorldLightGrid::LightInput areaInput = GIWorldLightGrid::MakeAnalyticLightInput(area, 3u);

    EXPECT_NE(ambientInput.Type, 3u) << "LightType::Ambient must never collide with emitter-proxy type 3";
    EXPECT_FALSE(ambientInput.CastsLight);
    EXPECT_EQ(volumeInput.Type, 1u);
    EXPECT_NE(volumeInput.Type, 3u);
    EXPECT_TRUE(volumeInput.CastsLight);
    EXPECT_EQ(pointInput.Type, 1u);
    EXPECT_TRUE(pointInput.CastsLight);
    EXPECT_EQ(areaInput.Type, 4u);
    EXPECT_TRUE(areaInput.CastsLight);

    GIWorldLightGrid grid;
    const std::vector<GIWorldLightGrid::LightInput> inputs = {ambientInput, volumeInput, pointInput, areaInput};
    GIWorldLightGridTestAccess::UpdateLightHistory(grid, inputs);

    EXPECT_EQ(GIWorldLightGridTestAccess::FindLightHistory(grid, 9001u), nullptr);
    EXPECT_NE(GIWorldLightGridTestAccess::FindLightHistory(grid, 9002u), nullptr);
    EXPECT_NE(GIWorldLightGridTestAccess::FindLightHistory(grid, 9003u), nullptr);
    EXPECT_NE(GIWorldLightGridTestAccess::FindLightHistory(grid, 9004u), nullptr);
    const auto cullRecords = GIWorldLightGridTestAccess::GetLastFrameCullRecords(grid);
    ASSERT_EQ(cullRecords.size(), 3u);
    EXPECT_EQ(cullRecords[0].LightType, 1u);
    EXPECT_EQ(cullRecords[0].Flags & GIWorldLightGrid::kLightFlagEmitterProxy, 0u);
    EXPECT_FLOAT_EQ(cullRecords[0].ColorMean.w, 7.0f);
    EXPECT_EQ(cullRecords[1].LightType, 1u);
    EXPECT_EQ(cullRecords[1].Flags & GIWorldLightGrid::kLightFlagEmitterProxy, 0u);
    EXPECT_FLOAT_EQ(cullRecords[1].ColorMean.w, 5.0f);
    EXPECT_EQ(cullRecords[2].LightType, 4u);
    EXPECT_EQ(cullRecords[2].Flags & GIWorldLightGrid::kLightFlagEmitterProxy, 0u);
    EXPECT_FLOAT_EQ(cullRecords[2].ColorMean.w, 3.0f);
}

TEST(GIWorldLightGridUnitTests, FlickerDamping8Hz30PercentZeroResetsAndLowRipple)
{
    GIWorldLightGrid grid;
    constexpr float kBaseIntensity = 10.0f;
    uint32_t stepCount = 0u;
    float steadyMin = 1.0e9f;
    float steadyMax = 0.0f;

    for (uint32_t frame = 0u; frame < 180u; ++frame)
    {
        const float phase = 2.0f * Mathematics::Pi * 8.0f * static_cast<float>(frame) / 60.0f;
        const float intensity = kBaseIntensity * (1.0f + 0.30f * std::sin(phase));
        const GIWorldLightGrid::LightInput light =
            MakePointLight(42u, 0u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 5.0f, intensity);
        GIWorldLightGridTestAccess::UpdateLightHistory(
            grid, std::span<const GIWorldLightGrid::LightInput>(&light, 1u));

        const auto* state = GIWorldLightGridTestAccess::FindLightHistory(grid, 42u);
        ASSERT_NE(state, nullptr);
        if (state->SteppedThisFrame)
            ++stepCount;
        if (frame >= 60u)
        {
            steadyMin = std::min(steadyMin, state->MeanIntensity);
            steadyMax = std::max(steadyMax, state->MeanIntensity);
        }
    }

    EXPECT_EQ(stepCount, 0u) << "30% 8 Hz flicker must never trigger a step reset";
    const float ripple = (steadyMax - steadyMin) / (2.0f * kBaseIntensity);
    EXPECT_LE(ripple, 0.025f) << "16-frame EMA must damp 30% 8 Hz flicker ripple to <= 2.5% (got "
                              << ripple * 100.0f << "%)";
    EXPECT_GT(ripple, 0.015f) << "EMA must still track the signal rather than freezing at frame 0";
}

TEST(GIWorldLightGridUnitTests, StepFactorThreshold167xNoResetAnd20xInstantSnap)
{
    GIWorldLightGrid grid;
    const auto f1 = TickSinglePointHistory(grid, 100u, 1.0f);
    EXPECT_FALSE(f1.SteppedThisFrame);
    EXPECT_FLOAT_EQ(f1.MeanIntensity, 1.0f);

    // 1.0 -> 0.6 is a factor of 1.6667x <= 1.7x: no reset, smoothed by EMA.
    const auto f2 = TickSinglePointHistory(grid, 100u, 0.6f);
    EXPECT_FALSE(f2.SteppedThisFrame) << "1.67x switch to 60% must not trigger a step reset";
    EXPECT_NEAR(f2.MeanIntensity, 1.0f + (0.6f - 1.0f) / 16.0f, 1.0e-5f);

    // Reset to steady 1.0 on a separate key and test a 2.0x switch to 0.5.
    TickSinglePointHistory(grid, 101u, 1.0f);
    const auto steppedState = TickSinglePointHistory(grid, 101u, 0.5f);
    EXPECT_TRUE(steppedState.SteppedThisFrame) << "2.0x switch to 50% must trigger instant snap + reset";
    EXPECT_FLOAT_EQ(steppedState.MeanIntensity, 0.5f);
}

TEST_F(GIWorldLightGridGpuTest, ProductionGatherSkipsAmbientAndMapsVolumeToPointInBothBuffers)
{
    m_Services->BeginWorldDrawFrame();

    ExtractedLight ambient = MakeExtractedPointLight(9101u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 10.0f, 9.0f);
    ambient.type = Components::LightType::Ambient;
    ExtractedLight volume = MakeExtractedPointLight(9102u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 10.0f, 7.0f);
    volume.type = Components::LightType::Volume;
    ExtractedLight point = MakeExtractedPointLight(9103u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 10.0f, 5.0f);
    ExtractedLight area = MakeExtractedPointLight(9104u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 10.0f, 3.0f);
    area.type = Components::LightType::Area;

    m_Services->SubmitLight(0u, ambient);
    m_Services->SubmitLight(0u, volume);
    m_Services->SubmitLight(0u, point);
    m_Services->SubmitLight(0u, area);
    m_Services->FinalizeWorldLights(0u);

    DDGIEmitterAreas emitterAreas;
    DDGIEmitterMaterials emitterMaterials;
    std::vector<DDGIProbeFeatureTestAccess::PackedLight> packedLights;
    std::vector<GIWorldLightGrid::LightInput> gridInputs;
    DDGIProbeFeatureTestAccess::GatherProbeLights(*m_Services, 0u, {}, /*useHardware=*/true, emitterAreas,
                                                  emitterMaterials, packedLights, gridInputs);

    ASSERT_EQ(packedLights.size(), 3u) << "HW gather must skip Ambient and retain Volume, Point, and Area";
    EXPECT_EQ(packedLights[0].Type, 1u);
    EXPECT_FLOAT_EQ(packedLights[0].Intensity, 7.0f);
    EXPECT_EQ(packedLights[1].Type, 1u);
    EXPECT_FLOAT_EQ(packedLights[1].Intensity, 5.0f);
    EXPECT_EQ(packedLights[2].Type, 4u);
    EXPECT_FLOAT_EQ(packedLights[2].Intensity, 3.0f);

    ASSERT_EQ(gridInputs.size(), 3u);
    EXPECT_EQ(gridInputs[0].StableKey, 9102u);
    EXPECT_EQ(gridInputs[0].Type, 1u);
    EXPECT_EQ(gridInputs[1].StableKey, 9103u);
    EXPECT_EQ(gridInputs[1].Type, 1u);
    EXPECT_EQ(gridInputs[2].StableKey, 9104u);
    EXPECT_EQ(gridInputs[2].Type, 4u);

    std::vector<DDGIProbeFeatureTestAccess::PackedLight> packedSw;
    std::vector<GIWorldLightGrid::LightInput> gridSw;
    DDGIProbeFeatureTestAccess::GatherProbeLights(*m_Services, 0u, {}, /*useHardware=*/false, emitterAreas,
                                                  emitterMaterials, packedSw, gridSw);
    ASSERT_EQ(packedSw.size(), 3u) << "SW gather must skip Ambient and map Volume to Point (1)";
    EXPECT_EQ(packedSw[0].Type, 1u);
    EXPECT_FLOAT_EQ(packedSw[0].Intensity, 7.0f);
    EXPECT_EQ(packedSw[1].Type, 1u);
    EXPECT_FLOAT_EQ(packedSw[1].Intensity, 5.0f);
    EXPECT_EQ(packedSw[2].Type, 4u);
    EXPECT_FLOAT_EQ(packedSw[2].Intensity, 3.0f);
    EXPECT_TRUE(gridSw.empty());
}

TEST_F(GIWorldLightGridGpuTest, StrobeRespectsGpu30FrameCellCooldownAndSwitchOffTombstoneResetsThenPrunes)
{
    const Mathematics::Vector3 anchor(0.0f, 0.0f, 0.0f);
    const Mathematics::Vector3 lightPos(0.5f, 0.5f, 0.5f);
    const uint32_t cellIdx =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));

    GridReadback last{};
    for (uint32_t f = 0u; f < 60u; ++f)
    {
        const float intensity = (f & 1u) ? 10.0f : 1.0f;
        const auto light = MakePointLight(500u, 0u, lightPos, 3.0f, intensity);
        last = RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>(&light, 1u), anchor);
    }
    ASSERT_GT(last.Meta.size(), cellIdx);
    const uint32_t strobeResets = last.Meta[cellIdx].MetaX >> 16u;
    EXPECT_GE(strobeResets, 1u);
    EXPECT_LE(strobeResets, 2u) << "30-frame cooldown must cap 60-frame strobe at <= 2 GPU cell resets";

    const Mathematics::Vector3 secondPos(5.5f, 0.5f, 0.5f);
    const uint32_t secondCell =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(5, 0, 0));
    const auto lit = MakePointLight(501u, 0u, secondPos, 1.5f, 10.0f);
    const GridReadback litRb =
        RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>(&lit, 1u), anchor);
    EXPECT_EQ(litRb.Meta[secondCell].MetaX & GIWorldLightGrid::kCellCountMask, 1u);
    EXPECT_EQ(litRb.Meta[secondCell].MetaX & GIWorldLightGrid::kCellFlagResetThisFrame, 0u);

    const GridReadback removedRb =
        RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>{}, anchor);
    EXPECT_EQ(removedRb.Meta[secondCell].MetaX & GIWorldLightGrid::kCellCountMask, 0u);
    EXPECT_NE(removedRb.Meta[secondCell].MetaX & GIWorldLightGrid::kCellFlagResetThisFrame, 0u)
        << "removed light must emit a 1-frame tombstone resetting its previous cells";

    RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>{}, anchor);
    EXPECT_EQ(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 501u), nullptr)
        << "removed light must be pruned next frame";
}

TEST_F(GIWorldLightGridGpuTest, MovingLightHoldsFlagFor30FramesAndPropagatesToGpuCellMeta)
{
    const Mathematics::Vector3 anchor(0.0f, 0.0f, 0.0f);
    const uint32_t cellIdx =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));

    auto light = MakePointLight(600u, 0u, Mathematics::Vector3(0.25f, 0.5f, 0.5f), 4.0f, 5.0f);
    GridReadback rb = RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>(&light, 1u), anchor);
    EXPECT_FALSE(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 600u)->IsMovingLight);
    EXPECT_EQ(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagMoving, 0u);

    light.PositionWS = Mathematics::Vector3(0.75f, 0.5f, 0.5f);
    rb = RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>(&light, 1u), anchor);
    EXPECT_TRUE(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 600u)->IsMovingLight);
    EXPECT_NE(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagMoving, 0u);

    for (uint32_t step = 1u; step <= GIWorldLightGrid::kMovingLightHoldFrames; ++step)
    {
        rb = RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>(&light, 1u), anchor);
        ASSERT_TRUE(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 600u)->IsMovingLight)
            << "dropped early at T+" << step;
        ASSERT_NE(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagMoving, 0u)
            << "GPU moving bit dropped early at T+" << step;
    }

    rb = RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>(&light, 1u), anchor);
    EXPECT_FALSE(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 600u)->IsMovingLight);
    EXPECT_EQ(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagMoving, 0u);
}

TEST_F(GIWorldLightGridGpuTest, GIEmitterSphereProxyIncludedFromRenderServices)
{
    MaterialDocument doc = MaterialDocument::CreateDefaultPBR("EmitterProxyMat");
    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    const Mathematics::Vector3 cyan(0.0f, 1.0f, 1.0f);
    mat->SetVector(HashStringId("emissive"), cyan.v, 3u);
    mat->SetFloat(HashStringId("emissionLuminance"), 1000.0f);

    GPUInstance inst{};
    inst.materialIndex = mat->GetGpuSceneMaterialIndex();
    inst.flags = kInstanceFlagGIEmitter;
    inst.boundingCenter = Mathematics::Vector3(0.5f, 0.5f, 0.5f);
    inst.boundingRadius = 0.25f;
    m_Services->GetGPUScene()->AddInstance(inst);

    DDGIEmitterAreas emitterAreas;
    DDGIEmitterMaterials emitterMaterials;
    std::vector<DDGIProbeFeatureTestAccess::PackedLight> packedLights;
    std::vector<GIWorldLightGrid::LightInput> gathered;
    DDGIProbeFeatureTestAccess::GatherProbeLights(
        *m_Services, 0u, m_Services->GetGPUScene()->GetInstances(), /*useHardware=*/true, emitterAreas,
        emitterMaterials, packedLights, gathered);
    ASSERT_EQ(packedLights.size(), 1u);
    EXPECT_EQ(packedLights[0].Type, 3u);
    ASSERT_EQ(gathered.size(), 1u);
    EXPECT_FLOAT_EQ(gathered[0].Range, packedLights[0].Range)
        << "grid emitter range must match packed emitter range";

    const GridReadback rb = RunBuildAndReadback(gathered, Mathematics::Vector3(0.0f, 0.0f, 0.0f), true);
    const auto cullRecords = GIWorldLightGridTestAccess::GetLastFrameCullRecords(m_Grid);
    ASSERT_EQ(cullRecords.size(), 1u);
    EXPECT_EQ(cullRecords[0].LightType, 3u);
    EXPECT_NE(cullRecords[0].Flags & GIWorldLightGrid::kLightFlagEmitterProxy, 0u);

    const uint32_t cellIdx =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));
    EXPECT_EQ(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellCountMask, 1u);
}

TEST_F(GIWorldLightGridGpuTest, CellOverflowOf96LightsKeepsTop64Strongest)
{
    std::vector<GIWorldLightGrid::LightInput> lights;
    lights.reserve(96u);
    for (uint32_t i = 0u; i < 32u; ++i)
    {
        lights.push_back(MakePointLight(1000u + i, i, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 4.0f,
                                        1.0f + 0.01f * static_cast<float>(i)));
    }
    for (uint32_t i = 32u; i < 96u; ++i)
    {
        lights.push_back(MakePointLight(1000u + i, i, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 4.0f,
                                        100.0f + static_cast<float>(i)));
    }

    const GridReadback rb = RunBuildAndReadback(lights, Mathematics::Vector3(0.0f, 0.0f, 0.0f), true);
    const uint32_t cellIdx =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));
    ASSERT_GT(rb.Meta.size(), cellIdx);
    EXPECT_EQ(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellCountMask, 64u);
    EXPECT_NE(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagOverflowed, 0u);

    FlatSet<uint32_t> retained;
    const uint32_t base = cellIdx * 64u;
    for (uint32_t k = 0u; k < 64u; ++k)
    {
        const uint32_t idx = rb.Indices[base + k];
        EXPECT_GE(idx, 32u) << "weak light " << idx << " displaced one of the 64 strongest lights";
        EXPECT_LT(idx, 96u);
        retained.Insert(idx);
    }
    EXPECT_EQ(retained.Size(), 64u) << "all 64 strongest lights must be unique and retained";
}

TEST_F(GIWorldLightGridGpuTest, HardwareCapExceeds256LightsAndRetainsLight280ThroughProductionGather)
{
    m_Services->BeginWorldDrawFrame();
    // 280 higher-contribution far lights sort into indices 0..279; light 4280 lands at index 280 (>256).
    for (uint32_t i = 0u; i < 280u; ++i)
    {
        m_Services->SubmitLight(
            0u, MakeExtractedPointLight(4000u + i, Mathematics::Vector3(500.0f, 500.0f, 500.0f), 10.0f,
                                        500.0f + static_cast<float>(i)));
    }
    m_Services->SubmitLight(
        0u, MakeExtractedPointLight(4280u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 4.0f, 5.0f));
    for (uint32_t i = 281u; i < 300u; ++i)
    {
        m_Services->SubmitLight(
            0u, MakeExtractedPointLight(4000u + i, Mathematics::Vector3(500.0f, 500.0f, 500.0f), 1.0f, 1.0f));
    }
    m_Services->FinalizeWorldLights(0u);

    DDGIEmitterAreas emitterAreas;
    DDGIEmitterMaterials emitterMaterials;
    std::vector<DDGIProbeFeatureTestAccess::PackedLight> packedHw;
    std::vector<GIWorldLightGrid::LightInput> gridInputs;
    DDGIProbeFeatureTestAccess::GatherProbeLights(*m_Services, 0u, {}, /*useHardware=*/true, emitterAreas,
                                                  emitterMaterials, packedHw, gridInputs);
    ASSERT_EQ(packedHw.size(), 300u) << "HW production gather must retain >256 lights up to 1,024";
    ASSERT_EQ(gridInputs.size(), 300u);
    ASSERT_EQ(gridInputs[280].StableKey, 4280u) << "room light must sort to index 280 (>256)";
    EXPECT_EQ(gridInputs[280].LightIndex, 280u);

    std::vector<DDGIProbeFeatureTestAccess::PackedLight> packedSw;
    std::vector<GIWorldLightGrid::LightInput> gridSw;
    DDGIProbeFeatureTestAccess::GatherProbeLights(*m_Services, 0u, {}, /*useHardware=*/false, emitterAreas,
                                                  emitterMaterials, packedSw, gridSw);
    EXPECT_EQ(packedSw.size(), 256u) << "SW production gather must remain capped at 256 lights";
    EXPECT_TRUE(gridSw.empty());

    const GridReadback rb = RunBuildAndReadback(gridInputs, Mathematics::Vector3(0.0f, 0.0f, 0.0f), true);
    const uint32_t cellIdx =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));
    ASSERT_GT(rb.Meta.size(), cellIdx);
    ASSERT_EQ(rb.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellCountMask, 1u);
    EXPECT_EQ(rb.Indices[cellIdx * 64u], 280u)
        << "light 280 gathered through production DDGIProbeFeature must populate cell (0,0,0)";

    // Verify 1,100 world lights cap cleanly at kMaxGridLights (1,024) on HW.
    m_Services->BeginWorldDrawFrame();
    for (uint32_t i = 0u; i < 1100u; ++i)
    {
        m_Services->SubmitLight(
            0u, MakeExtractedPointLight(8000u + i, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 4.0f, 2.0f));
    }
    m_Services->FinalizeWorldLights(0u);
    DDGIProbeFeatureTestAccess::GatherProbeLights(*m_Services, 0u, {}, /*useHardware=*/true, emitterAreas,
                                                  emitterMaterials, packedHw, gridInputs);
    EXPECT_EQ(packedHw.size(), GIWorldLightGrid::kMaxGridLights);
    EXPECT_EQ(gridInputs.size(), GIWorldLightGrid::kMaxGridLights);
}

TEST_F(GIWorldLightGridGpuTest, HardwareTraceEvaluatesLightGridTemporalOverrideAndLight280)
{
    struct ScopedRestoreCacheEnabled
    {
        bool Previous = GIWorldRadianceCache::IsEnabled();
        ~ScopedRestoreCacheEnabled() { GIWorldRadianceCache::SetEnabled(Previous); }
    } restoreEnabled;
    GIWorldRadianceCache::SetEnabled(true);

    ASSERT_TRUE(m_Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(m_Device.get()));
    auto& lightGrid = m_Services->EnsureFeature<GIWorldLightGrid>();
    ASSERT_TRUE(lightGrid.Initialize(m_Device.get()));
    GIWorldLightGridTestAccess::SetTier(lightGrid, GIWorldLightGrid::Tier::T3);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    MaterialDocument floorDoc = MaterialDocument::CreateDefaultPBR("TraceFloorWhite");
    Material* floorMat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), floorDoc);
    ASSERT_NE(floorMat, nullptr);
    const Mathematics::Vector4 white(1.0f, 1.0f, 1.0f, 1.0f);
    floorMat->SetVector(HashStringId("baseColor"), white.v, 4u);
    floorMat->SetFloat(HashStringId("metallic"), 0.0f);
    floorMat->SetFloat(HashStringId("roughness"), 1.0f);

    const MeshGPUHandle floorHandle = m_Services->GetMeshGPURegistry().RegisterSubmesh(
        {GUID::Generate(), 0u}, MakeFlatFloorQuad(6.0f), /*retainCpuMesh=*/true);
    const MeshGPUEntry* floorEntry = m_Services->GetMeshGPURegistry().Find(floorHandle);
    ASSERT_NE(floorEntry, nullptr);
    ASSERT_NE(floorEntry->gpuMeshIndex, ~0u);

    GPUInstance floorInst{};
    floorInst.transform = Mathematics::Matrix4x4::Identity();
    floorInst.normalMatrixCol0 = Mathematics::Vector3(1.0f, 0.0f, 0.0f);
    floorInst.normalMatrixCol1 = Mathematics::Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    floorInst.normalMatrixCol2 = Mathematics::Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    floorInst.boundingCenter = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    floorInst.boundingRadius = 9.0f;
    floorInst.meshIndex = floorEntry->gpuMeshIndex;
    floorInst.materialIndex = floorMat->GetGpuSceneMaterialIndex();
    floorInst.runtimeId = 1u;
    m_Services->GetGPUScene()->AddInstance(floorInst);

    DDGIProbeFeature feature;
    ASSERT_TRUE(feature.Initialize(m_Device.get(), sceneAS, m_Services->GetGPUScene(),
                                   &m_Services->GetMeshGPURegistry(), &m_Services->Materials()));
    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.WorldId = 0u;
    volume.GridMinWS = Mathematics::Vector3(-1.0f, 0.5f, -1.0f);
    volume.GridSizeWS = Mathematics::Vector3(2.0f, 2.0f, 2.0f);
    volume.ProbesLongAxis = 2;
    volume.RaysPerProbe = 64;
    volume.ProbePlacement = Components::DDGIProbePlacement::Grid;
    volume.ClassifyStrength = 0.0f;
    volume.SkyIntensity = 0.0f;
    volume.BounceIntensity = 0.0f;
    volume.EnableFineCascade = false;
    volume.ContinuousSolve = true;
    volume.JitterMode = Components::DDGIJitterMode::Gated;
    feature.SetActiveVolume(volume);

    auto& radianceCache = m_Services->EnsureFeature<GIWorldRadianceCache>();
    ASSERT_TRUE(radianceCache.Initialize(m_Device.get()));
    GIWorldRadianceCacheTestAccess::SetTier(radianceCache, GIWorldRadianceCache::Tier::T3);

    uint32_t writePoolFrame = 0u;
    const ExtractedLight steadyLamp =
        MakeExtractedPointLight(7001u, Mathematics::Vector3(0.0f, 3.0f, 0.0f), 15.0f, 10.0f);
    std::vector<Mathematics::Vector4> rays;
    // Frames 0..4: claim HW lane, build BLAS + TLAS, create cache cells, and settle lightMean at intensity 10.
    for (uint32_t warmup = 0u; warmup < 5u; ++warmup)
        rays = StepHardwareTraceAndReadRays(feature, *sceneAS, {steadyLamp}, writePoolFrame);

    uint32_t steadyHits = 0u;
    const double steadyRad = SumHitRedRadiance(rays, steadyHits);
    ASSERT_GT(steadyHits, 0u) << "ddgi_trace_hw must hit the floor quad";
    ASSERT_GT(steadyRad, 0.1) << "steady light grid -> cache -> trace must produce non-zero floor radiance";

    // 300 lights where indices 0..279 are higher-contribution far lights and index 280 is steadyLamp.
    // Run 6 frames while settled at intensity 10: if light 280 were dropped by the old 256 cap,
    // cell lightMean would decay toward 0; preserving light 280 keeps radiance at 1.0x.
    std::vector<ExtractedLight> manyLights;
    manyLights.reserve(300u);
    for (uint32_t i = 0u; i < 280u; ++i)
    {
        manyLights.push_back(MakeExtractedPointLight(
            7500u + i, Mathematics::Vector3(500.0f, 500.0f, 500.0f), 20.0f,
            500.0f + static_cast<float>(i)));
    }
    manyLights.push_back(steadyLamp);  // sorts to index 280 (> 256)
    for (uint32_t i = 281u; i < 300u; ++i)
    {
        manyLights.push_back(
            MakeExtractedPointLight(7500u + i, Mathematics::Vector3(500.0f, 500.0f, 500.0f), 1.0f, 1.0f));
    }
    for (uint32_t step = 0u; step < 6u; ++step)
        rays = StepHardwareTraceAndReadRays(feature, *sceneAS, manyLights, writePoolFrame);
    const auto finalizedLights = m_Services->GetWorldLights(0u);
    ASSERT_EQ(finalizedLights.size(), 300u);
    ASSERT_EQ(finalizedLights[280].SortId, steadyLamp.SortId)
        << "steadyLamp must sit at index 280 (>256) during GPU trace";
    uint32_t manyHits = 0u;
    const double manyRad = SumHitRedRadiance(rays, manyHits);
    ASSERT_EQ(manyHits, steadyHits);
    EXPECT_NEAR(manyRad / steadyRad, 1.0, 0.08)
        << "light 280 past the old 256 cap must shade hits through GIWorldLightGrid and GIWorldRadianceCache";

    // 1.5x intensity change (10 -> 15, <= 1.7x): GI.CacheShade reads damped MeanIntensity without reset,
    // so after 6 ticks DDGI.TraceHW rises measurably above 1.0x while staying far below raw 1.5x.
    ExtractedLight emaLamp = steadyLamp;
    emaLamp.intensity = 15.0f;
    for (uint32_t step = 0u; step < 6u; ++step)
        rays = StepHardwareTraceAndReadRays(feature, *sceneAS, {emaLamp}, writePoolFrame);
    uint32_t emaHits = 0u;
    const double emaRad = SumHitRedRadiance(rays, emaHits);
    ASSERT_EQ(emaHits, steadyHits);
    EXPECT_GT(emaRad / steadyRad, 1.01)
        << "GI.CacheShade must incorporate increased ge_giLightTemporal.MeanIntensity";
    EXPECT_LT(emaRad / steadyRad, 1.15)
        << "1.5x step below 1.7x must stay damped by EMA and cell lightMean rather than jumping to 1.5x";

    // >1.7x step (mean ~11.2 -> 30): GIWorldLightGrid sets RESET_THIS_FRAME, GI.CacheShade resets lightN=0
    // and writes 3.0x immediately, observed on the following trace tick.
    ExtractedLight snapLamp = steadyLamp;
    snapLamp.intensity = 30.0f;
    StepHardwareTraceAndReadRays(feature, *sceneAS, {snapLamp}, writePoolFrame);
    rays = StepHardwareTraceAndReadRays(feature, *sceneAS, {snapLamp}, writePoolFrame);
    uint32_t snapHits = 0u;
    const double snapRad = SumHitRedRadiance(rays, snapHits);
    ASSERT_EQ(snapHits, steadyHits);
    EXPECT_NEAR(snapRad / steadyRad, 3.0, 0.08)
        << "step > 1.7x must reset cell lightMean and snap trace radiance to 3.0x immediately";
}

TEST_F(GIWorldLightGridGpuTest, MultiWorldIsolationDoesNotLeakHistoryCooldownOrBuffers)
{
    constexpr uint64_t kWorldA = 101u;
    constexpr uint64_t kWorldB = 202u;
    const Mathematics::Vector3 anchor(0.0f, 0.0f, 0.0f);
    const Mathematics::Vector3 pos(0.5f, 0.5f, 0.5f);
    const uint32_t cellIdx =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));

    const auto lightA1 = MakePointLight(777u, 0u, pos, 4.0f, 1.0f);
    const auto lightB1 = MakePointLight(777u, 0u, pos, 4.0f, 5.0f);
    m_Frame->BeginFrame(++m_RgFrameIndex);
    const auto bindA1 = m_Grid.DeclareBuildPassWithLights(
        *m_Frame, std::span<const GIWorldLightGrid::LightInput>(&lightA1, 1u), anchor, kWorldA);
    const auto bindB1 = m_Grid.DeclareBuildPassWithLights(
        *m_Frame, std::span<const GIWorldLightGrid::LightInput>(&lightB1, 1u), anchor, kWorldB);
    ASSERT_TRUE(bindA1.Valid);
    ASSERT_TRUE(bindB1.Valid);
    EXPECT_NE(bindA1.CellMetaRG.Id, bindB1.CellMetaRG.Id)
        << "distinct worlds must own separate persistent GPU CellMeta buffers";
    EXPECT_NE(bindA1.CellIndicesRG.Id, bindB1.CellIndicesRG.Id)
        << "distinct worlds must own separate persistent GPU CellIndices buffers";
    m_Frame->Execute();
    m_Device->WaitForIdle();

    EXPECT_EQ(GIWorldLightGridTestAccess::GetFrameIndex(m_Grid, kWorldA), 1u);
    EXPECT_EQ(GIWorldLightGridTestAccess::GetFrameIndex(m_Grid, kWorldB), 1u);
    ASSERT_NE(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 777u, kWorldA), nullptr);
    ASSERT_NE(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 777u, kWorldB), nullptr);
    EXPECT_FLOAT_EQ(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 777u, kWorldA)->MeanIntensity,
                    1.0f);
    EXPECT_FLOAT_EQ(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 777u, kWorldB)->MeanIntensity,
                    5.0f);

    const auto lightA2 = MakePointLight(777u, 0u, pos, 4.0f, 10.0f);
    const GridReadback rbA2 = RunBuildAndReadback(
        std::span<const GIWorldLightGrid::LightInput>(&lightA2, 1u), anchor, false, kWorldA);
    const GridReadback rbB2 = RunBuildAndReadback(
        std::span<const GIWorldLightGrid::LightInput>(&lightB1, 1u), anchor, false, kWorldB);
    EXPECT_EQ(rbA2.Meta[cellIdx].LastResetFrame, 2u);
    EXPECT_NE(rbA2.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagResetThisFrame, 0u);
    EXPECT_EQ(rbB2.Meta[cellIdx].LastResetFrame, 0u)
        << "World A cooldown reset must not leak into World B";
    EXPECT_EQ(rbB2.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagResetThisFrame, 0u);

    const GridReadback rbA3 =
        RunBuildAndReadback(std::span<const GIWorldLightGrid::LightInput>{}, anchor, false, kWorldA);
    const GridReadback rbB3 = RunBuildAndReadback(
        std::span<const GIWorldLightGrid::LightInput>(&lightB1, 1u), anchor, false, kWorldB);
    EXPECT_EQ(rbA3.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellCountMask, 0u);
    EXPECT_EQ(rbB3.Meta[cellIdx].MetaX & GIWorldLightGrid::kCellCountMask, 1u);

    m_Grid.RemoveWorld(kWorldA);
    EXPECT_EQ(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 777u, kWorldA), nullptr);
    EXPECT_NE(GIWorldLightGridTestAccess::FindLightHistory(m_Grid, 777u, kWorldB), nullptr);
}

TEST_F(GIWorldLightGridGpuTest, ToroidalScrollPreservesInteriorCooldownAndClearsBoundarySlab)
{
    std::vector<GIWorldLightGrid::LightInput> frame1 = {
        MakePointLight(2000u, 0u, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 0.4f, 1.0f),
        MakePointLight(2001u, 1u, Mathematics::Vector3(-7.5f, 0.5f, 0.5f), 0.4f, 1.0f),
    };
    RunBuildAndReadback(frame1, Mathematics::Vector3(0.0f, 0.0f, 0.0f));

    frame1[0].Intensity = 10.0f;
    frame1[1].Intensity = 10.0f;
    const GridReadback steppedRb = RunBuildAndReadback(frame1, Mathematics::Vector3(0.0f, 0.0f, 0.0f));
    const uint32_t interiorCell =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));
    const uint32_t evictedSlot =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(-8, 0, 0));
    EXPECT_EQ(steppedRb.Meta[interiorCell].LastResetFrame, 2u);
    EXPECT_EQ(steppedRb.Meta[evictedSlot].LastResetFrame, 2u);

    const uint32_t enteredSlot =
        GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(8, 0, 0));
    ASSERT_EQ(enteredSlot, evictedSlot);
    const GridReadback scrolledRb = RunBuildAndReadback(frame1, Mathematics::Vector3(1.0f, 0.0f, 0.0f));
    EXPECT_EQ(scrolledRb.Meta[interiorCell].LastResetFrame, 2u)
        << "toroidal scroll must preserve lastResetFrame for cells remaining inside the cascade";
    EXPECT_EQ(scrolledRb.Meta[enteredSlot].LastResetFrame, 0u)
        << "newly scrolled boundary slab must clear stale cooldown from the evicted opposite edge";
}

#ifdef __APPLE__
TEST(GIWorldLightGridMetalTests, NativeMetalDispatchAndTop64OverflowSucceed)
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Metal;
    desc.enableDebugLayer = false;
    auto device = DeviceFactory::CreateDevice(desc);
    ASSERT_NE(device, nullptr);
    ASSERT_TRUE(device->Initialize(desc));
    ASSERT_EQ(device->GetAPI(), GraphicsAPI::Metal);

    struct DeviceShutdownGuard
    {
        IDevice* Dev = nullptr;
        ~DeviceShutdownGuard()
        {
            if (Dev)
            {
                Dev->WaitForIdle();
                Dev->Shutdown();
            }
        }
    } deviceGuard{device.get()};

    {
        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing uploadRing(device.get(), 3u, 1024u * 1024u);
        RG::RGFrame frame(device.get(), &persistent, &transient, &uploadRing);
        GIWorldLightGrid grid;
        ASSERT_TRUE(grid.Initialize(device.get()));
        GIWorldLightGridTestAccess::SetTier(grid, GIWorldLightGrid::Tier::T3);

        BufferHandle metaRb{};
        struct ResourceGuard
        {
            IDevice* Dev = nullptr;
            BufferHandle* Rb = nullptr;
            ~ResourceGuard()
            {
                if (Dev)
                    Dev->WaitForIdle();
                if (Dev && Rb && Rb->IsValid())
                    Dev->DestroyBuffer(*Rb);
            }
        } resGuard{device.get(), &metaRb};

        std::vector<GIWorldLightGrid::LightInput> lights;
        lights.reserve(72u);
        for (uint32_t i = 0u; i < 72u; ++i)
        {
            lights.push_back(MakePointLight(3000u + i, i, Mathematics::Vector3(0.5f, 0.5f, 0.5f), 4.0f,
                                            10.0f + static_cast<float>(i)));
        }

        frame.BeginFrame(1u);
        const GIWorldLightGrid::FrameBindings bindings =
            grid.DeclareBuildPassWithLights(frame, lights, Mathematics::Vector3(0.0f, 0.0f, 0.0f));
        ASSERT_TRUE(bindings.Valid);
        metaRb = device->CreateReadbackBuffer(bindings.CellMetaBytes, "Test.MetalGridMetaRb");
        const RG::RGBuffer metaRbRG =
            frame.ImportExternalBuffer("Test.MetalGridMetaRb", metaRb, bindings.CellMetaBytes);
        frame.AddPass(
            "Test.MetalCopyGridMeta", PassPhase::kDefault,
            [bindings, metaRbRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Read(bindings.CellMetaRG, RG::RGBufferRead::CopySrc);
                p.Write(metaRbRG, RG::RGBufferWrite::CopyDst);
            },
            [bindings, metaRb](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(ctx.GetBuffer(bindings.CellMetaRG), metaRb, bindings.CellMetaBytes);
            });
        frame.Execute();
        device->WaitForIdle();

        std::vector<CellMetaReadback> meta(bindings.CellMetaBytes / sizeof(CellMetaReadback));
        if (void* mapped = device->MapBuffer(metaRb))
        {
            std::memcpy(meta.data(), mapped, bindings.CellMetaBytes);
            device->UnmapBuffer(metaRb);
        }
        const uint32_t cellIdx =
            GIWorldLightGridTestAccess::ComputeToroidalCellIndex(0u, Mathematics::Vector3Int(0, 0, 0));
        EXPECT_EQ(meta[cellIdx].MetaX & GIWorldLightGrid::kCellCountMask, 64u);
        EXPECT_NE(meta[cellIdx].MetaX & GIWorldLightGrid::kCellFlagOverflowed, 0u);
    }
}
#endif
