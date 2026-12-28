// Unit tests for test-support GI gate metrics (M1-M10), per-tier budget tables, streaming M4/M4c
// accumulators, reprojected M4b, per-pixel M6, and gather noise prediction, plus live
// GIReferencePathTracer GPU validation scenes (closed box, color bleed, thin-wall rooms with
// 1-spp reference noise predictor + streaming EMA check, outdoor terrain/water with air points,
// and 1,000 km far-sector parity).

#include <gtest/gtest.h>

#include "Assets/ModelAsset.h"
#include "CBTTerrain/GITerrainClipmap.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/GITraceSceneFeature.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Terrain/Terrain.h"
#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "GIGate/GIGateMetrics.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanRenderFeature.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGWindowFrame.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainService.h"
#include "Types/Color.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::ColorLinear;
using GameEngine::Engine::Renderer::ComputeReprojectedMeanFrameDiff;
using GameEngine::Engine::Renderer::EvaluateAirPointMeanRelativeError;
using GameEngine::Engine::Renderer::EvaluateCutRecoveryFromReadbacks;
using GameEngine::Engine::Renderer::EvaluateCutRecoveryM5b;
using GameEngine::Engine::Renderer::EvaluateFallbackShareM10;
using GameEngine::Engine::Renderer::EvaluateGatherArmNoisePrediction;
using GameEngine::Engine::Renderer::EvaluateGIGateReport;
using GameEngine::Engine::Renderer::EvaluateIrradianceAgainstReference;
using GameEngine::Engine::Renderer::EvaluateIrradianceError;
using GameEngine::Engine::Renderer::EvaluateLeakRatio;
using GameEngine::Engine::Renderer::EvaluateLeakRatioFromImages;
using GameEngine::Engine::Renderer::EvaluateMemoryBudget;
using GameEngine::Engine::Renderer::EvaluateMotionStabilityRatioM4b;
using GameEngine::Engine::Renderer::EvaluateMovingSunStabilityFromReadbacks;
using GameEngine::Engine::Renderer::EvaluateMovingSunStabilityM4c;
using GameEngine::Engine::Renderer::EvaluateReprojectedMotionStabilityM4b;
using GameEngine::Engine::Renderer::EvaluateStepResponseFrames;
using GameEngine::Engine::Renderer::EvaluateStepResponseFromReadbacks;
using GameEngine::Engine::Renderer::EvaluateSunLagFromReadbacks;
using GameEngine::Engine::Renderer::EvaluateSunLagM6;
using GameEngine::Engine::Renderer::EvaluateTemporalStabilityFromReadbacks;
using GameEngine::Engine::Renderer::EvaluateTemporalStabilityM4;
using GameEngine::Engine::Renderer::ExtractedLight;
using GameEngine::Engine::Renderer::GetGIGateThresholds;
using GameEngine::Engine::Renderer::GICutRecoveryResult;
using GameEngine::Engine::Renderer::GIFallbackCountsSample;
using GameEngine::Engine::Renderer::GIFallbackShareResult;
using GameEngine::Engine::Renderer::GIGateCheckStatus;
using GameEngine::Engine::Renderer::GIGateConfig;
using GameEngine::Engine::Renderer::GIGatePreset;
using GameEngine::Engine::Renderer::GIGateReport;
using GameEngine::Engine::Renderer::GIGateResolutionSize;
using GameEngine::Engine::Renderer::GIGateSample;
using GameEngine::Engine::Renderer::GIGateThresholds;
using GameEngine::Engine::Renderer::GIGateTier;
using GameEngine::Engine::Renderer::GIGatherNoisePrediction;
using GameEngine::Engine::Renderer::GIIrradianceErrorResult;
using GameEngine::Engine::Renderer::GILeakRatioResult;
using GameEngine::Engine::Renderer::GIM4cStreamingAccumulator;
using GameEngine::Engine::Renderer::GIM4StreamingAccumulator;
using GameEngine::Engine::Renderer::GIMemoryBudgetResult;
using GameEngine::Engine::Renderer::GIMemoryUsageSample;
using GameEngine::Engine::Renderer::GIMotionFrame;
using GameEngine::Engine::Renderer::GIMovingSunStabilityResult;
using GameEngine::Engine::Renderer::GIRatioMetricResult;
using GameEngine::Engine::Renderer::GIReferenceAirPoint;
using GameEngine::Engine::Renderer::GIReferenceMode;
using GameEngine::Engine::Renderer::GIReferencePathTracer;
using GameEngine::Engine::Renderer::GIReferenceReadbackResult;
using GameEngine::Engine::Renderer::GIReferenceSessionConfig;
using GameEngine::Engine::Renderer::GIStepResponseResult;
using GameEngine::Engine::Renderer::GISunLagResult;
using GameEngine::Engine::Renderer::GITemporalStabilityResult;
using GameEngine::Engine::Renderer::Material;
using GameEngine::Engine::Renderer::PredictGatherArmNoiseFromReadbacks;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::SceneAccelerationStructureService;
using GameEngine::Engine::Renderer::SetCameraEye;
using GameEngine::Mathematics::MakeLookAtLH;
using GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector4;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Mathematics::kWorldSectorSize;

namespace
{

constexpr uint64_t kBytesPerMiBU64 = 1024ull * 1024ull;
// G1 lit room is 4 m wide; window sits 0.02 m inside the outer wall, so distance to the shared wall is 3.98 m.
// A centered square of half-size 1.16 m covers 4 * atan(a*b / (d * sqrt(d^2 + a^2 + b^2))) / (2*pi) = 4.99% of the hemisphere.
constexpr float kG1WindowHalfSizeMeters = 1.16f;
constexpr float kG1WindowDistanceMeters = 3.98f;

template <typename CleanupFn>
class ScopeGuard
{
  public:
    explicit ScopeGuard(CleanupFn&& cleanup) : m_Cleanup(std::move(cleanup)) {}
    ~ScopeGuard() { m_Cleanup(); }
    ScopeGuard(const ScopeGuard&) = delete;
    ScopeGuard& operator=(const ScopeGuard&) = delete;

  private:
    CleanupFn m_Cleanup;
};

template <typename CleanupFn>
ScopeGuard<CleanupFn> MakeScopeGuard(CleanupFn&& cleanup)
{
    return ScopeGuard<CleanupFn>(std::move(cleanup));
}

uint64_t NextSplitMix64(uint64_t& state)
{
    state += 0x9E3779B97F4A7C15ull;
    uint64_t z = state;
    z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31u);
}

GIReferenceReadbackResult MakeSolidReadback(uint32_t width, uint32_t height,
                                            const ColorLinear& color)
{
    GIReferenceReadbackResult result{};
    result.Mode = GIReferenceMode::IndirectDiffuse;
    result.Width = width;
    result.Height = height;
    result.SampleCount = 1u;
    result.Pixels.assign(static_cast<size_t>(width) * static_cast<size_t>(height), color);
    result.MeanLuminance = static_cast<double>(GameEngine::ColorUtils::LinearRec709Luminance(color));
    return result;
}

GIGateSample MakeAllPassingSample(uint32_t m4WindowFrames = 1280u)
{
    GIGateSample sample{};
    sample.Irradiance = GIIrradianceErrorResult{0.05, 0.02, 1.01, 101.0, 100.0, 16u, 0u, true};
    sample.ThinWallLeak = GILeakRatioResult{0.01, 0.01, 1.0, 16u, 16u, true};
    sample.ThickWallLeak = GILeakRatioResult{0.005, 0.005, 1.0, 16u, 16u, true};
    sample.CellLeak = GILeakRatioResult{0.01, 0.01, 1.0, 16u, 16u, true};
    sample.TemporalStability = GITemporalStabilityResult{0.004, 0.005, 0.002, 16u, m4WindowFrames, true};
    sample.MotionStability = GIRatioMetricResult{1.2, 0.012, 0.010, 16u, 16u, true};
    sample.MovingSunStability = GIMovingSunStabilityResult{0.005, 1.25, 10u, 16u, true};
    sample.FirstBounceResponse = GIStepResponseResult{11u, true, true};
    sample.AllBouncesResponse = GIStepResponseResult{45u, true, true};
    sample.CutRecovery = GICutRecoveryResult{true, 10u, true, true};
    sample.SunLagFastDay = GISunLagResult{1.5, 30u, 0u, 0.04, 0u, 4u, true};
    sample.SunLagSlowDay = GISunLagResult{0.20, 48u, 0u, 0.04, 0u, 4u, true};
    sample.StillGpuTimeMs = 1.4;
    sample.AnimatedDayGpuTimeMs = 1.45;
    sample.MemoryUsage = GIMemoryUsageSample{60ull * kBytesPerMiBU64, 20ull * kBytesPerMiBU64};
    sample.SmallEmitterNoise = 0.015;
    sample.FallbackCounts = GIFallbackCountsSample{120u, 1000u};
    return sample;
}

CameraData MakeGateCamera(const Vector3& eye, const Vector3& target, const Vector3& up,
                          float fovYRadians, float aspect, float nearZ = 0.05f, float farZ = 200.0f)
{
    CameraData camera{};
    const Matrix4x4 view = MakeLookAtLH(eye, target, up);
    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(fovYRadians, aspect, nearZ, farZ);
    camera.view = view;
    camera.proj = proj;
    camera.viewProj = proj * view;
    camera.viewRel = view;
    camera.viewProjRel = camera.viewProj;
    camera.cameraPos = Vector4(eye.x, eye.y, eye.z, 0.0f);
    SetCameraEye(camera, WorldPosition(static_cast<double>(eye.x), static_cast<double>(eye.y),
                                       static_cast<double>(eye.z)));
    return camera;
}

std::unique_ptr<IDevice> CreateGateRayQueryDevice(std::string& outSkipReason)
{
    auto device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!device)
    {
        outSkipReason = "No hardware ray-query device available on this host";
        return nullptr;
    }
    if (device->GetAPI() == GraphicsAPI::Vulkan && !device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        outSkipReason = "Vulkan validation layer unavailable";
        return nullptr;
    }
    return device;
}

void ShutdownGateDevice(IDevice* device)
{
    if (!device)
        return;
    device->WaitForIdle();
    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        EXPECT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
    device->Shutdown();
}

void AppendMeshQuad(GameEngine::Mesh& mesh, const Vector3& center, const Vector3& axisU,
                    float halfU, const Vector3& axisV, float halfV)
{
    const auto base = static_cast<uint32_t>(mesh.Vertices.size());
    const std::array<Vector3, 4> corners{
        center - axisU * halfU - axisV * halfV,
        center + axisU * halfU - axisV * halfV,
        center + axisU * halfU + axisV * halfV,
        center - axisU * halfU + axisV * halfV,
    };
    const std::array<Vector2, 4> uvs{
        Vector2(0.0f, 0.0f),
        Vector2(1.0f, 0.0f),
        Vector2(1.0f, 1.0f),
        Vector2(0.0f, 1.0f),
    };
    for (size_t i = 0u; i < 4u; ++i)
    {
        GameEngine::Vertex v{};
        v.Position[0] = corners[i].x;
        v.Position[1] = corners[i].y;
        v.Position[2] = corners[i].z;
        v.TexCoords[0] = uvs[i].x;
        v.TexCoords[1] = uvs[i].y;
        mesh.Vertices.push_back(v);
    }
    const std::array<uint32_t, 6> quadIdx{0u, 1u, 2u, 0u, 2u, 3u};
    for (uint32_t idx : quadIdx)
        mesh.Indices.push_back(base + idx);
}

// Appends a watertight outward-facing axis-aligned box spanning [minPt, maxPt].
void AppendOutwardBox(GameEngine::Mesh& mesh, const Vector3& minPt, const Vector3& maxPt)
{
    const Vector3 center = (minPt + maxPt) * 0.5f;
    const Vector3 half = (maxPt - minPt) * 0.5f;
    // +X face (normal +X): cross((0,1,0), (0,0,1)) = (+1,0,0)
    AppendMeshQuad(mesh, Vector3(maxPt.x, center.y, center.z), Vector3(0.0f, 1.0f, 0.0f), half.y,
                   Vector3(0.0f, 0.0f, 1.0f), half.z);
    // -X face (normal -X): cross((0,0,1), (0,1,0)) = (-1,0,0)
    AppendMeshQuad(mesh, Vector3(minPt.x, center.y, center.z), Vector3(0.0f, 0.0f, 1.0f), half.z,
                   Vector3(0.0f, 1.0f, 0.0f), half.y);
    // +Y face (normal +Y): cross((0,0,1), (1,0,0)) = (0,+1,0)
    AppendMeshQuad(mesh, Vector3(center.x, maxPt.y, center.z), Vector3(0.0f, 0.0f, 1.0f), half.z,
                   Vector3(1.0f, 0.0f, 0.0f), half.x);
    // -Y face (normal -Y): cross((1,0,0), (0,0,1)) = (0,-1,0)
    AppendMeshQuad(mesh, Vector3(center.x, minPt.y, center.z), Vector3(1.0f, 0.0f, 0.0f), half.x,
                   Vector3(0.0f, 0.0f, 1.0f), half.z);
    // +Z face (normal +Z): cross((1,0,0), (0,1,0)) = (0,0,+1)
    AppendMeshQuad(mesh, Vector3(center.x, center.y, maxPt.z), Vector3(1.0f, 0.0f, 0.0f), half.x,
                   Vector3(0.0f, 1.0f, 0.0f), half.y);
    // -Z face (normal -Z): cross((0,1,0), (1,0,0)) = (0,0,-1)
    AppendMeshQuad(mesh, Vector3(center.x, center.y, minPt.z), Vector3(0.0f, 1.0f, 0.0f), half.y,
                   Vector3(1.0f, 0.0f, 0.0f), half.x);
}

GameEngine::Mesh BuildInwardCubeMesh(float halfExtent, const char* name)
{
    GameEngine::Mesh mesh{};
    mesh.Name = name;
    // +X wall (inward -X)
    AppendMeshQuad(mesh, Vector3(halfExtent, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), halfExtent,
                   Vector3(0.0f, 1.0f, 0.0f), halfExtent);
    // -X wall (inward +X)
    AppendMeshQuad(mesh, Vector3(-halfExtent, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), halfExtent,
                   Vector3(0.0f, 0.0f, 1.0f), halfExtent);
    // +Y ceiling (inward -Y)
    AppendMeshQuad(mesh, Vector3(0.0f, halfExtent, 0.0f), Vector3(1.0f, 0.0f, 0.0f), halfExtent,
                   Vector3(0.0f, 0.0f, 1.0f), halfExtent);
    // -Y floor (inward +Y)
    AppendMeshQuad(mesh, Vector3(0.0f, -halfExtent, 0.0f), Vector3(0.0f, 0.0f, 1.0f), halfExtent,
                   Vector3(1.0f, 0.0f, 0.0f), halfExtent);
    // +Z wall (inward -Z)
    AppendMeshQuad(mesh, Vector3(0.0f, 0.0f, halfExtent), Vector3(0.0f, 1.0f, 0.0f), halfExtent,
                   Vector3(1.0f, 0.0f, 0.0f), halfExtent);
    // -Z wall (inward +Z)
    AppendMeshQuad(mesh, Vector3(0.0f, 0.0f, -halfExtent), Vector3(1.0f, 0.0f, 0.0f), halfExtent,
                   Vector3(0.0f, 1.0f, 0.0f), halfExtent);
    return mesh;
}

GameEngine::Mesh BuildSingleQuadMesh(const char* name, const Vector3& center, const Vector3& axisU,
                                     float halfU, const Vector3& axisV, float halfV)
{
    GameEngine::Mesh mesh{};
    mesh.Name = name;
    AppendMeshQuad(mesh, center, axisU, halfU, axisV, halfV);
    return mesh;
}

uint32_t RegisterGateMesh(RenderServices& services, const GameEngine::Mesh& mesh)
{
    const auto handle =
        services.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0u}, mesh, false);
    const auto* entry = services.GetMeshGPURegistry().Find(handle);
    EXPECT_NE(entry, nullptr) << mesh.Name;
    return entry ? entry->gpuMeshIndex : 0u;
}

uint32_t RegisterGateMaterial(RenderServices& services, const char* name,
                              const ColorLinear& baseColor,
                              const ColorLinear& emissiveColor = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),
                              float emissionScale = 0.0f)
{
    GameEngine::MaterialDocument doc = GameEngine::MaterialDocument::CreateDefaultPBR(name);
    doc.properties["baseColor"] =
        std::vector<float>{baseColor.r, baseColor.g, baseColor.b, baseColor.a};
    doc.properties["emissive"] =
        std::vector<float>{emissiveColor.r, emissiveColor.g, emissiveColor.b};
    doc.properties["emissionLuminance"] =
        emissionScale * GameEngine::Components::kReferenceWhiteNits;
    Material* mat =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), doc);
    EXPECT_NE(mat, nullptr) << name;
    return mat ? mat->GetGpuSceneMaterialIndex() : 0u;
}

GPUInstance MakeGateInstance(uint32_t meshIndex, uint32_t materialIndex,
                             const GameEngine::Mathematics::Vector3Int& sector = {0, 0, 0})
{
    GPUInstance inst{};
    inst.transform = Matrix4x4::Identity();
    inst.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
    inst.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    inst.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    inst.meshIndex = meshIndex;
    inst.materialIndex = materialIndex;
    inst.boundingRadius = 64.0f;
    PackSector(sector.x, sector.y, sector.z, inst.sectorPacked[0], inst.sectorPacked[1]);
    return inst;
}

ExtractedLight MakePointLamp(const Vector3& positionWS, const ColorLinear& color, float intensity,
                             float range)
{
    ExtractedLight lamp{};
    lamp.type = GameEngine::Components::LightType::Point;
    lamp.positionWS = WorldPosition(static_cast<double>(positionWS.x),
                                    static_cast<double>(positionWS.y),
                                    static_cast<double>(positionWS.z));
    lamp.color[0] = color.r;
    lamp.color[1] = color.g;
    lamp.color[2] = color.b;
    lamp.intensity = intensity;
    lamp.range = range;
    return lamp;
}

ExtractedLight MakeSunLight(const Vector3& directionToGround, const ColorLinear& color,
                            float intensity)
{
    ExtractedLight sun{};
    sun.type = GameEngine::Components::LightType::Directional;
    const Vector3 dir = directionToGround.NormalizeOr(Vector3(0.0f, -1.0f, 0.0f));
    sun.directionWS[0] = dir.x;
    sun.directionWS[1] = dir.y;
    sun.directionWS[2] = dir.z;
    sun.color[0] = color.r;
    sun.color[1] = color.g;
    sun.color[2] = color.b;
    sun.intensity = intensity;
    return sun;
}

void RunIndoorReferenceCapture(IDevice& device, RenderGraph::RGFrame& frame, uint64_t& nextFrameIdx,
                               RenderServices& services, SceneAccelerationStructureService& sceneAS,
                               GIReferencePathTracer& tracer, const GIReferenceSessionConfig& cfg,
                               std::span<const ExtractedLight> lights,
                               GIReferenceReadbackResult& outResult)
{
    ASSERT_TRUE(tracer.StartSession(cfg));
    bool consumed = false;
    const uint32_t maxTicks =
        std::max<uint32_t>(12u, (cfg.TargetSamples + cfg.SamplesPerFrame - 1u) / cfg.SamplesPerFrame + 8u);
    for (uint32_t tick = 0u; tick < maxTicks && !consumed; ++tick, ++nextFrameIdx)
    {
        frame.BeginFrame(nextFrameIdx);
        services.BeginWorldDrawFrame();
        services.ResetWorldLights(cfg.WorldId);
        for (const ExtractedLight& light : lights)
            services.SubmitLight(cfg.WorldId, light);
        services.FinalizeWorldLights(cfg.WorldId);
        services.Materials().FinalizeFrameBuffers();
        sceneAS.BeginFrame();
        if (tracer.GetStatus().Complete)
            ASSERT_TRUE(tracer.RequestReadback());
        tracer.TickAccumulate(frame, services, sceneAS.BlasBecameReadyThisFrame());
        frame.Execute();
        tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        device.WaitForIdle();
        consumed = tracer.TryConsumeReadback(outResult);
    }
    ASSERT_TRUE(consumed) << "GIReferencePathTracer readback did not complete within tick budget";
    tracer.StopSession();
}

TextureHandle UploadOutdoorRidgeHeightmap(IDevice& device, uint32_t side)
{
    std::vector<float> heights(static_cast<size_t>(side) * side, 0.0f);
    for (uint32_t z = 0u; z < side; ++z)
    {
        for (uint32_t x = 0u; x < side; ++x)
        {
            const float dx = static_cast<float>(x) - static_cast<float>(side) * 0.5f;
            heights[static_cast<size_t>(z) * side + x] = 0.45f * std::exp(-0.5f * dx * dx / 64.0f);
        }
    }
    TextureDesc td{};
    td.width = side;
    td.height = side;
    td.depth = 1u;
    td.mipLevels = 1u;
    td.arrayLayers = 1u;
    td.sampleCount = 1u;
    td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    td.debugName = "GIGate.Outdoor.Height";
    const TextureHandle tex = device.CreateTexture(td);
    if (!tex.IsValid())
        return {};

    BufferDesc bd{};
    bd.size = heights.size() * sizeof(float);
    bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc | BufferUsage::TransferDst);
    bd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle staging = device.CreateBuffer(bd);
    device.UpdateBuffer(staging, 0u, bd.size, heights.data());

    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    const size_t rowPitch = static_cast<size_t>(side) * sizeof(float);
    cl->CopyBufferToTextureSubresource(staging, tex, 0u, 0u, side, side, 0u, rowPitch, 1u, 0u, 0u, 0u,
                                       ResourceState::Undefined);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest,
                                                      ResourceState::ShaderResource));
    cl->End();
    device.ExecuteCommandLists({cl.get()});
    device.WaitForIdle();
    device.DestroyBuffer(staging);
    return tex;
}

GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint MakeOutdoorGateBlueprint()
{
    using GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint;
    RenderPipelineBlueprint bp;
    bp.pipelineName = "GIGateOutdoorScene";

    RenderPipelineBlueprint::Pass uploadPass;
    uploadPass.id = "Upload";
    uploadPass.type = "TerrainUpload";
    uploadPass.enabled = true;
    uploadPass.perView = true;
    uploadPass.passJson = R"({"id":"Upload","type":"TerrainUpload"})";
    bp.passes.push_back(uploadPass);

    RenderPipelineBlueprint::Pass terrainPass;
    terrainPass.id = "Terrain";
    terrainPass.type = "CBTRender";
    terrainPass.enabled = true;
    terrainPass.perView = true;
    terrainPass.passJson = R"({"id":"Terrain","type":"CBTRender"})";
    bp.passes.push_back(terrainPass);

    RenderPipelineBlueprint::Pass worldPass;
    worldPass.id = "World";
    worldPass.type = "WorldRender";
    worldPass.enabled = true;
    worldPass.perView = true;
    worldPass.passJson = R"({"id":"World","type":"WorldRender"})";
    bp.passes.push_back(worldPass);

    bp.outputs.push_back({"FinalColor", "View.Resolve"});
    return bp;
}

void RunOutdoorGateCapture(IDevice& device, RenderGraph::RGFrame& frame, uint64_t& nextFrameIdx,
                           RenderServices& services, SceneAccelerationStructureService& sceneAS,
                           GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance& pipeline,
                           GIReferencePathTracer& tracer, ViewId viewId,
                           const TextureDesc& colorDesc, const TextureDesc& depthDesc,
                           const ExtractedLight& sun, const GIReferenceSessionConfig& cfg,
                           GIReferenceReadbackResult& outResult)
{
    using GameEngine::Engine::Renderer::Pipeline::ViewTargetsRG;
    ASSERT_TRUE(tracer.StartSession(cfg));
    bool consumed = false;
    for (uint32_t tick = 0u; tick < 16u && !consumed; ++tick, ++nextFrameIdx)
    {
        frame.BeginFrame(nextFrameIdx);
        const RenderGraph::RGTexture color =
            frame.ImportPersistentTexture("GIGateOutdoor.Color", colorDesc);
        const RenderGraph::RGTexture depth =
            frame.ImportPersistentTexture("GIGateOutdoor.Depth", depthDesc);
        services.BeginWorldDrawFrame();
        services.ResetWorldLights(cfg.WorldId);
        services.SubmitLight(cfg.WorldId, sun);
        services.FinalizeWorldLights(cfg.WorldId);
        services.Materials().FinalizeFrameBuffers();
        services.BuildWorldBatchKeys();
        sceneAS.BeginFrame();

        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
        const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                          services.Views().GetViews().end());
        pipeline.Declare(frame, targets, views);

        if (tracer.GetStatus().Complete)
            ASSERT_TRUE(tracer.RequestReadback());
        tracer.TickAccumulate(frame, services, sceneAS.BlasBecameReadyThisFrame());
        frame.MarkOutput(color);
        frame.Execute();
        tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        device.WaitForIdle();
        consumed = tracer.TryConsumeReadback(outResult);
    }
    ASSERT_TRUE(consumed) << "outdoor GIReferencePathTracer capture did not resolve";
    tracer.StopSession();
}

void PopulateThinWallRoomsScene(RenderServices& services, float wallThickness,
                                bool includeSharedWall, bool includeWindowEmitter)
{
    const float halfT = wallThickness * 0.5f;
    const float roomLen = 4.0f;
    const float roomHeight = 3.0f;
    const float minX = -roomLen - halfT;
    const float maxX = roomLen + halfT;
    const float midX = 0.0f;
    const float halfSpanX = roomLen + halfT;

    // Continuous shell: floor, ceiling, front, back, and outer end walls span past the shared wall.
    GameEngine::Mesh shellMesh{};
    shellMesh.Name = "ThinWallRoomsShell";
    // Floor (y = 0, normal +Y)
    AppendMeshQuad(shellMesh, Vector3(midX, 0.0f, 2.0f), Vector3(0.0f, 0.0f, 1.0f), 2.0f,
                   Vector3(1.0f, 0.0f, 0.0f), halfSpanX);
    // Ceiling (y = 3, normal -Y)
    AppendMeshQuad(shellMesh, Vector3(midX, roomHeight, 2.0f), Vector3(1.0f, 0.0f, 0.0f), halfSpanX,
                   Vector3(0.0f, 0.0f, 1.0f), 2.0f);
    // Front wall (z = 0, normal +Z)
    AppendMeshQuad(shellMesh, Vector3(midX, roomHeight * 0.5f, 0.0f), Vector3(1.0f, 0.0f, 0.0f),
                   halfSpanX, Vector3(0.0f, 1.0f, 0.0f), roomHeight * 0.5f);
    // Back wall (z = 4, normal -Z)
    AppendMeshQuad(shellMesh, Vector3(midX, roomHeight * 0.5f, 4.0f), Vector3(0.0f, 1.0f, 0.0f),
                   roomHeight * 0.5f, Vector3(1.0f, 0.0f, 0.0f), halfSpanX);
    // Lit room outer wall (x = minX, normal +X)
    AppendMeshQuad(shellMesh, Vector3(minX, roomHeight * 0.5f, 2.0f), Vector3(0.0f, 1.0f, 0.0f),
                   roomHeight * 0.5f, Vector3(0.0f, 0.0f, 1.0f), 2.0f);
    // Dark room outer wall (x = maxX, normal -X)
    AppendMeshQuad(shellMesh, Vector3(maxX, roomHeight * 0.5f, 2.0f), Vector3(0.0f, 0.0f, 1.0f),
                   2.0f, Vector3(0.0f, 1.0f, 0.0f), roomHeight * 0.5f);

    const uint32_t wallMat = RegisterGateMaterial(services, "ThinWallNeutralMat",
                                                  ColorLinear(0.65f, 0.65f, 0.65f, 1.0f));
    const uint32_t shellMeshIdx = RegisterGateMesh(services, shellMesh);
    services.GetGPUScene()->AddInstance(MakeGateInstance(shellMeshIdx, wallMat));

    if (includeSharedWall)
    {
        // Extend slightly into the continuous floor, ceiling, and side walls to seal corner seams.
        GameEngine::Mesh dividerMesh{};
        dividerMesh.Name = "ThinWallSharedDivider";
        AppendOutwardBox(dividerMesh, Vector3(-halfT, -0.05f, -0.05f),
                         Vector3(halfT, roomHeight + 0.05f, 4.05f));
        const uint32_t dividerMeshIdx = RegisterGateMesh(services, dividerMesh);
        services.GetGPUScene()->AddInstance(MakeGateInstance(dividerMeshIdx, wallMat));
    }

    if (includeWindowEmitter)
    {
        // Emissive window on the lit-room outer wall sized to ~5% of the opposite wall's hemisphere:
        // half-sides a = b = 1.16 m at d = 3.98 m -> Omega / (2*pi) = 0.0499 (G1 specification).
        const GameEngine::Mesh windowMesh = BuildSingleQuadMesh(
            "LitRoomWindowEmitter", Vector3(minX + 0.02f, 1.5f, 2.0f), Vector3(0.0f, 1.0f, 0.0f),
            kG1WindowHalfSizeMeters, Vector3(0.0f, 0.0f, 1.0f), kG1WindowHalfSizeMeters);
        const uint32_t windowMat = RegisterGateMaterial(
            services, "LitRoomWindowMat", ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
            ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 25.0f);
        const uint32_t windowMeshIdx = RegisterGateMesh(services, windowMesh);
        services.GetGPUScene()->AddInstance(MakeGateInstance(windowMeshIdx, windowMat));
    }

    services.GetGPUScene()->FlushGPUBuffers();
}

GILeakRatioResult MeasureThinWallRoomPairLeak(IDevice& device, float wallThickness)
{
    RenderServices services;
    EXPECT_TRUE(services.Initialize(&device));
    const auto shutdownServices = MakeScopeGuard([&services]() { services.Shutdown(); });

    PopulateThinWallRoomsScene(services, wallThickness, /*includeSharedWall=*/true,
                               /*includeWindowEmitter=*/false);

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    EXPECT_NE(sceneAS, nullptr);
    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    EXPECT_TRUE(tracer.Initialize(&device, sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeGuard([&tracer]() { tracer.StopSession(); });

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(device);
    EXPECT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeGuard([&rgStream]() { rgStream.Frame.reset(); });

    const float halfT = wallThickness * 0.5f;
    const std::array<ExtractedLight, 1> lights{
        MakePointLamp(Vector3(-2.0f - halfT, 2.2f, 2.0f), ColorLinear(1.0f, 1.0f, 1.0f, 1.0f),
                      60.0f, 12.0f)};

    GIReferenceSessionConfig litCfg{};
    litCfg.Mode = GIReferenceMode::IndirectDiffuse;
    litCfg.WorldId = 11u;
    litCfg.Width = 16u;
    litCfg.Height = 16u;
    litCfg.TargetSamples = 64u;
    litCfg.SamplesPerFrame = 32u;
    litCfg.MaxBounces = 16u;
    litCfg.RussianRouletteStartBounce = 3u;
    litCfg.SeedSalt = 301u;
    litCfg.SkyIntensityScale = 0.0f;
    litCfg.Camera = MakeGateCamera(Vector3(-2.0f - halfT, 1.5f, 0.5f),
                                   Vector3(-2.0f - halfT, 1.5f, 3.8f),
                                   Vector3(0.0f, 1.0f, 0.0f), 1.0471976f, 1.0f);

    GIReferenceSessionConfig darkCfg = litCfg;
    darkCfg.SeedSalt = 302u;
    darkCfg.Camera = MakeGateCamera(Vector3(2.0f + halfT, 1.5f, 0.5f),
                                    Vector3(2.0f + halfT, 1.5f, 3.8f),
                                    Vector3(0.0f, 1.0f, 0.0f), 1.0471976f, 1.0f);

    uint64_t nextFrame = 0u;
    GIReferenceReadbackResult litRb{};
    GIReferenceReadbackResult darkRb{};
    RunIndoorReferenceCapture(device, *rgStream.Frame, nextFrame, services, *sceneAS, tracer,
                              litCfg, lights, litRb);
    RunIndoorReferenceCapture(device, *rgStream.Frame, nextFrame, services, *sceneAS, tracer,
                              darkCfg, lights, darkRb);

    EXPECT_GT(litRb.MeanLuminance, 0.5) << "lit room must receive strong indirect irradiance";
    return EvaluateLeakRatioFromImages(darkRb.Pixels, litRb.Pixels);
}

GIReferenceReadbackResult CaptureBoxInSector(IDevice& device, int32_t sectorX)
{
    RenderServices services;
    EXPECT_TRUE(services.Initialize(&device));
    const auto shutdownServices = MakeScopeGuard([&services]() { services.Shutdown(); });

    constexpr float kHalf = 8.0f;
    const GameEngine::Mesh cubeMesh = BuildInwardCubeMesh(kHalf, "FarSectorParityBox");
    const uint32_t meshIdx = RegisterGateMesh(services, cubeMesh);
    const uint32_t matIdx = RegisterGateMaterial(
        services, "FarSectorBoxMat", ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
        ColorLinear(1.0f, 0.9f, 0.8f, 1.0f), 1.0f);
    services.GetGPUScene()->AddInstance(MakeGateInstance(meshIdx, matIdx, {sectorX, 0, 0}));
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    EXPECT_NE(sceneAS, nullptr);
    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    EXPECT_TRUE(tracer.Initialize(&device, sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeGuard([&tracer]() { tracer.StopSession(); });

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(device);
    EXPECT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeGuard([&rgStream]() { rgStream.Frame.reset(); });

    const double sectorOriginX = static_cast<double>(sectorX) * kWorldSectorSize;
    const auto originXF = static_cast<float>(sectorOriginX);

    GIReferenceSessionConfig cfg{};
    cfg.Mode = GIReferenceMode::IndirectDiffuse;
    cfg.Width = 16u;
    cfg.Height = 16u;
    cfg.TargetSamples = 128u;
    cfg.SamplesPerFrame = 64u;
    cfg.MaxBounces = 48u;
    cfg.RussianRouletteStartBounce = 3u;
    cfg.SeedSalt = 777u;
    cfg.SkyIntensityScale = 0.0f;
    // Larger near plane keeps world-space camera ray reconstruction well conditioned at ~1,000 km.
    cfg.Camera = MakeGateCamera(Vector3(originXF, 0.0f, -2.0f), Vector3(originXF, 0.0f, 4.0f),
                                Vector3(0.0f, 1.0f, 0.0f), 1.0471976f, 1.0f, 2.0f, 100.0f);
    cfg.AirPoints = {{Vector3(originXF, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), true}};

    uint64_t nextFrame = 0u;
    GIReferenceReadbackResult rb{};
    RunIndoorReferenceCapture(device, *rgStream.Frame, nextFrame, services, *sceneAS, tracer,
                              cfg, {}, rb);
    return rb;
}

struct SyntheticMotionSequence
{
    std::vector<std::vector<ColorLinear>> PixelBuffers;
    std::vector<std::vector<Vector2>> MotionBuffers;
    std::vector<std::vector<uint8_t>> MaskBuffers;
    std::vector<GIMotionFrame> Frames;
};

bool IsParallaxBrightSide(uint32_t frameIndex, uint32_t x, float shiftPerFrame)
{
    const double edgeX = 6.0 + static_cast<double>(frameIndex) * static_cast<double>(shiftPerFrame);
    return static_cast<double>(x) >= edgeX;
}

SyntheticMotionSequence BuildHighContrastParallaxSequence(uint32_t width, uint32_t height,
                                                          uint32_t frameCount, float shiftPerFrame,
                                                          float giFlickerAmplitude,
                                                          uint32_t maskedDisoccludedColumn,
                                                          bool maskDepthEdgeFootprint = false)
{
    SyntheticMotionSequence seq{};
    const size_t pixelCount = static_cast<size_t>(width) * height;
    seq.PixelBuffers.resize(frameCount);
    seq.MotionBuffers.resize(frameCount);
    seq.MaskBuffers.resize(frameCount);
    seq.Frames.resize(frameCount);

    for (uint32_t f = 0u; f < frameCount; ++f)
    {
        seq.PixelBuffers[f].resize(pixelCount);
        const float giDelta = (f % 2u == 0u) ? giFlickerAmplitude : -giFlickerAmplitude;

        for (uint32_t y = 0u; y < height; ++y)
        {
            for (uint32_t x = 0u; x < width; ++x)
            {
                const float base = IsParallaxBrightSide(f, x, shiftPerFrame) ? 20.0f : 0.4f;
                float val = base + giDelta;
                // Inject a huge +50 luminance spike on the disoccluded column to verify masking.
                if (f > 0u && maskedDisoccludedColumn < width && x == maskedDisoccludedColumn)
                    val += 50.0f;
                seq.PixelBuffers[f][static_cast<size_t>(y) * width + x] =
                    ColorLinear(val, val, val, 1.0f);
            }
        }

        if (f > 0u)
        {
            seq.MotionBuffers[f].assign(pixelCount, Vector2(shiftPerFrame, 0.0f));
            seq.MaskBuffers[f].assign(pixelCount, 1u);
            for (uint32_t y = 0u; y < height; ++y)
            {
                const size_t rowBase = static_cast<size_t>(y) * width;
                if (maskedDisoccludedColumn < width)
                    seq.MaskBuffers[f][rowBase + maskedDisoccludedColumn] = 0u;
                if (!maskDepthEdgeFootprint)
                    continue;
                for (uint32_t x = 0u; x < width; ++x)
                {
                    const double prevX = static_cast<double>(x) - static_cast<double>(shiftPerFrame);
                    if (prevX < 0.0 || prevX > static_cast<double>(width - 1u))
                        continue;
                    const auto x0 = static_cast<uint32_t>(std::floor(prevX));
                    const double tx = prevX - static_cast<double>(x0);
                    const uint32_t x1 = (tx > 0.0) ? std::min(x0 + 1u, width - 1u) : x0;
                    const bool currBright = IsParallaxBrightSide(f, x, shiftPerFrame);
                    if (IsParallaxBrightSide(f - 1u, x0, shiftPerFrame) != currBright ||
                        IsParallaxBrightSide(f - 1u, x1, shiftPerFrame) != currBright)
                    {
                        seq.MaskBuffers[f][rowBase + x] = 0u;
                    }
                }
            }
        }

        seq.Frames[f].Width = width;
        seq.Frames[f].Height = height;
        seq.Frames[f].Pixels = seq.PixelBuffers[f];
        seq.Frames[f].MotionVectors = seq.MotionBuffers[f];
        seq.Frames[f].ValidReprojectionMask = seq.MaskBuffers[f];
    }
    return seq;
}

}  // namespace

// ============================================================================
// Unit Tests: Tier Budget Tables & M1-M10 Evaluators
// ============================================================================

TEST(GIGateMetricsUnitTests, TierThresholdsMatchBudgetsAcrossTiersResolutionSizesAndPresets)
{
    // T3 standard quarter size (design 0.2, 2.17, 5.1).
    const GIGateThresholds t3Quarter = GetGIGateThresholds(
        GIGateConfig{GIGateTier::T3, GIGateResolutionSize::Quarter, false, GIGatePreset::Standard});
    EXPECT_DOUBLE_EQ(t3Quarter.M1Max, 0.10);
    EXPECT_DOUBLE_EQ(t3Quarter.M1cMax, 0.05);
    EXPECT_DOUBLE_EQ(t3Quarter.M2Min, 0.90);
    EXPECT_DOUBLE_EQ(t3Quarter.M2Max, 1.10);
    ASSERT_TRUE(t3Quarter.M3ThinWallMax.has_value());
    EXPECT_DOUBLE_EQ(*t3Quarter.M3ThinWallMax, 0.02);
    EXPECT_DOUBLE_EQ(t3Quarter.M3ThickWallMax, 0.02);
    ASSERT_TRUE(t3Quarter.M3cMax.has_value());
    EXPECT_DOUBLE_EQ(*t3Quarter.M3cMax, 0.02);
    EXPECT_DOUBLE_EQ(t3Quarter.M4Max, 0.005);
    EXPECT_EQ(t3Quarter.M4WindowFrames, 640u);
    EXPECT_DOUBLE_EQ(t3Quarter.M4bMaxRatio, 1.5);
    EXPECT_DOUBLE_EQ(t3Quarter.M4cMaxRatio, 1.5);
    EXPECT_EQ(t3Quarter.M5FirstBounceMaxFrames, 15u);
    EXPECT_EQ(t3Quarter.M5cAllBouncesMaxFrames, 60u);
    EXPECT_EQ(t3Quarter.M5bCutRecoveryMaxFrames, 15u);
    EXPECT_DOUBLE_EQ(t3Quarter.M6FastDayMaxDegrees, 2.0);
    EXPECT_DOUBLE_EQ(t3Quarter.M6SlowDayMaxDegrees, 0.25);
    EXPECT_DOUBLE_EQ(t3Quarter.M7StillMs, 2.5);
    EXPECT_DOUBLE_EQ(t3Quarter.M7AnimatedDayMs, 2.60);
    EXPECT_DOUBLE_EQ(t3Quarter.M8MemoryMiB, 344.0);
    EXPECT_DOUBLE_EQ(t3Quarter.M8bRaySceneOnlyMiB, 48.0);
    EXPECT_DOUBLE_EQ(t3Quarter.M9SmallEmitterHighPresetMax, 0.02);
    EXPECT_DOUBLE_EQ(t3Quarter.M10FallbackWarnThreshold, 0.10);

    // T3 standard at half contract size without fork: M8 keys to half size (416 MiB), M7 stays 2.5 / 2.60 ms.
    const GIGateThresholds t3HalfNoFork = GetGIGateThresholds(
        GIGateConfig{GIGateTier::T3, GIGateResolutionSize::Half, false, GIGatePreset::Standard});
    EXPECT_DOUBLE_EQ(t3HalfNoFork.M7StillMs, 2.5);
    EXPECT_DOUBLE_EQ(t3HalfNoFork.M7AnimatedDayMs, 2.60);
    EXPECT_DOUBLE_EQ(t3HalfNoFork.M8MemoryMiB, 416.0);
    EXPECT_DOUBLE_EQ(t3HalfNoFork.M8bRaySceneOnlyMiB, 48.0);

    // T3 standard half-res fork (design 2.17 / 5.1): M7 = 2.9 / 3.0 ms, M8 = 416 MiB.
    const GIGateThresholds t3Fork = GetGIGateThresholds(
        GIGateConfig{GIGateTier::T3, GIGateResolutionSize::Half, true, GIGatePreset::Standard});
    EXPECT_DOUBLE_EQ(t3Fork.M7StillMs, 2.9);
    EXPECT_DOUBLE_EQ(t3Fork.M7AnimatedDayMs, 3.0);
    EXPECT_DOUBLE_EQ(t3Fork.M8MemoryMiB, 416.0);
    EXPECT_DOUBLE_EQ(t3Fork.M8bRaySceneOnlyMiB, 48.0);

    // T3 High preset (design 0.2 & 2.17): half size -> M8 = 416 MiB, M7 = 4.0 / 4.10 ms.
    const GIGateThresholds t3High = GetGIGateThresholds(
        GIGateConfig{GIGateTier::T3, GIGateResolutionSize::Quarter, false, GIGatePreset::High});
    EXPECT_DOUBLE_EQ(t3High.M7StillMs, 4.0);
    EXPECT_DOUBLE_EQ(t3High.M7AnimatedDayMs, 4.10);
    EXPECT_DOUBLE_EQ(t3High.M8MemoryMiB, 416.0);
    EXPECT_DOUBLE_EQ(t3High.M8bRaySceneOnlyMiB, 48.0);

    const GIGateThresholds t2 = GetGIGateThresholds(
        GIGateConfig{GIGateTier::T2, GIGateResolutionSize::Half, true, GIGatePreset::High});
    EXPECT_DOUBLE_EQ(t2.M1Max, 0.15);
    EXPECT_DOUBLE_EQ(t2.M1cMax, 0.07);
    EXPECT_DOUBLE_EQ(t2.M2Min, 0.90);
    EXPECT_DOUBLE_EQ(t2.M2Max, 1.10);
    ASSERT_TRUE(t2.M3ThinWallMax.has_value());
    EXPECT_DOUBLE_EQ(*t2.M3ThinWallMax, 0.02);
    EXPECT_DOUBLE_EQ(t2.M3ThickWallMax, 0.02);
    ASSERT_TRUE(t2.M3cMax.has_value());
    EXPECT_DOUBLE_EQ(*t2.M3cMax, 0.02);
    EXPECT_DOUBLE_EQ(t2.M4Max, 0.010);
    EXPECT_EQ(t2.M4WindowFrames, 1280u);
    EXPECT_EQ(t2.M5FirstBounceMaxFrames, 30u);
    EXPECT_EQ(t2.M5cAllBouncesMaxFrames, 100u);
    EXPECT_EQ(t2.M5bCutRecoveryMaxFrames, 30u);
    EXPECT_DOUBLE_EQ(t2.M6FastDayMaxDegrees, 2.0);
    EXPECT_DOUBLE_EQ(t2.M6SlowDayMaxDegrees, 0.25);
    EXPECT_DOUBLE_EQ(t2.M7StillMs, 3.0);
    EXPECT_DOUBLE_EQ(t2.M7AnimatedDayMs, 3.11);
    EXPECT_DOUBLE_EQ(t2.M8MemoryMiB, 200.0);
    EXPECT_DOUBLE_EQ(t2.M8bRaySceneOnlyMiB, 48.0);

    const GIGateThresholds t1 = GetGIGateThresholds(
        GIGateConfig{GIGateTier::T1, GIGateResolutionSize::Half, true, GIGatePreset::High});
    EXPECT_DOUBLE_EQ(t1.M1Max, 0.25);
    EXPECT_DOUBLE_EQ(t1.M1cMax, 0.12);
    EXPECT_DOUBLE_EQ(t1.M2Min, 0.85);
    EXPECT_DOUBLE_EQ(t1.M2Max, 1.15);
    ASSERT_TRUE(t1.M3ThinWallMax.has_value());
    EXPECT_DOUBLE_EQ(*t1.M3ThinWallMax, 0.05);
    EXPECT_DOUBLE_EQ(t1.M3ThickWallMax, 0.05);
    ASSERT_TRUE(t1.M3cMax.has_value());
    EXPECT_DOUBLE_EQ(*t1.M3cMax, 0.02);
    EXPECT_DOUBLE_EQ(t1.M4Max, 0.005);
    EXPECT_EQ(t1.M4WindowFrames, 1280u);
    EXPECT_EQ(t1.M5FirstBounceMaxFrames, 60u);
    EXPECT_EQ(t1.M5cAllBouncesMaxFrames, 160u);
    EXPECT_EQ(t1.M5bCutRecoveryMaxFrames, 60u);
    EXPECT_DOUBLE_EQ(t1.M6FastDayMaxDegrees, 2.0);
    EXPECT_DOUBLE_EQ(t1.M6SlowDayMaxDegrees, 0.25);
    EXPECT_DOUBLE_EQ(t1.M7StillMs, 2.5);
    EXPECT_DOUBLE_EQ(t1.M7AnimatedDayMs, 2.5);
    EXPECT_DOUBLE_EQ(t1.M8MemoryMiB, 120.0);
    EXPECT_DOUBLE_EQ(t1.M8bRaySceneOnlyMiB, 24.0);

    const GIGateThresholds t0 = GetGIGateThresholds(
        GIGateConfig{GIGateTier::T0, GIGateResolutionSize::Half, true, GIGatePreset::High});
    EXPECT_DOUBLE_EQ(t0.M1Max, 0.30);
    EXPECT_DOUBLE_EQ(t0.M1cMax, 0.15);
    EXPECT_DOUBLE_EQ(t0.M2Min, 0.85);
    EXPECT_DOUBLE_EQ(t0.M2Max, 1.15);
    EXPECT_FALSE(t0.M3ThinWallMax.has_value());
    EXPECT_DOUBLE_EQ(t0.M3ThickWallMax, 0.05);
    EXPECT_FALSE(t0.M3cMax.has_value());
    EXPECT_DOUBLE_EQ(t0.M4Max, 0.005);
    EXPECT_EQ(t0.M4WindowFrames, 1280u);
    EXPECT_EQ(t0.M5FirstBounceMaxFrames, 120u);
    EXPECT_EQ(t0.M5cAllBouncesMaxFrames, 320u);
    EXPECT_EQ(t0.M5bCutRecoveryMaxFrames, 120u);
    EXPECT_DOUBLE_EQ(t0.M6FastDayMaxDegrees, 4.0);
    EXPECT_DOUBLE_EQ(t0.M6SlowDayMaxDegrees, 0.50);
    EXPECT_DOUBLE_EQ(t0.M7StillMs, 1.5);
    EXPECT_DOUBLE_EQ(t0.M7AnimatedDayMs, 1.5);
    EXPECT_DOUBLE_EQ(t0.M8MemoryMiB, 64.0);
    EXPECT_DOUBLE_EQ(t0.M8bRaySceneOnlyMiB, 32.0);
}

TEST(GIGateMetricsUnitTests, IrradianceErrorM1M1cM2MaskingAndAirPointMeanRelativeError)
{
    const GIReferenceReadbackResult ref = MakeSolidReadback(2u, 2u, ColorLinear(1.0f, 1.0f, 1.0f, 1.0f));
    const GIReferenceReadbackResult scaled = MakeSolidReadback(2u, 2u, ColorLinear(1.12f, 1.12f, 1.12f, 1.0f));

    const GIIrradianceErrorResult scaledErr = EvaluateIrradianceAgainstReference(scaled, ref);
    ASSERT_TRUE(scaledErr.Valid);
    EXPECT_EQ(scaledErr.ValidPixelCount, 4u);
    EXPECT_EQ(scaledErr.NonFinitePixelCount, 0u);
    EXPECT_NEAR(scaledErr.M1LuminanceError, 0.12, 1.0e-6);
    EXPECT_NEAR(scaledErr.M1cChromaError, 0.0, 1.0e-6);
    EXPECT_NEAR(scaledErr.M2EnergyRatio, 1.12, 1.0e-6);

    // Luminance-preserving chroma shift: Y stays 1.0 while R rises by +0.10 and G falls to compensate.
    const float deltaR = 0.10f;
    const float deltaG = -(0.2126f * deltaR) / 0.7152f;
    const GIReferenceReadbackResult chromaShifted =
        MakeSolidReadback(2u, 2u, ColorLinear(1.0f + deltaR, 1.0f + deltaG, 1.0f, 1.0f));
    const GIIrradianceErrorResult chromaErr = EvaluateIrradianceAgainstReference(chromaShifted, ref);
    ASSERT_TRUE(chromaErr.Valid);
    EXPECT_NEAR(chromaErr.M1LuminanceError, 0.0, 1.0e-5);
    EXPECT_NEAR(chromaErr.M1cChromaError, static_cast<double>(deltaR), 1.0e-5);
    EXPECT_NEAR(chromaErr.M2EnergyRatio, 1.0, 1.0e-5);

    // Mask excludes a NaN pixel cleanly while unmasked fails validation.
    GIReferenceReadbackResult withNan = scaled;
    withNan.Pixels[3] = ColorLinear(std::numeric_limits<float>::quiet_NaN(), 1.0f, 1.0f, 1.0f);
    const GIIrradianceErrorResult unmaskedNan = EvaluateIrradianceAgainstReference(withNan, ref);
    EXPECT_FALSE(unmaskedNan.Valid);
    EXPECT_EQ(unmaskedNan.NonFinitePixelCount, 1u);

    const std::array<uint8_t, 4> mask{1u, 1u, 1u, 0u};
    const GIIrradianceErrorResult maskedNan = EvaluateIrradianceAgainstReference(withNan, ref, mask);
    ASSERT_TRUE(maskedNan.Valid);
    EXPECT_EQ(maskedNan.ValidPixelCount, 3u);
    EXPECT_NEAR(maskedNan.M1LuminanceError, 0.12, 1.0e-6);

    // True mean of per-point relative errors: dark point (Y=1, 50% err) and bright point (Y=100, 1% err)
    // must yield (0.50 + 0.01) / 2 = 0.255, NOT the luminance sum ratio (0.5 + 1.0) / 101 = 0.01485.
    const std::array<ColorLinear, 2> unequalRef{
        ColorLinear(1.0f, 1.0f, 1.0f, 1.0f),
        ColorLinear(100.0f, 100.0f, 100.0f, 1.0f),
    };
    const std::array<ColorLinear, 2> unequalCand{
        ColorLinear(1.5f, 1.5f, 1.5f, 1.0f),
        ColorLinear(101.0f, 101.0f, 101.0f, 1.0f),
    };
    EXPECT_NEAR(EvaluateAirPointMeanRelativeError(unequalCand, unequalRef), 0.255, 1.0e-6);

    // Zero or negative reference luminance invalidates air-point relative error.
    const std::array<ColorLinear, 2> zeroRef{
        ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),
        ColorLinear(10.0f, 10.0f, 10.0f, 1.0f),
    };
    EXPECT_TRUE(std::isnan(EvaluateAirPointMeanRelativeError(unequalCand, zeroRef)));
}

TEST(GIGateMetricsUnitTests, LeakRatioM3AndM3cScalarAndMaskedImages)
{
    const GILeakRatioResult scalar = EvaluateLeakRatio(0.06, 3.0);
    ASSERT_TRUE(scalar.Valid);
    EXPECT_DOUBLE_EQ(scalar.LeakRatio, 0.02);

    const GIReferenceReadbackResult darkImg =
        MakeSolidReadback(2u, 2u, ColorLinear(0.05f, 0.05f, 0.05f, 1.0f));
    const GIReferenceReadbackResult litImg =
        MakeSolidReadback(2u, 2u, ColorLinear(5.0f, 5.0f, 5.0f, 1.0f));
    const GILeakRatioResult dual = EvaluateLeakRatioFromImages(darkImg.Pixels, litImg.Pixels);
    ASSERT_TRUE(dual.Valid);
    EXPECT_EQ(dual.DarkSampleCount, 4u);
    EXPECT_EQ(dual.LitSampleCount, 4u);
    EXPECT_NEAR(dual.LeakRatio, 0.01, 1.0e-6);

    // Single combined image split by disjoint dark/lit masks.
    GIReferenceReadbackResult splitImg = darkImg;
    splitImg.Pixels[0] = ColorLinear(4.0f, 4.0f, 4.0f, 1.0f);
    splitImg.Pixels[1] = ColorLinear(4.0f, 4.0f, 4.0f, 1.0f);
    splitImg.Pixels[2] = ColorLinear(0.12f, 0.12f, 0.12f, 1.0f);
    splitImg.Pixels[3] = ColorLinear(0.12f, 0.12f, 0.12f, 1.0f);
    const std::array<uint8_t, 4> darkMask{0u, 0u, 1u, 1u};
    const std::array<uint8_t, 4> litMask{1u, 1u, 0u, 0u};
    const GILeakRatioResult masked =
        EvaluateLeakRatioFromImages(splitImg.Pixels, splitImg.Pixels, darkMask, litMask);
    ASSERT_TRUE(masked.Valid);
    EXPECT_EQ(masked.DarkSampleCount, 2u);
    EXPECT_EQ(masked.LitSampleCount, 2u);
    EXPECT_NEAR(masked.LeakRatio, 0.03, 1.0e-6);
}

TEST(GIGateMetricsUnitTests, StreamingM4WelfordAndStreamingM4cOlsMatchAnalyticAndEnforceWindow)
{
    // Full 640-frame streaming M4 test (T3 window): 100 pixels oscillating around 10.0 by +/- 0.0004 * (p + 1).
    constexpr uint32_t kWidth = 10u;
    constexpr uint32_t kHeight = 10u;
    constexpr uint32_t kPixels = kWidth * kHeight;
    constexpr uint32_t kT3Window = 640u;

    GIM4StreamingAccumulator m4RgbAccum;
    ASSERT_TRUE(m4RgbAccum.Initialize(kWidth, kHeight));
    GIM4StreamingAccumulator m4LumaAccum;
    ASSERT_TRUE(m4LumaAccum.Initialize(kWidth, kHeight));
    std::vector<ColorLinear> frameRgb(kPixels);
    std::vector<float> frameLuma(kPixels);

    for (uint32_t f = 0u; f < kT3Window; ++f)
    {
        const float sign = (f % 2u == 0u) ? 1.0f : -1.0f;
        for (uint32_t p = 0u; p < kPixels; ++p)
        {
            const float amp = 0.0004f * static_cast<float>(p + 1u);
            const float val = 10.0f + sign * amp;
            frameRgb[p] = ColorLinear(val, val, val, 1.0f);
            frameLuma[p] = val;
        }
        ASSERT_TRUE(m4RgbAccum.AddFrame(frameRgb));
        ASSERT_TRUE(m4LumaAccum.AddFrame(frameLuma));
    }

    const GITemporalStabilityResult m4Rgb = m4RgbAccum.Finalize();
    const GITemporalStabilityResult m4Luma = m4LumaAccum.Finalize();
    ASSERT_TRUE(m4Rgb.Valid);
    ASSERT_TRUE(m4Luma.Valid);
    EXPECT_EQ(m4Rgb.FrameCount, kT3Window);
    EXPECT_EQ(m4Rgb.ValidPixelCount, kPixels);
    const double nFactor =
        std::sqrt(static_cast<double>(kT3Window) / static_cast<double>(kT3Window - 1u));
    const double expectedP95 = (0.0004 * (1.0 + 0.95 * 99.0) * nFactor) / 10.0;
    EXPECT_NEAR(m4Rgb.Percentile95, expectedP95, 1.0e-6);
    EXPECT_NEAR(m4Luma.Percentile95, expectedP95, 1.0e-6);

    // 640 frames passes T3's M4WindowFrames (640) and fails T2's (1,280).
    GIGateSample m4Sample{};
    m4Sample.TemporalStability = m4Rgb;
    const GIGateReport t3M4Report = EvaluateGIGateReport(m4Sample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(t3M4Report.M4, GIGateCheckStatus::Passed);
    EXPECT_TRUE(t3M4Report.AllPassed);

    const GIGateReport t2M4ShortReport = EvaluateGIGateReport(m4Sample, GIGateConfig{GIGateTier::T2});
    EXPECT_EQ(t2M4ShortReport.M4, GIGateCheckStatus::Failed);
    EXPECT_FALSE(t2M4ShortReport.AllPassed);

    // Streaming M4c: pure linear moving-sun ramp with binary-exact slope (1/16) on a large DC offset
    // detrends to exact zero; adding orthogonal [+a,-a,-a,+a] noise recovers a * sqrt(64 / 62) / mean.
    constexpr uint32_t kSunFrames = 131u;  // 2 full 64-frame segments + 3 trailing frames
    constexpr float kNoiseAmp = 0.0625f;
    const std::array<float, 4> kOrthoPattern{1.0f, -1.0f, -1.0f, 1.0f};

    GIM4cStreamingAccumulator pureAccum;
    ASSERT_TRUE(pureAccum.Initialize(2u, 2u, 64u));
    GIM4cStreamingAccumulator noisyAccum;
    ASSERT_TRUE(noisyAccum.Initialize(2u, 2u, 64u));
    std::vector<GIReferenceReadbackResult> noisyReadbacks(kSunFrames);
    double usedRampMean = 0.0;

    for (uint32_t f = 0u; f < kSunFrames; ++f)
    {
        const float rampVal = 100.0f + 0.0625f * static_cast<float>(f);
        if (f < 128u)
            usedRampMean += static_cast<double>(rampVal);
        const std::array<float, 4> purePx{rampVal, rampVal, rampVal, rampVal};
        ASSERT_TRUE(pureAccum.AddFrame(purePx));

        const float noisyVal = rampVal + kNoiseAmp * kOrthoPattern[f % 4u];
        noisyReadbacks[f] = MakeSolidReadback(2u, 2u, ColorLinear(noisyVal, noisyVal, noisyVal, 1.0f));
        ASSERT_TRUE(noisyAccum.AddFrame(noisyReadbacks[f].Pixels));
    }
    usedRampMean /= 128.0;

    const GIMovingSunStabilityResult m4cPure = pureAccum.Finalize(0.004);
    ASSERT_TRUE(m4cPure.Valid);
    EXPECT_EQ(m4cPure.SegmentCount, 2u);
    EXPECT_NEAR(m4cPure.DetrendedPercentile95, 0.0, 1.0e-11);
    EXPECT_NEAR(m4cPure.RatioToStillM4, 0.0, 1.0e-9);

    const GIMovingSunStabilityResult m4cNoisyStream = noisyAccum.Finalize(0.004);
    const GIMovingSunStabilityResult m4cNoisyBatch =
        EvaluateMovingSunStabilityFromReadbacks(noisyReadbacks, 0.004, 64u);
    ASSERT_TRUE(m4cNoisyStream.Valid);
    ASSERT_TRUE(m4cNoisyBatch.Valid);
    const double expectedDetrended =
        (static_cast<double>(kNoiseAmp) * std::sqrt(64.0 / 62.0)) / usedRampMean;
    EXPECT_NEAR(m4cNoisyStream.DetrendedPercentile95, expectedDetrended, 1.0e-6);
    EXPECT_NEAR(m4cNoisyStream.RatioToStillM4, expectedDetrended / 0.004, 1.0e-4);
    EXPECT_NEAR(m4cNoisyBatch.DetrendedPercentile95, m4cNoisyStream.DetrendedPercentile95, 1.0e-12);
}

TEST(GIGateMetricsUnitTests, ReprojectedMotionStabilityM4bSeparatesGiFlickerFromHighContrastParallax)
{
    // High-contrast vertical edge (0.4 vs 20.0, jump 19.6) shifting +6 pixels/frame across 4 frames,
    // plus a +50 disocclusion spike on column 28 masked out by ValidReprojectionMask = 0.
    // Raw un-reprojected screen-space diff is dominated by ~3.68 edge parallax, which pushes a
    // flickering GI's raw ratio to ~1.12 (false pass). Reprojection cancels edge parallax so
    // stable GI passes (~1.2) while flickering GI fails (~12.5).
    constexpr uint32_t kWidth = 32u;
    constexpr uint32_t kHeight = 16u;
    constexpr uint32_t kFrames = 4u;
    constexpr float kShiftPx = 6.0f;
    constexpr uint32_t kDisoccludedCol = 28u;
    constexpr uint64_t kExpectedIntSamples = 3u * 25u * kHeight;

    const SyntheticMotionSequence heldStill =
        BuildHighContrastParallaxSequence(kWidth, kHeight, kFrames, kShiftPx, 0.02f, kDisoccludedCol);
    const SyntheticMotionSequence stableGi =
        BuildHighContrastParallaxSequence(kWidth, kHeight, kFrames, kShiftPx, 0.024f, kDisoccludedCol);
    const SyntheticMotionSequence flickeringGi =
        BuildHighContrastParallaxSequence(kWidth, kHeight, kFrames, kShiftPx, 0.25f, kDisoccludedCol);

    double heldDiff = 0.0;
    uint64_t validSamples = 0u;
    ASSERT_TRUE(ComputeReprojectedMeanFrameDiff(heldStill.Frames, heldDiff, &validSamples));
    // Each of 3 transitions has (32 - 6 - 1) = 25 valid columns x 16 rows = 400 samples.
    EXPECT_EQ(validSamples, kExpectedIntSamples);
    EXPECT_NEAR(heldDiff, 0.04, 1.0e-5);

    const GIRatioMetricResult stableRatio =
        EvaluateReprojectedMotionStabilityM4b(stableGi.Frames, heldStill.Frames);
    ASSERT_TRUE(stableRatio.Valid);
    EXPECT_EQ(stableRatio.TestValidSampleCount, kExpectedIntSamples);
    EXPECT_EQ(stableRatio.StillValidSampleCount, kExpectedIntSamples);
    EXPECT_NEAR(stableRatio.Ratio, 1.2, 1.0e-4);

    GIGateSample stableSample{};
    stableSample.MotionStability = stableRatio;
    const GIGateReport stableReport =
        EvaluateGIGateReport(stableSample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(stableReport.M4b, GIGateCheckStatus::Passed);
    EXPECT_TRUE(stableReport.AllPassed);

    const GIRatioMetricResult flickerRatio =
        EvaluateReprojectedMotionStabilityM4b(flickeringGi.Frames, heldStill.Frames);
    ASSERT_TRUE(flickerRatio.Valid);
    EXPECT_EQ(flickerRatio.TestValidSampleCount, kExpectedIntSamples);
    EXPECT_EQ(flickerRatio.StillValidSampleCount, kExpectedIntSamples);
    EXPECT_NEAR(flickerRatio.Ratio, 12.5, 1.0e-3);

    GIGateSample flickerSample{};
    flickerSample.MotionStability = flickerRatio;
    const GIGateReport flickerReport =
        EvaluateGIGateReport(flickerSample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(flickerReport.M4b, GIGateCheckStatus::Failed);
    EXPECT_FALSE(flickerReport.AllPassed);

    // Fractional-shift (6.5 px/frame) over a hard high-contrast edge (0.4 vs 20.0).
    // ValidReprojectionMask excludes both the disoccluded column (28) and the column whose
    // previous-frame 2x2 bilinear footprint [floor(x - 6.5), floor(x - 6.5) + 1] straddles the
    // depth edge (columns 12, 19, and 25 on transitions 1, 2, and 3).
    constexpr float kFracShiftPx = 6.5f;
    // In-bounds x >= 7 gives 25 columns; minus disoccluded col 28 and 1 edge-straddling col = 23.
    constexpr uint64_t kExpectedMaskedFracSamples = 3u * 23u * kHeight;
    constexpr uint64_t kExpectedUnmaskedFracSamples = 3u * 24u * kHeight;
    constexpr uint64_t kExpectedZeroShiftStillSamples = 3u * kWidth * kHeight;

    const SyntheticMotionSequence stillZeroShift =
        BuildHighContrastParallaxSequence(kWidth, kHeight, kFrames, 0.0f, 0.02f, kWidth, true);
    const SyntheticMotionSequence fracBaselineMasked = BuildHighContrastParallaxSequence(
        kWidth, kHeight, kFrames, kFracShiftPx, 0.02f, kDisoccludedCol, true);
    const SyntheticMotionSequence fracStableMasked = BuildHighContrastParallaxSequence(
        kWidth, kHeight, kFrames, kFracShiftPx, 0.02f, kDisoccludedCol, true);
    const SyntheticMotionSequence fracFlickerMasked = BuildHighContrastParallaxSequence(
        kWidth, kHeight, kFrames, kFracShiftPx, 0.06f, kDisoccludedCol, true);
    const SyntheticMotionSequence fracBaselineUnmasked = BuildHighContrastParallaxSequence(
        kWidth, kHeight, kFrames, kFracShiftPx, 0.02f, kDisoccludedCol, false);
    const SyntheticMotionSequence fracFlickerUnmasked = BuildHighContrastParallaxSequence(
        kWidth, kHeight, kFrames, kFracShiftPx, 0.06f, kDisoccludedCol, false);

    // Against a stationary held-still baseline: footprint masking keeps stable GI near 1.0 and
    // 3x flickering GI near 3.0 while exposing both exact non-edge sample counts.
    const GIRatioMetricResult fracStableVsStill =
        EvaluateReprojectedMotionStabilityM4b(fracStableMasked.Frames, stillZeroShift.Frames);
    ASSERT_TRUE(fracStableVsStill.Valid);
    EXPECT_EQ(fracStableVsStill.TestValidSampleCount, kExpectedMaskedFracSamples);
    EXPECT_EQ(fracStableVsStill.StillValidSampleCount, kExpectedZeroShiftStillSamples);
    EXPECT_LE(fracStableVsStill.Ratio, 1.5);
    EXPECT_NEAR(fracStableVsStill.Ratio, 1.0, 1.0e-4);

    GIGateSample fracStableSample{};
    fracStableSample.MotionStability = fracStableVsStill;
    const GIGateReport fracStableReport =
        EvaluateGIGateReport(fracStableSample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(fracStableReport.M4b, GIGateCheckStatus::Passed);
    EXPECT_TRUE(fracStableReport.AllPassed);

    const GIRatioMetricResult fracFlickerVsStill =
        EvaluateReprojectedMotionStabilityM4b(fracFlickerMasked.Frames, stillZeroShift.Frames);
    ASSERT_TRUE(fracFlickerVsStill.Valid);
    EXPECT_EQ(fracFlickerVsStill.TestValidSampleCount, kExpectedMaskedFracSamples);
    EXPECT_EQ(fracFlickerVsStill.StillValidSampleCount, kExpectedZeroShiftStillSamples);
    EXPECT_GT(fracFlickerVsStill.Ratio, 1.5);
    EXPECT_NEAR(fracFlickerVsStill.Ratio, 3.0, 1.0e-3);

    GIGateSample fracFlickerSample{};
    fracFlickerSample.MotionStability = fracFlickerVsStill;
    const GIGateReport fracFlickerReport =
        EvaluateGIGateReport(fracFlickerSample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(fracFlickerReport.M4b, GIGateCheckStatus::Failed);
    EXPECT_FALSE(fracFlickerReport.AllPassed);

    // Matched-motion pair with vs without depth-edge footprint masking: without footprint masking,
    // the 9.8-luminance bilinear blend error on the straddling edge column pollutes both numerator
    // and denominator, dragging the 3x flicker ratio down from 3.0 to ~1.18 (false pass).
    const GIRatioMetricResult fracFlickerMaskedPair =
        EvaluateReprojectedMotionStabilityM4b(fracFlickerMasked.Frames, fracBaselineMasked.Frames);
    ASSERT_TRUE(fracFlickerMaskedPair.Valid);
    EXPECT_EQ(fracFlickerMaskedPair.TestValidSampleCount, kExpectedMaskedFracSamples);
    EXPECT_EQ(fracFlickerMaskedPair.StillValidSampleCount, kExpectedMaskedFracSamples);
    EXPECT_NEAR(fracFlickerMaskedPair.Ratio, 3.0, 1.0e-3);

    const GIRatioMetricResult fracFlickerUnmaskedPair = EvaluateReprojectedMotionStabilityM4b(
        fracFlickerUnmasked.Frames, fracBaselineUnmasked.Frames);
    ASSERT_TRUE(fracFlickerUnmaskedPair.Valid);
    EXPECT_EQ(fracFlickerUnmaskedPair.TestValidSampleCount, kExpectedUnmaskedFracSamples);
    EXPECT_EQ(fracFlickerUnmaskedPair.StillValidSampleCount, kExpectedUnmaskedFracSamples);
    EXPECT_LT(fracFlickerUnmaskedPair.Ratio, fracFlickerMaskedPair.Ratio);
    EXPECT_LE(fracFlickerUnmaskedPair.Ratio, 1.5);
    const double expectedUnmaskedRatio = (0.12 + 9.8 / 24.0) / (0.04 + 9.8 / 24.0);
    EXPECT_NEAR(fracFlickerUnmaskedPair.Ratio, expectedUnmaskedRatio, 1.0e-3);

    // Against the stationary baseline, omitting footprint masking causes even stable GI to false-fail.
    const GIRatioMetricResult fracStableUnmaskedVsStill =
        EvaluateReprojectedMotionStabilityM4b(fracBaselineUnmasked.Frames, stillZeroShift.Frames);
    ASSERT_TRUE(fracStableUnmaskedVsStill.Valid);
    EXPECT_EQ(fracStableUnmaskedVsStill.TestValidSampleCount, kExpectedUnmaskedFracSamples);
    EXPECT_EQ(fracStableUnmaskedVsStill.StillValidSampleCount, kExpectedZeroShiftStillSamples);
    EXPECT_GT(fracStableUnmaskedVsStill.Ratio, 1.5);

    // Sub-pixel motion vector (mv = (+1.5, 0)) on a linear ramp Y(x) = 1 + 0.5*x reprojects to exact 0 diff.
    std::vector<ColorLinear> gradPrev(16u);
    std::vector<ColorLinear> gradCurr(16u);
    for (uint32_t x = 0u; x < 16u; ++x)
    {
        const float vPrev = 1.0f + 0.5f * static_cast<float>(x);
        const float vCurr = 1.0f + 0.5f * (static_cast<float>(x) - 1.5f);
        gradPrev[x] = ColorLinear(vPrev, vPrev, vPrev, 1.0f);
        gradCurr[x] = ColorLinear(vCurr, vCurr, vCurr, 1.0f);
    }
    const std::vector<Vector2> subPixelMv(16u, Vector2(1.5f, 0.0f));
    const std::vector<uint8_t> allValid(16u, 1u);
    const std::array<GIMotionFrame, 2> subPixelFrames{
        GIMotionFrame{16u, 1u, gradPrev, {}, {}},
        GIMotionFrame{16u, 1u, gradCurr, subPixelMv, allValid},
    };
    double subPixelDiff = 1.0;
    ASSERT_TRUE(ComputeReprojectedMeanFrameDiff(subPixelFrames, subPixelDiff));
    EXPECT_NEAR(subPixelDiff, 0.0, 1.0e-6);

    // Missing motion vectors or validity mask must fail cleanly rather than falling back to screen space.
    const std::array<GIMotionFrame, 2> missingMv{
        GIMotionFrame{16u, 1u, gradPrev, {}, {}},
        GIMotionFrame{16u, 1u, gradCurr, {}, allValid},
    };
    EXPECT_FALSE(ComputeReprojectedMeanFrameDiff(missingMv, subPixelDiff));
}

TEST(GIGateMetricsUnitTests, StepResponseM5M5cAndCutRecoveryM5bUseUniformPostEventFrameIndexing)
{
    // Uniform convention: index 0 is frame 1 after the step/cut; result is 1-based frame count.
    // Exponential running mean with cap N = 32 reaches 90% of a step on post-step frame 73.
    std::vector<GIReferenceReadbackResult> postStepUpFrames(100u);
    double val = 1.0;
    constexpr double kTarget = 5.0;
    for (uint32_t i = 0u; i < 100u; ++i)
    {
        val = val + (kTarget - val) / 32.0;  // post-step frame (i + 1)
        const auto fv = static_cast<float>(val);
        postStepUpFrames[i] = MakeSolidReadback(1u, 1u, ColorLinear(fv, fv, fv, 1.0f));
    }
    const GIStepResponseResult stepUp =
        EvaluateStepResponseFromReadbacks(postStepUpFrames, 1.0, kTarget, 0.90);
    ASSERT_TRUE(stepUp.Valid);
    EXPECT_TRUE(stepUp.ReachedThreshold);
    EXPECT_EQ(stepUp.FramesToThreshold, 73u);

    // Step-down response (lamp turns off from baseline 4.0 to target 0.5); frame 4 crosses 90% (0.85).
    const std::vector<double> postStepDownSeries{3.0, 2.0, 1.0, 0.85, 0.5};
    const GIStepResponseResult stepDown =
        EvaluateStepResponseFrames(postStepDownSeries, 4.0, 0.5, 0.90);
    ASSERT_TRUE(stepDown.Valid);
    EXPECT_TRUE(stepDown.ReachedThreshold);
    EXPECT_EQ(stepDown.FramesToThreshold, 4u);

    // Unreached step returns ReachedThreshold = false.
    const std::vector<double> slowSeries{0.1, 0.2, 0.3, 0.4};
    const GIStepResponseResult unreached = EvaluateStepResponseFrames(slowSeries, 0.0, 1.0, 0.90);
    ASSERT_TRUE(unreached.Valid);
    EXPECT_FALSE(unreached.ReachedThreshold);

    // M5b cut recovery via readbacks: sky-only error 0.50, steady M1 0.08 -> bound 0.16.
    const GIReferenceReadbackResult ref = MakeSolidReadback(2u, 2u, ColorLinear(2.0f, 2.0f, 2.0f, 1.0f));
    const GIReferenceReadbackResult skyOnly = MakeSolidReadback(2u, 2u, ColorLinear(1.0f, 1.0f, 1.0f, 1.0f));
    std::vector<GIReferenceReadbackResult> postCut{
        MakeSolidReadback(2u, 2u, ColorLinear(1.2f, 1.2f, 1.2f, 1.0f)),  // frame 1: M1 = 0.40 <= 0.50
        MakeSolidReadback(2u, 2u, ColorLinear(1.5f, 1.5f, 1.5f, 1.0f)),  // frame 2: M1 = 0.25
        MakeSolidReadback(2u, 2u, ColorLinear(1.7f, 1.7f, 1.7f, 1.0f)),  // frame 3: M1 = 0.15 <= 0.16
    };
    const GICutRecoveryResult m5b = EvaluateCutRecoveryFromReadbacks(skyOnly, ref, postCut, 0.08);
    ASSERT_TRUE(m5b.Valid);
    EXPECT_TRUE(m5b.Frame1NotWorseThanSkyOnly);
    EXPECT_TRUE(m5b.ReachedRecovery);
    EXPECT_EQ(m5b.RecoveryFrames, 3u);

    // Frame 1 worse than sky-only fails M5b even if later frames recover quickly.
    postCut[0] = MakeSolidReadback(2u, 2u, ColorLinear(0.5f, 0.5f, 0.5f, 1.0f));  // M1 = 0.75 > 0.50
    const GICutRecoveryResult m5bBadFrame1 =
        EvaluateCutRecoveryFromReadbacks(skyOnly, ref, postCut, 0.08);
    ASSERT_TRUE(m5bBadFrame1.Valid);
    EXPECT_FALSE(m5bBadFrame1.Frame1NotWorseThanSkyOnly);
}

TEST(GIGateMetricsUnitTests, SunLagM6RecoversExactShiftAndPerPixelPostShiftResidual)
{
    // 2x2 grid of 4x4-pixel tiles (8x8 image) over 80 frames at 3 deg/s (0.05 deg/frame at 60 Hz).
    constexpr uint32_t kWidth = 8u;
    constexpr uint32_t kHeight = 8u;
    constexpr uint32_t kTileSize = 4u;
    constexpr uint32_t kFrames = 80u;
    constexpr uint32_t kMaxLag = 24u;
    constexpr double kDegreesPerFrame = 0.05;

    const std::array<uint32_t, 4> tileShifts{0u, 5u, 14u, 8u};
    const std::array<double, 4> tileScales{1.0, 1.0, 1.0, 1.06};

    auto evalRefTile = [](uint32_t tile, uint32_t frame) -> float
    {
        const double t = static_cast<double>(frame);
        if (tile == 0u)
            return 2.0f;
        if (tile == 3u)
            return static_cast<float>(2.0 + 1.2 * std::sin(0.35 * t));
        const double phase = 0.11 * t + 0.7 * static_cast<double>(tile);
        return static_cast<float>(2.0 + 0.8 * std::sin(phase) + 0.02 * t);
    };

    std::vector<GIReferenceReadbackResult> refFrames(kFrames);
    std::vector<GIReferenceReadbackResult> candFrames(kFrames);
    for (uint32_t f = 0u; f < kFrames; ++f)
    {
        refFrames[f].Width = kWidth;
        refFrames[f].Height = kHeight;
        refFrames[f].Pixels.resize(static_cast<size_t>(kWidth) * kHeight);
        candFrames[f].Width = kWidth;
        candFrames[f].Height = kHeight;
        candFrames[f].Pixels.resize(static_cast<size_t>(kWidth) * kHeight);

        for (uint32_t y = 0u; y < kHeight; ++y)
        {
            for (uint32_t x = 0u; x < kWidth; ++x)
            {
                const uint32_t tileIdx = (y / kTileSize) * 2u + (x / kTileSize);
                const float refVal = evalRefTile(tileIdx, f);
                const uint32_t shiftedFrame =
                    (f >= tileShifts[tileIdx]) ? (f - tileShifts[tileIdx]) : 0u;
                const float candVal =
                    static_cast<float>(static_cast<double>(evalRefTile(tileIdx, shiftedFrame)) *
                                       tileScales[tileIdx]);
                const size_t idx = static_cast<size_t>(y) * kWidth + x;
                refFrames[f].Pixels[idx] = ColorLinear(refVal, refVal, refVal, 1.0f);
                candFrames[f].Pixels[idx] = ColorLinear(candVal, candVal, candVal, 1.0f);
            }
        }
    }

    const GISunLagResult m6 =
        EvaluateSunLagFromReadbacks(candFrames, refFrames, kDegreesPerFrame, kMaxLag, kTileSize);
    ASSERT_TRUE(m6.Valid);
    EXPECT_EQ(m6.EvaluatedTileCount, 4u);
    EXPECT_EQ(m6.WorstLagFrames, 14u);
    EXPECT_EQ(m6.WorstLagTileIndex, 2u);
    EXPECT_NEAR(m6.MaxLagDegrees, 14.0 * kDegreesPerFrame, 1.0e-9);
    EXPECT_EQ(m6.WorstResidualTileIndex, 3u);
    EXPECT_NEAR(m6.WorstPostShiftResidualM1, 0.06, 1.0e-5);

    GIGateSample passSample{};
    passSample.SunLagFastDay = m6;
    const GIGateReport passReport = EvaluateGIGateReport(passSample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(passReport.M6FastDay, GIGateCheckStatus::Passed);
    EXPECT_TRUE(passReport.AllPassed);

    // Opposite-sign pixel errors inside one 64x64 tile: tile mean cancels to 0, but per-pixel M1 is 0.20.
    // Use an exact 8-frame period over 32 evaluated frames (4 full cycles) so refSum is lag-invariant
    // and lag = 0 is uniquely optimal.
    constexpr uint32_t kTile64 = 64u;
    constexpr uint32_t kCancelMaxLag = 4u;
    constexpr uint32_t kCancelFrames = kCancelMaxLag + 32u;
    const size_t tilePixels = static_cast<size_t>(kTile64) * kTile64;
    std::vector<float> cancelRef(static_cast<size_t>(kCancelFrames) * tilePixels);
    std::vector<float> cancelCand(static_cast<size_t>(kCancelFrames) * tilePixels);
    for (uint32_t f = 0u; f < kCancelFrames; ++f)
    {
        const float base = static_cast<float>(
            2.0 + 1.2 * std::sin((std::numbers::pi * 0.25) * static_cast<double>(f)));
        const size_t baseIdx = static_cast<size_t>(f) * tilePixels;
        for (uint32_t y = 0u; y < kTile64; ++y)
        {
            for (uint32_t x = 0u; x < kTile64; ++x)
            {
                const size_t idx = baseIdx + static_cast<size_t>(y) * kTile64 + x;
                cancelRef[idx] = base;
                cancelCand[idx] = (x < kTile64 / 2u) ? (base * 1.20f) : (base * 0.80f);
            }
        }
    }
    const GISunLagResult m6Cancel = EvaluateSunLagM6(cancelCand, cancelRef, kTile64, kTile64,
                                                     kDegreesPerFrame, kCancelMaxLag, kTile64);
    ASSERT_TRUE(m6Cancel.Valid);
    EXPECT_EQ(m6Cancel.EvaluatedTileCount, 1u);
    EXPECT_EQ(m6Cancel.WorstLagFrames, 0u);
    EXPECT_NEAR(m6Cancel.WorstPostShiftResidualM1, 0.20, 1.0e-5);

    GIGateSample cancelSample{};
    cancelSample.SunLagFastDay = m6Cancel;
    const GIGateReport cancelReport =
        EvaluateGIGateReport(cancelSample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(cancelReport.M6FastDay, GIGateCheckStatus::Failed);
    EXPECT_FALSE(cancelReport.AllPassed);
}

TEST(GIGateMetricsUnitTests, StreamingSunLagFromReadbacksMatchesBatchedEvaluateSunLagM6)
{
    // Part A: Multi-frame lag recovery across a partial-tile 3x2 grid (10x7 image, 4x4 tiles)
    // over 64 frames with maxLag = 18 (wraps the 19-slot ring buffer more than 3 times).
    constexpr uint32_t kWidth = 10u;
    constexpr uint32_t kHeight = 7u;
    constexpr uint32_t kTileSize = 4u;
    constexpr uint32_t kFrames = 64u;
    constexpr uint32_t kMaxLag = 18u;
    constexpr double kDegreesPerFrame = 0.05;
    constexpr size_t kPixels = static_cast<size_t>(kWidth) * kHeight;

    const std::array<uint32_t, 6> tileShifts{0u, 3u, 9u, 15u, 6u, 12u};
    const std::array<double, 6> tileScales{1.0, 1.02, 1.0, 1.08, 1.03, 1.0};

    auto evalRefColor = [](uint32_t tile, uint32_t frame) -> ColorLinear
    {
        const double t = static_cast<double>(frame);
        const double baseD = 3.0 + std::sin(0.23 * t + 0.65 * static_cast<double>(tile)) +
                             std::cos(0.71 * t + 0.40 * static_cast<double>(tile));
        const auto base = static_cast<float>(baseD);
        return ColorLinear(base * 1.10f, base * 0.96f, base * 0.85f, 1.0f);
    };

    std::vector<GIReferenceReadbackResult> refFrames(kFrames);
    std::vector<GIReferenceReadbackResult> candFrames(kFrames);
    std::vector<float> refSeries(static_cast<size_t>(kFrames) * kPixels);
    std::vector<float> candSeries(static_cast<size_t>(kFrames) * kPixels);

    for (uint32_t f = 0u; f < kFrames; ++f)
    {
        refFrames[f].Width = kWidth;
        refFrames[f].Height = kHeight;
        refFrames[f].Pixels.resize(kPixels);
        candFrames[f].Width = kWidth;
        candFrames[f].Height = kHeight;
        candFrames[f].Pixels.resize(kPixels);
        const size_t frameBase = static_cast<size_t>(f) * kPixels;

        for (uint32_t y = 0u; y < kHeight; ++y)
        {
            for (uint32_t x = 0u; x < kWidth; ++x)
            {
                const uint32_t tileIdx = (y / kTileSize) * 3u + (x / kTileSize);
                const ColorLinear refColor = evalRefColor(tileIdx, f);
                const uint32_t shiftedFrame =
                    (f >= tileShifts[tileIdx]) ? (f - tileShifts[tileIdx]) : 0u;
                const ColorLinear shiftedRef = evalRefColor(tileIdx, shiftedFrame);
                const auto scale = static_cast<float>(tileScales[tileIdx]);
                const ColorLinear candColor(shiftedRef.r * scale, shiftedRef.g * scale,
                                            shiftedRef.b * scale, 1.0f);

                const size_t p = static_cast<size_t>(y) * kWidth + x;
                refFrames[f].Pixels[p] = refColor;
                candFrames[f].Pixels[p] = candColor;
                refSeries[frameBase + p] = GameEngine::ColorUtils::LinearRec709Luminance(refColor);
                candSeries[frameBase + p] = GameEngine::ColorUtils::LinearRec709Luminance(candColor);
            }
        }
    }

    const GISunLagResult streamed =
        EvaluateSunLagFromReadbacks(candFrames, refFrames, kDegreesPerFrame, kMaxLag, kTileSize);
    const GISunLagResult batched =
        EvaluateSunLagM6(candSeries, refSeries, kWidth, kHeight, kDegreesPerFrame, kMaxLag, kTileSize);
    ASSERT_TRUE(streamed.Valid);
    ASSERT_TRUE(batched.Valid);
    EXPECT_EQ(streamed.EvaluatedTileCount, 6u);
    EXPECT_EQ(streamed.WorstLagFrames, 15u);
    EXPECT_EQ(streamed.WorstLagTileIndex, 3u);
    EXPECT_EQ(streamed.WorstResidualTileIndex, 3u);
    EXPECT_EQ(streamed.EvaluatedTileCount, batched.EvaluatedTileCount);
    EXPECT_EQ(streamed.WorstLagFrames, batched.WorstLagFrames);
    EXPECT_EQ(streamed.WorstLagTileIndex, batched.WorstLagTileIndex);
    EXPECT_EQ(streamed.WorstResidualTileIndex, batched.WorstResidualTileIndex);
    EXPECT_NEAR(streamed.MaxLagDegrees, batched.MaxLagDegrees, 1.0e-5);
    EXPECT_NEAR(streamed.WorstPostShiftResidualM1, batched.WorstPostShiftResidualM1, 1.0e-5);
    EXPECT_NEAR(streamed.WorstPostShiftResidualM1, 0.08, 1.0e-4);

    // Part B: Opposite-sign per-pixel cancellation inside a 64x64 tile matches batched EvaluateSunLagM6.
    constexpr uint32_t kTile64 = 64u;
    constexpr uint32_t kCancelMaxLag = 4u;
    constexpr uint32_t kCancelFrames = kCancelMaxLag + 32u;
    constexpr size_t kTilePixels = static_cast<size_t>(kTile64) * kTile64;
    std::vector<GIReferenceReadbackResult> cancelRefFrames(kCancelFrames);
    std::vector<GIReferenceReadbackResult> cancelCandFrames(kCancelFrames);
    std::vector<float> cancelRefSeries(static_cast<size_t>(kCancelFrames) * kTilePixels);
    std::vector<float> cancelCandSeries(static_cast<size_t>(kCancelFrames) * kTilePixels);

    for (uint32_t f = 0u; f < kCancelFrames; ++f)
    {
        const float base = static_cast<float>(
            2.0 + 1.2 * std::sin((std::numbers::pi * 0.25) * static_cast<double>(f)));
        cancelRefFrames[f].Width = kTile64;
        cancelRefFrames[f].Height = kTile64;
        cancelRefFrames[f].Pixels.resize(kTilePixels);
        cancelCandFrames[f].Width = kTile64;
        cancelCandFrames[f].Height = kTile64;
        cancelCandFrames[f].Pixels.resize(kTilePixels);
        const size_t frameBase = static_cast<size_t>(f) * kTilePixels;

        for (uint32_t y = 0u; y < kTile64; ++y)
        {
            for (uint32_t x = 0u; x < kTile64; ++x)
            {
                const float candVal = (x < kTile64 / 2u) ? (base * 1.20f) : (base * 0.80f);
                const size_t p = static_cast<size_t>(y) * kTile64 + x;
                cancelRefFrames[f].Pixels[p] = ColorLinear(base, base, base, 1.0f);
                cancelCandFrames[f].Pixels[p] = ColorLinear(candVal, candVal, candVal, 1.0f);
                cancelRefSeries[frameBase + p] = base;
                cancelCandSeries[frameBase + p] = candVal;
            }
        }
    }

    const GISunLagResult cancelStreamed = EvaluateSunLagFromReadbacks(
        cancelCandFrames, cancelRefFrames, kDegreesPerFrame, kCancelMaxLag, kTile64);
    const GISunLagResult cancelBatched = EvaluateSunLagM6(
        cancelCandSeries, cancelRefSeries, kTile64, kTile64, kDegreesPerFrame, kCancelMaxLag, kTile64);
    ASSERT_TRUE(cancelStreamed.Valid);
    ASSERT_TRUE(cancelBatched.Valid);
    EXPECT_EQ(cancelStreamed.EvaluatedTileCount, cancelBatched.EvaluatedTileCount);
    EXPECT_EQ(cancelStreamed.WorstLagFrames, cancelBatched.WorstLagFrames);
    EXPECT_EQ(cancelStreamed.WorstLagTileIndex, cancelBatched.WorstLagTileIndex);
    EXPECT_EQ(cancelStreamed.WorstResidualTileIndex, cancelBatched.WorstResidualTileIndex);
    EXPECT_NEAR(cancelStreamed.MaxLagDegrees, cancelBatched.MaxLagDegrees, 1.0e-5);
    EXPECT_NEAR(cancelStreamed.WorstPostShiftResidualM1, cancelBatched.WorstPostShiftResidualM1, 1.0e-5);
    EXPECT_NEAR(cancelStreamed.WorstPostShiftResidualM1, 0.20, 1.0e-5);

    // Part C: Negative reference and non-finite candidate pixels in warmup frames (f < maxLag) fail.
    std::vector<GIReferenceReadbackResult> negRefFrames = refFrames;
    negRefFrames[0].Pixels[0] = ColorLinear(-0.25f, -0.25f, -0.25f, 1.0f);
    EXPECT_FALSE(EvaluateSunLagFromReadbacks(candFrames, negRefFrames, kDegreesPerFrame, kMaxLag, kTileSize)
                     .Valid);

    std::vector<GIReferenceReadbackResult> nanCandFrames = candFrames;
    nanCandFrames[0].Pixels[0] =
        ColorLinear(std::numeric_limits<float>::quiet_NaN(), 1.0f, 1.0f, 1.0f);
    EXPECT_FALSE(EvaluateSunLagFromReadbacks(nanCandFrames, refFrames, kDegreesPerFrame, kMaxLag, kTileSize)
                     .Valid);
}

TEST(GIGateMetricsUnitTests, MemoryBudgetM8M8bFallbackM10AndSmallEmitterM9)
{
    const GIMemoryBudgetResult t3PassQuarter = EvaluateMemoryBudget(
        344ull * kBytesPerMiBU64, 48ull * kBytesPerMiBU64, GIGateTier::T3, GIGateResolutionSize::Quarter);
    EXPECT_TRUE(t3PassQuarter.AllPassed);

    const GIMemoryBudgetResult t3FailQuarter = EvaluateMemoryBudget(
        400ull * kBytesPerMiBU64, 48ull * kBytesPerMiBU64, GIGateTier::T3, GIGateResolutionSize::Quarter);
    EXPECT_FALSE(t3FailQuarter.M8Passed);
    EXPECT_TRUE(t3FailQuarter.M8bPassed);
    EXPECT_FALSE(t3FailQuarter.AllPassed);

    // M8 keys to half contract resolution size independently of the T3 fork flag.
    const GIMemoryBudgetResult t3PassHalf = EvaluateMemoryBudget(
        400ull * kBytesPerMiBU64, 48ull * kBytesPerMiBU64, GIGateTier::T3, GIGateResolutionSize::Half);
    EXPECT_TRUE(t3PassHalf.AllPassed);
    EXPECT_DOUBLE_EQ(t3PassHalf.ViewTotalLimitMiB, 416.0);

    // High preset on T3 gets half-size M8 (416 MiB) and 4.0 / 4.10 ms M7 without requiring HalfResFork.
    GIGateSample highSample{};
    highSample.StillGpuTimeMs = 3.95;
    highSample.AnimatedDayGpuTimeMs = 4.05;
    highSample.MemoryUsage = GIMemoryUsageSample{410ull * kBytesPerMiBU64, 48ull * kBytesPerMiBU64};
    highSample.SmallEmitterNoise = 0.018;
    const GIGateConfig highCfg{GIGateTier::T3, GIGateResolutionSize::Quarter, false, GIGatePreset::High};
    const GIGateReport highPass = EvaluateGIGateReport(highSample, highCfg);
    EXPECT_TRUE(highPass.AllPassed);
    EXPECT_EQ(highPass.M7Still, GIGateCheckStatus::Passed);
    EXPECT_EQ(highPass.M7AnimatedDay, GIGateCheckStatus::Passed);
    EXPECT_EQ(highPass.M8, GIGateCheckStatus::Passed);
    EXPECT_EQ(highPass.M9, GIGateCheckStatus::Passed);

    const GIFallbackShareResult atThreshold = EvaluateFallbackShareM10(100u, 1000u, GIGateTier::T3);
    ASSERT_TRUE(atThreshold.Valid);
    EXPECT_DOUBLE_EQ(atThreshold.FallbackShare, 0.10);
    EXPECT_FALSE(atThreshold.NeedsFragmentFallbackTest);

    const GIFallbackShareResult aboveThreshold = EvaluateFallbackShareM10(101u, 1000u, GIGateTier::T3);
    ASSERT_TRUE(aboveThreshold.Valid);
    EXPECT_DOUBLE_EQ(aboveThreshold.FallbackShare, 0.101);
    EXPECT_TRUE(aboveThreshold.NeedsFragmentFallbackTest);

    // M9 is gated at <= 2% on T3 high preset and reported-only otherwise.
    GIGateSample m9Sample{};
    m9Sample.SmallEmitterNoise = 0.025;
    const GIGateReport t3HighFail = EvaluateGIGateReport(m9Sample, highCfg);
    EXPECT_EQ(t3HighFail.M9, GIGateCheckStatus::Failed);
    EXPECT_FALSE(t3HighFail.AllPassed);

    const GIGateReport t3StandardReport =
        EvaluateGIGateReport(m9Sample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(t3StandardReport.M9, GIGateCheckStatus::ReportedOnly);
    EXPECT_TRUE(t3StandardReport.AllPassed);

    const GIGateConfig t2HighCfg{GIGateTier::T2, GIGateResolutionSize::Quarter, false, GIGatePreset::High};
    const GIGateReport t2Report = EvaluateGIGateReport(m9Sample, t2HighCfg);
    EXPECT_EQ(t2Report.M9, GIGateCheckStatus::ReportedOnly);
    EXPECT_TRUE(t2Report.AllPassed);
}

TEST(GIGateMetricsUnitTests, GatherArmNoisePredictionScalesWithEmaFactorAndPrunesAtThreeX)
{
    // 16 realizations oscillating by +/- 0.15 around 1.0 -> exact s1 = 0.15 * sqrt(16 / 15).
    constexpr uint32_t kRealizations = 16u;
    std::vector<GIReferenceReadbackResult> samples(kRealizations);
    for (uint32_t i = 0u; i < kRealizations; ++i)
    {
        const float val = (i % 2u == 0u) ? 1.15f : 0.85f;
        samples[i] = MakeSolidReadback(2u, 2u, ColorLinear(val, val, val, 1.0f));
    }
    const double expectedSingleFrameStd =
        0.15 * std::sqrt(static_cast<double>(kRealizations) / static_cast<double>(kRealizations - 1u));

    const std::array<uint32_t, 5> caps{1u, 18u, 24u, 32u, 64u};
    for (uint32_t cap : caps)
    {
        const GIGatherNoisePrediction pred =
            PredictGatherArmNoiseFromReadbacks(samples, cap, GIGateTier::T3);
        ASSERT_TRUE(pred.Valid);
        const double expectedFactor = 1.0 / std::sqrt(static_cast<double>(2u * cap - 1u));
        EXPECT_EQ(pred.RealizationCount, kRealizations);
        EXPECT_EQ(pred.ValidPixelCount, 4u);
        EXPECT_NEAR(pred.SingleFrameRelativeStdDevP95, expectedSingleFrameStd, 1.0e-6);
        EXPECT_NEAR(pred.EmaReductionFactor, expectedFactor, 1.0e-12);
        EXPECT_NEAR(pred.PredictedM4, expectedSingleFrameStd * expectedFactor, 1.0e-6);
        EXPECT_DOUBLE_EQ(pred.TierM4Limit, 0.005);
        EXPECT_DOUBLE_EQ(pred.PruneLimit, 0.015);
    }

    // At cap = 32 (divisor 63): 0.1549 / sqrt(63) = 0.01952 > 0.015 (pruned on T3, below 0.030 on T2).
    const GIGatherNoisePrediction t3Pruned =
        PredictGatherArmNoiseFromReadbacks(samples, 32u, GIGateTier::T3);
    EXPECT_FALSE(t3Pruned.PassesGate);
    EXPECT_TRUE(t3Pruned.ExceedsPruneLimit);

    const GIGatherNoisePrediction t2Kept =
        PredictGatherArmNoiseFromReadbacks(samples, 32u, GIGateTier::T2);
    EXPECT_FALSE(t2Kept.PassesGate);
    EXPECT_FALSE(t2Kept.ExceedsPruneLimit);

    // Lower noise sample (amp = 0.03) at cap = 32 -> 0.031 / sqrt(63) = 0.0039 <= 0.005 (passes T3).
    std::vector<GIReferenceReadbackResult> cleanSamples(kRealizations);
    for (uint32_t i = 0u; i < kRealizations; ++i)
    {
        const float val = (i % 2u == 0u) ? 1.03f : 0.97f;
        cleanSamples[i] = MakeSolidReadback(2u, 2u, ColorLinear(val, val, val, 1.0f));
    }
    const GIGatherNoisePrediction t3Clean =
        PredictGatherArmNoiseFromReadbacks(cleanSamples, 32u, GIGateTier::T3);
    ASSERT_TRUE(t3Clean.Valid);
    EXPECT_TRUE(t3Clean.PassesGate);
    EXPECT_FALSE(t3Clean.ExceedsPruneLimit);
}

TEST(GIGateMetricsUnitTests, GateReportAggregationFailingDirectionsAndEdgeCaseSafety)
{
    // Empty sample must never vacuously pass.
    const GIGateReport emptyReport =
        EvaluateGIGateReport(GIGateSample{}, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(emptyReport.EvaluatedCount, 0u);
    EXPECT_FALSE(emptyReport.AllPassed);

    // Full valid sample across all measures on T3 High and T0.
    GIGateSample full = MakeAllPassingSample(1280u);
    const GIGateConfig t3HighCfg{GIGateTier::T3, GIGateResolutionSize::Half, false, GIGatePreset::High};
    const GIGateReport t3Report = EvaluateGIGateReport(full, t3HighCfg);
    EXPECT_TRUE(t3Report.AllPassed);
    EXPECT_EQ(t3Report.FailedCount, 0u);
    EXPECT_EQ(t3Report.EvaluatedCount, 20u);
    EXPECT_EQ(t3Report.PassedCount, 19u);
    EXPECT_EQ(t3Report.ReportedOnlyCount, 1u);  // M10
    EXPECT_TRUE(t3Report.FallbackShare.NeedsFragmentFallbackTest);

    // On T0, thin-wall leak (5 cm), cell leak (M3c), M9, and M10 are report-only.
    full.ThinWallLeak = GILeakRatioResult{0.25, 0.25, 1.0, 16u, 16u, true};
    full.CellLeak = GILeakRatioResult{0.25, 0.25, 1.0, 16u, 16u, true};
    const GIGateReport t0Report = EvaluateGIGateReport(full, GIGateConfig{GIGateTier::T0});
    EXPECT_TRUE(t0Report.AllPassed);
    EXPECT_EQ(t0Report.M3ThinWall, GIGateCheckStatus::ReportedOnly);
    EXPECT_EQ(t0Report.M3c, GIGateCheckStatus::ReportedOnly);
    EXPECT_EQ(t0Report.M9, GIGateCheckStatus::ReportedOnly);
    EXPECT_EQ(t0Report.M10, GIGateCheckStatus::ReportedOnly);
    EXPECT_EQ(t0Report.ReportedOnlyCount, 4u);

    // Table-driven failing-direction coverage: every single gate check fails just past its bar
    // while every other check on that config passes (so FailedCount == 1 and no check masks another).
    struct FailingDirectionCase
    {
        const char* Name;
        GIGateConfig Config;
        void (*Mutate)(GIGateSample&);
        GIGateCheckStatus GIGateReport::*Field;
    };

    const GIGateConfig t3Quarter{GIGateTier::T3, GIGateResolutionSize::Quarter, false, GIGatePreset::Standard};
    const GIGateConfig t3Fork{GIGateTier::T3, GIGateResolutionSize::Half, true, GIGatePreset::Standard};
    const GIGateConfig t3Half{GIGateTier::T3, GIGateResolutionSize::Half, false, GIGatePreset::Standard};
    const GIGateConfig t2Cfg{GIGateTier::T2, GIGateResolutionSize::Quarter, false, GIGatePreset::Standard};
    const GIGateConfig t1Cfg{GIGateTier::T1, GIGateResolutionSize::Quarter, false, GIGatePreset::Standard};

    const std::array<FailingDirectionCase, 30> failingCases{{
        {"M1_T3", t3Quarter, [](GIGateSample& s) { s.Irradiance->M1LuminanceError = 0.101; }, &GIGateReport::M1},
        {"M1c_T3", t3Quarter, [](GIGateSample& s) { s.Irradiance->M1cChromaError = 0.051; }, &GIGateReport::M1c},
        // On T1, M1 = 0.20 <= 0.25 passes while M2 = 0.80 (and 1.20) fails [0.85, 1.15] alone.
        {"M2_Low_T1", t1Cfg,
         [](GIGateSample& s)
         {
             s.Irradiance = GIIrradianceErrorResult{0.20, 0.02, 0.80, 80.0, 100.0, 16u, 0u, true};
         },
         &GIGateReport::M2},
        {"M2_High_T1", t1Cfg,
         [](GIGateSample& s)
         {
             s.Irradiance = GIIrradianceErrorResult{0.20, 0.02, 1.20, 120.0, 100.0, 16u, 0u, true};
         },
         &GIGateReport::M2},
        {"M3ThinWall_T3", t3Quarter, [](GIGateSample& s) { s.ThinWallLeak->LeakRatio = 0.021; }, &GIGateReport::M3ThinWall},
        {"M3ThickWall_T3", t3Quarter, [](GIGateSample& s) { s.ThickWallLeak->LeakRatio = 0.021; }, &GIGateReport::M3ThickWall},
        {"M3c_T3", t3Quarter, [](GIGateSample& s) { s.CellLeak->LeakRatio = 0.021; }, &GIGateReport::M3c},
        {"M4_Noise_T3", t3Quarter,
         [](GIGateSample& s)
         {
             s.TemporalStability->FrameCount = 640u;
             s.TemporalStability->Percentile95 = 0.0051;
         },
         &GIGateReport::M4},
        {"M4_ShortWindow_T3", t3Quarter,
         [](GIGateSample& s)
         {
             s.TemporalStability->FrameCount = 639u;
             s.TemporalStability->Percentile95 = 0.001;
         },
         &GIGateReport::M4},
        {"M4_ShortWindow_T2", t2Cfg,
         [](GIGateSample& s)
         {
             s.TemporalStability->FrameCount = 1279u;
             s.TemporalStability->Percentile95 = 0.001;
         },
         &GIGateReport::M4},
        {"M4b_T3", t3Quarter, [](GIGateSample& s) { s.MotionStability->Ratio = 1.51; }, &GIGateReport::M4b},
        {"M4c_T3", t3Quarter, [](GIGateSample& s) { s.MovingSunStability->RatioToStillM4 = 1.51; }, &GIGateReport::M4c},
        {"M5_Frames_T3", t3Quarter, [](GIGateSample& s) { s.FirstBounceResponse->FramesToThreshold = 16u; }, &GIGateReport::M5},
        {"M5_Unreached_T3", t3Quarter, [](GIGateSample& s) { s.FirstBounceResponse->ReachedThreshold = false; }, &GIGateReport::M5},
        {"M5c_Frames_T3", t3Quarter, [](GIGateSample& s) { s.AllBouncesResponse->FramesToThreshold = 61u; }, &GIGateReport::M5c},
        {"M5b_Frames_T3", t3Quarter, [](GIGateSample& s) { s.CutRecovery->RecoveryFrames = 16u; }, &GIGateReport::M5b},
        {"M5b_Frame1Worse_T3", t3Quarter, [](GIGateSample& s) { s.CutRecovery->Frame1NotWorseThanSkyOnly = false; }, &GIGateReport::M5b},
        {"M6FastDay_Lag_T3", t3Quarter, [](GIGateSample& s) { s.SunLagFastDay->MaxLagDegrees = 2.05; }, &GIGateReport::M6FastDay},
        {"M6FastDay_Residual_T3", t3Quarter, [](GIGateSample& s) { s.SunLagFastDay->WorstPostShiftResidualM1 = 0.101; }, &GIGateReport::M6FastDay},
        {"M6SlowDay_Lag_T3", t3Quarter, [](GIGateSample& s) { s.SunLagSlowDay->MaxLagDegrees = 0.26; }, &GIGateReport::M6SlowDay},
        {"M6SlowDay_Residual_T3", t3Quarter, [](GIGateSample& s) { s.SunLagSlowDay->WorstPostShiftResidualM1 = 0.101; }, &GIGateReport::M6SlowDay},
        {"M7Still_T3Quarter", t3Quarter, [](GIGateSample& s) { s.StillGpuTimeMs = 2.51; }, &GIGateReport::M7Still},
        {"M7Still_T3Fork", t3Fork, [](GIGateSample& s) { s.StillGpuTimeMs = 2.91; }, &GIGateReport::M7Still},
        {"M7Still_T3High", t3HighCfg, [](GIGateSample& s) { s.StillGpuTimeMs = 4.01; }, &GIGateReport::M7Still},
        {"M7AnimatedDay_T3Quarter", t3Quarter, [](GIGateSample& s) { s.AnimatedDayGpuTimeMs = 2.61; }, &GIGateReport::M7AnimatedDay},
        {"M7AnimatedDay_T3High", t3HighCfg, [](GIGateSample& s) { s.AnimatedDayGpuTimeMs = 4.11; }, &GIGateReport::M7AnimatedDay},
        {"M8_T3Quarter", t3Quarter, [](GIGateSample& s) { s.MemoryUsage->ViewTotalBytes = 345ull * kBytesPerMiBU64; }, &GIGateReport::M8},
        {"M8_T3Half", t3Half, [](GIGateSample& s) { s.MemoryUsage->ViewTotalBytes = 417ull * kBytesPerMiBU64; }, &GIGateReport::M8},
        {"M8b_T3", t3Quarter, [](GIGateSample& s) { s.MemoryUsage->RaySceneOnlyBytes = 49ull * kBytesPerMiBU64; }, &GIGateReport::M8b},
        {"M9_T3High", t3HighCfg, [](GIGateSample& s) { s.SmallEmitterNoise = 0.021; }, &GIGateReport::M9},
    }};

    for (const FailingDirectionCase& tc : failingCases)
    {
        GIGateSample baseline = MakeAllPassingSample(1280u);
        const GIGateReport baseReport = EvaluateGIGateReport(baseline, tc.Config);
        ASSERT_TRUE(baseReport.AllPassed) << tc.Name << " baseline must pass";
        ASSERT_EQ(baseReport.FailedCount, 0u) << tc.Name;

        tc.Mutate(baseline);
        const GIGateReport failReport = EvaluateGIGateReport(baseline, tc.Config);
        EXPECT_FALSE(failReport.AllPassed) << tc.Name;
        EXPECT_EQ(failReport.FailedCount, 1u) << tc.Name;
        EXPECT_EQ(failReport.*(tc.Field), GIGateCheckStatus::Failed) << tc.Name;
    }

    // M10 fails on invalid fragment counts (fallback > total) while all other checks pass.
    {
        GIGateSample m10Bad = MakeAllPassingSample(1280u);
        m10Bad.FallbackCounts = GIFallbackCountsSample{11u, 10u};
        const GIGateReport m10Report = EvaluateGIGateReport(m10Bad, t3Quarter);
        EXPECT_FALSE(m10Report.AllPassed);
        EXPECT_EQ(m10Report.FailedCount, 1u);
        EXPECT_EQ(m10Report.M10, GIGateCheckStatus::Failed);
    }

    // Edge-case safety: NaN, Inf, zero denominators, empty spans, mismatched sizes, invalid caps.
    const double nanD = std::numeric_limits<double>::quiet_NaN();
    const float infF = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(EvaluateIrradianceError({}, {}).Valid);
    const std::array<ColorLinear, 1> zeroPx{ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)};
    EXPECT_FALSE(EvaluateIrradianceError(zeroPx, zeroPx).Valid);
    EXPECT_FALSE(EvaluateLeakRatio(nanD, 1.0).Valid);
    EXPECT_FALSE(EvaluateLeakRatio(0.1, 0.0).Valid);
    EXPECT_FALSE(EvaluateLeakRatio(-0.1, 1.0).Valid);
    EXPECT_FALSE(EvaluateTemporalStabilityM4({}, 0u, 0u).Valid);
    const std::vector<float> infSeries{1.0f, infF};
    EXPECT_FALSE(EvaluateTemporalStabilityM4(infSeries, 1u, 1u).Valid);
    EXPECT_FALSE(EvaluateMotionStabilityRatioM4b(1.0, 0.0).Valid);
    EXPECT_FALSE(EvaluateMovingSunStabilityM4c(infSeries, 1u, 1u, 0.01, 2u).Valid);
    EXPECT_FALSE(EvaluateStepResponseFrames({}, 0.0, 1.0).Valid);
    const std::vector<double> flatStep{1.0, 1.0};
    EXPECT_FALSE(EvaluateStepResponseFrames(flatStep, 1.0, 1.0).Valid);
    EXPECT_FALSE(EvaluateCutRecoveryM5b(0.2, {}, 0.05).Valid);
    const std::vector<float> tinyTiles{1.0f, 1.0f};
    EXPECT_FALSE(EvaluateSunLagM6(tinyTiles, tinyTiles, 1u, 1u, 0.05, 2u, 1u).Valid);
    EXPECT_FALSE(EvaluateFallbackShareM10(5u, 0u).Valid);
    EXPECT_FALSE(EvaluateFallbackShareM10(11u, 10u).Valid);
    const std::vector<float> okSeries{1.0f, 1.1f};
    EXPECT_FALSE(EvaluateGatherArmNoisePrediction(okSeries, 1u, 1u, {}, 0u, GIGateTier::T3).Valid);
    EXPECT_TRUE(std::isnan(EvaluateAirPointMeanRelativeError({}, {})));

    // Overflowing stepDelta (-DBL_MAX -> +DBL_MAX) and negative sun-lag reference must be rejected.
    const std::vector<double> extremeStep{0.0, 1.0};
    EXPECT_FALSE(EvaluateStepResponseFrames(extremeStep, -std::numeric_limits<double>::max(),
                                            std::numeric_limits<double>::max())
                     .Valid);
    const std::vector<float> negRefTiles{1.0f, -0.5f, 1.0f};
    const std::vector<float> posCandTiles{1.0f, 1.0f, 1.0f};
    EXPECT_FALSE(EvaluateSunLagM6(posCandTiles, negRefTiles, 1u, 1u, 0.05, 1u, 1u).Valid);

    // Huge tileSize (UINT32_MAX) collapses a 4x4 image to 1x1 tile without uint32 wraparound.
    std::vector<GIReferenceReadbackResult> bigTileRef(6u);
    std::vector<GIReferenceReadbackResult> bigTileCand(6u);
    for (uint32_t f = 0u; f < 6u; ++f)
    {
        const float rv = 1.0f + 0.5f * static_cast<float>(f);
        const float cv = 1.0f + 0.5f * static_cast<float>(f > 0u ? f - 1u : 0u);
        bigTileRef[f] = MakeSolidReadback(4u, 4u, ColorLinear(rv, rv, rv, 1.0f));
        bigTileCand[f] = MakeSolidReadback(4u, 4u, ColorLinear(cv, cv, cv, 1.0f));
    }
    const GISunLagResult maxTileLag = EvaluateSunLagFromReadbacks(
        bigTileCand, bigTileRef, 0.05, 2u, std::numeric_limits<uint32_t>::max());
    ASSERT_TRUE(maxTileLag.Valid);
    EXPECT_EQ(maxTileLag.EvaluatedTileCount, 1u);
    EXPECT_EQ(maxTileLag.WorstLagFrames, 1u);

    // Malformed huge-dimension empty-pixel readbacks must fail validation before reserving memory.
    GIReferenceReadbackResult malformed{};
    malformed.Width = 1000000u;
    malformed.Height = 1000000u;
    const std::vector<GIReferenceReadbackResult> malformedSeq{malformed, malformed};
    EXPECT_FALSE(EvaluateTemporalStabilityFromReadbacks(malformedSeq).Valid);
    EXPECT_FALSE(PredictGatherArmNoiseFromReadbacks(malformedSeq, 32u, GIGateTier::T3).Valid);
    EXPECT_FALSE(EvaluateSunLagFromReadbacks(malformedSeq, malformedSeq, 0.05, 1u, 64u).Valid);

    // Manually constructed structs with Valid = true but negative or NaN metrics must fail report.
    GIGateSample poison{};
    poison.Irradiance = GIIrradianceErrorResult{-0.01, nanD, 1.0, 1.0, 1.0, 1u, 0u, true};
    poison.ThinWallLeak = GILeakRatioResult{-0.01, -0.01, 1.0, 1u, 1u, true};
    poison.ThickWallLeak = GILeakRatioResult{nanD, 0.0, 1.0, 1u, 1u, true};
    poison.CellLeak = GILeakRatioResult{-0.02, -0.02, 1.0, 1u, 1u, true};
    poison.TemporalStability = GITemporalStabilityResult{-0.001, 0.0, 0.0, 1u, 1280u, true};
    poison.MotionStability = GIRatioMetricResult{-0.5, -0.5, 1.0, 1u, 1u, true};
    poison.MovingSunStability = GIMovingSunStabilityResult{0.0, -0.5, 1u, 1u, true};
    poison.SunLagFastDay = GISunLagResult{-1.0, 0u, 0u, 0.0, 0u, 1u, true};
    poison.SunLagSlowDay = GISunLagResult{0.0, 0u, 0u, -0.01, 0u, 1u, true};
    poison.StillGpuTimeMs = -0.1;
    poison.SmallEmitterNoise = nanD;

    const GIGateReport poisonT3 = EvaluateGIGateReport(poison, GIGateConfig{GIGateTier::T3});
    EXPECT_FALSE(poisonT3.AllPassed);
    EXPECT_EQ(poisonT3.M1, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M1c, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M3ThinWall, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M3ThickWall, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M3c, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M4, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M4b, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M4c, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M6FastDay, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M6SlowDay, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M7Still, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT3.M9, GIGateCheckStatus::Failed);

    // Even on T0 where M3ThinWall and M3c are report-only, negative values must fail.
    const GIGateReport poisonT0 = EvaluateGIGateReport(poison, GIGateConfig{GIGateTier::T0});
    EXPECT_EQ(poisonT0.M3ThinWall, GIGateCheckStatus::Failed);
    EXPECT_EQ(poisonT0.M3c, GIGateCheckStatus::Failed);
}

// ============================================================================
// Live GPU Gate-Scene Validation Tests (GIReferencePathTracer)
// ============================================================================

TEST(GIGateSceneGpuTests, ClosedBoxAndColorBleedBoxGateScene)
{
    std::string skipReason;
    auto device = CreateGateRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDev = MakeScopeGuard([dev = device.get()]() { ShutdownGateDevice(dev); });

    // Part A: Uniform closed box (rho = 0.5, L_e = 1.0) vs analytic E_indirect = pi * L_e / (1 - rho).
    {
        RenderServices services;
        ASSERT_TRUE(services.Initialize(device.get()));
        const auto shutdownServices = MakeScopeGuard([&services]() { services.Shutdown(); });

        const GameEngine::Mesh cubeMesh = BuildInwardCubeMesh(2.0f, "UniformClosedBox");
        const uint32_t meshIdx = RegisterGateMesh(services, cubeMesh);
        const uint32_t matIdx = RegisterGateMaterial(
            services, "UniformClosedBoxMat", ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
            ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 1.0f);
        services.GetGPUScene()->AddInstance(MakeGateInstance(meshIdx, matIdx));
        services.GetGPUScene()->FlushGPUBuffers();

        SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);
        auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
        ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                      &services.GetMeshGPURegistry(), &services.Materials()));
        const auto stopTracer = MakeScopeGuard([&tracer]() { tracer.StopSession(); });

        RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
        ASSERT_NE(rgStream.Frame, nullptr);
        const auto resetStream = MakeScopeGuard([&rgStream]() { rgStream.Frame.reset(); });

        GIReferenceSessionConfig cfg{};
        cfg.Mode = GIReferenceMode::IndirectDiffuse;
        cfg.Width = 16u;
        cfg.Height = 16u;
        cfg.TargetSamples = 256u;
        cfg.SamplesPerFrame = 64u;
        cfg.MaxBounces = 64u;
        cfg.RussianRouletteStartBounce = 3u;
        cfg.SeedSalt = 101u;
        cfg.SkyIntensityScale = 0.0f;
        cfg.Camera = MakeGateCamera(Vector3(0.0f, 0.0f, -0.5f), Vector3(0.0f, 0.0f, 1.0f),
                                    Vector3(0.0f, 1.0f, 0.0f), 1.0471976f, 1.0f);

        uint64_t nextFrame = 0u;
        GIReferenceReadbackResult readback{};
        RunIndoorReferenceCapture(*device, *rgStream.Frame, nextFrame, services, *sceneAS, tracer,
                                  cfg, {}, readback);

        const float exactIrradiance = static_cast<float>(std::numbers::pi * 1.0 / (1.0 - 0.5));
        const GIReferenceReadbackResult analyticRef = MakeSolidReadback(
            cfg.Width, cfg.Height, ColorLinear(exactIrradiance, exactIrradiance, exactIrradiance, 1.0f));
        const GIIrradianceErrorResult err = EvaluateIrradianceAgainstReference(readback, analyticRef);
        ASSERT_TRUE(err.Valid);
        RecordProperty("ClosedBox_M1", std::to_string(err.M1LuminanceError));
        RecordProperty("ClosedBox_M1c", std::to_string(err.M1cChromaError));
        RecordProperty("ClosedBox_M2", std::to_string(err.M2EnergyRatio));
        EXPECT_GE(err.M2EnergyRatio, 0.99);
        EXPECT_LE(err.M2EnergyRatio, 1.01);
        EXPECT_LE(err.M1LuminanceError, 0.05);
        EXPECT_LE(err.M1cChromaError, 0.02);

        GIGateSample sample{};
        sample.Irradiance = err;
        const GIGateReport report = EvaluateGIGateReport(sample, GIGateConfig{GIGateTier::T3});
        EXPECT_TRUE(report.AllPassed);
    }

    // Part B: Color-bleed box (red -X wall, green +X wall, white interior, emissive ceiling).
    {
        RenderServices services;
        ASSERT_TRUE(services.Initialize(device.get()));
        const auto shutdownServices = MakeScopeGuard([&services]() { services.Shutdown(); });

        constexpr float kHalf = 2.0f;
        GameEngine::Mesh whiteWalls{};
        whiteWalls.Name = "ColorBleedWhiteWalls";
        // Floor (-Y), back (+Z), front (-Z)
        AppendMeshQuad(whiteWalls, Vector3(0.0f, -kHalf, 0.0f), Vector3(0.0f, 0.0f, 1.0f), kHalf,
                       Vector3(1.0f, 0.0f, 0.0f), kHalf);
        AppendMeshQuad(whiteWalls, Vector3(0.0f, 0.0f, kHalf), Vector3(0.0f, 1.0f, 0.0f), kHalf,
                       Vector3(1.0f, 0.0f, 0.0f), kHalf);
        AppendMeshQuad(whiteWalls, Vector3(0.0f, 0.0f, -kHalf), Vector3(1.0f, 0.0f, 0.0f), kHalf,
                       Vector3(0.0f, 1.0f, 0.0f), kHalf);
        const GameEngine::Mesh redWall = BuildSingleQuadMesh(
            "ColorBleedRedWall", Vector3(-kHalf, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), kHalf,
            Vector3(0.0f, 0.0f, 1.0f), kHalf);
        const GameEngine::Mesh greenWall = BuildSingleQuadMesh(
            "ColorBleedGreenWall", Vector3(kHalf, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), kHalf,
            Vector3(0.0f, 1.0f, 0.0f), kHalf);
        const GameEngine::Mesh ceiling = BuildSingleQuadMesh(
            "ColorBleedCeiling", Vector3(0.0f, kHalf, 0.0f), Vector3(1.0f, 0.0f, 0.0f), kHalf,
            Vector3(0.0f, 0.0f, 1.0f), kHalf);

        const uint32_t whiteMat =
            RegisterGateMaterial(services, "BleedWhite", ColorLinear(0.75f, 0.75f, 0.75f, 1.0f));
        const uint32_t redMat =
            RegisterGateMaterial(services, "BleedRed", ColorLinear(0.90f, 0.04f, 0.04f, 1.0f));
        const uint32_t greenMat =
            RegisterGateMaterial(services, "BleedGreen", ColorLinear(0.04f, 0.90f, 0.04f, 1.0f));
        const uint32_t ceilingMat = RegisterGateMaterial(
            services, "BleedCeiling", ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
            ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 2.5f);

        services.GetGPUScene()->AddInstance(
            MakeGateInstance(RegisterGateMesh(services, whiteWalls), whiteMat));
        services.GetGPUScene()->AddInstance(
            MakeGateInstance(RegisterGateMesh(services, redWall), redMat));
        services.GetGPUScene()->AddInstance(
            MakeGateInstance(RegisterGateMesh(services, greenWall), greenMat));
        services.GetGPUScene()->AddInstance(
            MakeGateInstance(RegisterGateMesh(services, ceiling), ceilingMat));
        services.GetGPUScene()->FlushGPUBuffers();

        SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);
        auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
        ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                      &services.GetMeshGPURegistry(), &services.Materials()));
        const auto stopTracer = MakeScopeGuard([&tracer]() { tracer.StopSession(); });

        RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
        ASSERT_NE(rgStream.Frame, nullptr);
        const auto resetStream = MakeScopeGuard([&rgStream]() { rgStream.Frame.reset(); });

        GIReferenceSessionConfig cfg{};
        cfg.Mode = GIReferenceMode::IndirectDiffuse;
        cfg.Width = 12u;
        cfg.Height = 12u;
        cfg.TargetSamples = 1536u;
        cfg.SamplesPerFrame = 512u;
        cfg.MaxBounces = 32u;
        cfg.RussianRouletteStartBounce = 3u;
        cfg.SkyIntensityScale = 0.0f;
        cfg.Camera = MakeGateCamera(Vector3(0.0f, 0.0f, -1.6f), Vector3(0.0f, 0.0f, 2.0f),
                                    Vector3(0.0f, 1.0f, 0.0f), 1.0471976f, 1.0f);

        uint64_t nextFrame = 0u;
        cfg.SeedSalt = 201u;
        GIReferenceReadbackResult bleedRef{};
        RunIndoorReferenceCapture(*device, *rgStream.Frame, nextFrame, services, *sceneAS, tracer,
                                  cfg, {}, bleedRef);
        ASSERT_EQ(bleedRef.Pixels.size(), static_cast<size_t>(cfg.Width) * cfg.Height);

        cfg.SeedSalt = 202u;
        GIReferenceReadbackResult bleedCand{};
        RunIndoorReferenceCapture(*device, *rgStream.Frame, nextFrame, services, *sceneAS, tracer,
                                  cfg, {}, bleedCand);
        ASSERT_EQ(bleedCand.Pixels.size(), static_cast<size_t>(cfg.Width) * cfg.Height);

        // Verify red bleed on left side and green bleed on right side of the neutral back wall.
        double leftR = 0.0;
        double leftG = 0.0;
        double rightR = 0.0;
        double rightG = 0.0;
        for (uint32_t y = 3u; y < 9u; ++y)
        {
            for (uint32_t x = 1u; x < 4u; ++x)
            {
                const ColorLinear& px = bleedRef.Pixels[static_cast<size_t>(y) * cfg.Width + x];
                leftR += static_cast<double>(px.r);
                leftG += static_cast<double>(px.g);
            }
            for (uint32_t x = 8u; x < 11u; ++x)
            {
                const ColorLinear& px = bleedRef.Pixels[static_cast<size_t>(y) * cfg.Width + x];
                rightR += static_cast<double>(px.r);
                rightG += static_cast<double>(px.g);
            }
        }
        EXPECT_GT(leftR, leftG * 1.15) << "left side of back wall must show red color bleed";
        EXPECT_GT(rightG, rightR * 1.15) << "right side of back wall must show green color bleed";

        const GIIrradianceErrorResult parity = EvaluateIrradianceAgainstReference(bleedCand, bleedRef);
        ASSERT_TRUE(parity.Valid);
        RecordProperty("ColorBleedBox_M1", std::to_string(parity.M1LuminanceError));
        RecordProperty("ColorBleedBox_M1c", std::to_string(parity.M1cChromaError));
        RecordProperty("ColorBleedBox_M2", std::to_string(parity.M2EnergyRatio));
        EXPECT_LE(parity.M1LuminanceError, 0.06);
        EXPECT_LE(parity.M1cChromaError, 0.05);
        EXPECT_GE(parity.M2EnergyRatio, 0.95);
        EXPECT_LE(parity.M2EnergyRatio, 1.05);

        GIGateSample bleedSample{};
        bleedSample.Irradiance = parity;
        const GIGateReport bleedReport =
            EvaluateGIGateReport(bleedSample, GIGateConfig{GIGateTier::T3});
        EXPECT_TRUE(bleedReport.AllPassed);

        // Luminance-matched grayscale copy must show near-zero M1 while failing M1c on T3.
        GIReferenceReadbackResult desaturated = bleedRef;
        for (ColorLinear& px : desaturated.Pixels)
        {
            const float luma = GameEngine::ColorUtils::LinearRec709Luminance(px);
            px = ColorLinear(luma, luma, luma, px.a);
        }
        const GIIrradianceErrorResult desatErr =
            EvaluateIrradianceAgainstReference(desaturated, bleedRef);
        ASSERT_TRUE(desatErr.Valid);
        RecordProperty("ColorBleedBox_DesatM1c", std::to_string(desatErr.M1cChromaError));
        EXPECT_LT(desatErr.M1LuminanceError, 1.0e-5);
        EXPECT_GT(desatErr.M1cChromaError, 0.05);

        GIGateSample desatSample{};
        desatSample.Irradiance = desatErr;
        const GIGateReport desatReport =
            EvaluateGIGateReport(desatSample, GIGateConfig{GIGateTier::T3});
        EXPECT_EQ(desatReport.M1, GIGateCheckStatus::Passed);
        EXPECT_EQ(desatReport.M1c, GIGateCheckStatus::Failed);
        EXPECT_FALSE(desatReport.AllPassed);
    }
}

TEST(GIGateSceneGpuTests, ThinWallRoomsLeakGateAndReferenceNoisePrediction)
{
    std::string skipReason;
    auto device = CreateGateRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDev = MakeScopeGuard([dev = device.get()]() { ShutdownGateDevice(dev); });

    // Sealed reference rooms must show zero light leak; 1e-4 catches grazing ray-offset leaks.
    const GILeakRatioResult thinLeak = MeasureThinWallRoomPairLeak(*device, 0.05f);
    ASSERT_TRUE(thinLeak.Valid);
    RecordProperty("ThinWall5cm_M3", std::to_string(thinLeak.LeakRatio));
    RecordProperty("ThinWall5cm_LitMean", std::to_string(thinLeak.LitRoomMean));
    EXPECT_LE(thinLeak.LeakRatio, 1.0e-4);

    const GILeakRatioResult thickLeak = MeasureThinWallRoomPairLeak(*device, 0.30f);
    ASSERT_TRUE(thickLeak.Valid);
    RecordProperty("ThickWall30cm_M3", std::to_string(thickLeak.LeakRatio));
    EXPECT_LE(thickLeak.LeakRatio, 1.0e-4);

    GIGateSample leakSample{};
    leakSample.ThinWallLeak = thinLeak;
    leakSample.ThickWallLeak = thickLeak;
    const GIGateReport leakReport = EvaluateGIGateReport(leakSample, GIGateConfig{GIGateTier::T3});
    EXPECT_EQ(leakReport.M3ThinWall, GIGateCheckStatus::Passed);
    EXPECT_EQ(leakReport.M3ThickWall, GIGateCheckStatus::Passed);
    EXPECT_TRUE(leakReport.AllPassed);

    // Exercise the 1-spp reference path tracer's noise predictor and streaming EMA M4 pipeline
    // on the G1 5 cm thin-wall room lit by a 5%-hemisphere window. (This tests the reference
    // 1-spp predictor itself, not the step 0a gather-arm (a)/(b)/(b2) comparison table.)
    {
        const double a = static_cast<double>(kG1WindowHalfSizeMeters);
        const double d = static_cast<double>(kG1WindowDistanceMeters);
        const double windowSolidAngle = 4.0 * std::atan((a * a) / (d * std::sqrt(d * d + 2.0 * a * a)));
        const double windowHemisphereFraction = windowSolidAngle / (2.0 * std::numbers::pi);
        RecordProperty("ThinWall_WindowHemisphereFraction", std::to_string(windowHemisphereFraction));
        EXPECT_NEAR(windowHemisphereFraction, 0.05, 0.002);

        RenderServices services;
        ASSERT_TRUE(services.Initialize(device.get()));
        const auto shutdownServices = MakeScopeGuard([&services]() { services.Shutdown(); });

        PopulateThinWallRoomsScene(services, 0.05f, /*includeSharedWall=*/true,
                                   /*includeWindowEmitter=*/true);

        SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);
        auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
        ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                      &services.GetMeshGPURegistry(), &services.Materials()));
        const auto stopTracer = MakeScopeGuard([&tracer]() { tracer.StopSession(); });

        RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
        ASSERT_NE(rgStream.Frame, nullptr);
        const auto resetStream = MakeScopeGuard([&rgStream]() { rgStream.Frame.reset(); });

        constexpr uint32_t kRealizations = 64u;
        constexpr uint32_t kNoiseSide = 8u;
        constexpr size_t kNoisePixels = static_cast<size_t>(kNoiseSide) * kNoiseSide;
        std::vector<GIReferenceReadbackResult> realizations(kRealizations);
        GIReferenceSessionConfig noiseCfg{};
        noiseCfg.Mode = GIReferenceMode::IndirectDiffuse;
        noiseCfg.Width = kNoiseSide;
        noiseCfg.Height = kNoiseSide;
        noiseCfg.TargetSamples = 1u;
        noiseCfg.SamplesPerFrame = 1u;
        noiseCfg.MaxBounces = 8u;
        noiseCfg.RussianRouletteStartBounce = 3u;
        noiseCfg.SkyIntensityScale = 0.0f;
        // View the shared thin wall facing the 5%-hemisphere window.
        noiseCfg.Camera = MakeGateCamera(Vector3(-2.5f, 1.5f, 2.0f), Vector3(-0.025f, 1.5f, 2.0f),
                                         Vector3(0.0f, 1.0f, 0.0f), 1.0471976f, 1.0f);

        uint64_t nextFrame = 0u;
        for (uint32_t i = 0u; i < kRealizations; ++i)
        {
            noiseCfg.SeedSalt = 1000u + i;
            RunIndoorReferenceCapture(*device, *rgStream.Frame, nextFrame, services, *sceneAS,
                                      tracer, noiseCfg, {}, realizations[i]);
        }

        constexpr uint32_t kHistoryCap = 32u;
        const GIGatherNoisePrediction prediction =
            PredictGatherArmNoiseFromReadbacks(realizations, kHistoryCap, GIGateTier::T3);
        ASSERT_TRUE(prediction.Valid);
        RecordProperty("ThinWall_Ref1Spp_SingleFrameP95",
                       std::to_string(prediction.SingleFrameRelativeStdDevP95));
        RecordProperty("ThinWall_Ref1Spp_PredictedM4", std::to_string(prediction.PredictedM4));
        EXPECT_EQ(prediction.RealizationCount, kRealizations);
        EXPECT_EQ(prediction.ValidPixelCount, kNoisePixels);
        EXPECT_GT(prediction.SingleFrameRelativeStdDevP95, 0.5);
        // Must sit strictly below the sqrt(K) single-nonzero-sample estimator ceiling.
        EXPECT_LT(prediction.SingleFrameRelativeStdDevP95,
                  0.9 * std::sqrt(static_cast<double>(kRealizations)));
        EXPECT_NEAR(prediction.PredictedM4,
                    prediction.SingleFrameRelativeStdDevP95 / std::sqrt(63.0), 1.0e-9);
        EXPECT_TRUE(prediction.ExceedsPruneLimit)
            << "unguided 1-spp reference path tracer in a 5%-window room must exceed 3x T3 M4";

        // Measure a real streaming N = 32 EMA (alpha = 1/32) drawn i.i.d. from the 64 GPU 1-spp
        // realizations and verify the sigma / sqrt(2N - 1) predictor matches measured EMA M4.
        std::vector<std::vector<float>> realizationLuma(kRealizations, std::vector<float>(kNoisePixels));
        for (uint32_t r = 0u; r < kRealizations; ++r)
        {
            ASSERT_EQ(realizations[r].Pixels.size(), kNoisePixels);
            for (size_t p = 0u; p < kNoisePixels; ++p)
            {
                realizationLuma[r][p] =
                    GameEngine::ColorUtils::LinearRec709Luminance(realizations[r].Pixels[p]);
            }
        }

        constexpr double kAlpha = 1.0 / static_cast<double>(kHistoryCap);
        constexpr uint32_t kWarmupFrames = 5u * kHistoryCap;  // 160 frames
        constexpr uint32_t kT3WindowFrames = 640u;
        constexpr uint32_t kLongWindowFrames = 2560u;

        std::vector<double> emaState(kNoisePixels, 0.0);
        for (size_t p = 0u; p < kNoisePixels; ++p)
            emaState[p] = static_cast<double>(realizationLuma[0][p]);

        uint64_t rngState = 0x51A7E20261214ull;
        for (uint32_t w = 0u; w < kWarmupFrames; ++w)
        {
            const uint32_t draw = static_cast<uint32_t>(NextSplitMix64(rngState) % kRealizations);
            for (size_t p = 0u; p < kNoisePixels; ++p)
                emaState[p] += kAlpha * (static_cast<double>(realizationLuma[draw][p]) - emaState[p]);
        }

        GIM4StreamingAccumulator emaAccum640;
        ASSERT_TRUE(emaAccum640.Initialize(kNoiseSide, kNoiseSide));
        GIM4StreamingAccumulator emaAccumLong;
        ASSERT_TRUE(emaAccumLong.Initialize(kNoiseSide, kNoiseSide));
        std::vector<float> emaFrame(kNoisePixels, 0.0f);

        for (uint32_t f = 0u; f < kLongWindowFrames; ++f)
        {
            const uint32_t draw = static_cast<uint32_t>(NextSplitMix64(rngState) % kRealizations);
            for (size_t p = 0u; p < kNoisePixels; ++p)
            {
                emaState[p] += kAlpha * (static_cast<double>(realizationLuma[draw][p]) - emaState[p]);
                emaFrame[p] = static_cast<float>(emaState[p]);
            }
            if (f < kT3WindowFrames)
                ASSERT_TRUE(emaAccum640.AddFrame(emaFrame));
            ASSERT_TRUE(emaAccumLong.AddFrame(emaFrame));
        }

        const GITemporalStabilityResult measured640 = emaAccum640.Finalize();
        const GITemporalStabilityResult measuredLong = emaAccumLong.Finalize();
        ASSERT_TRUE(measured640.Valid);
        ASSERT_TRUE(measuredLong.Valid);
        EXPECT_EQ(measured640.FrameCount, kT3WindowFrames);
        RecordProperty("ThinWall_Ref1Spp_MeasuredEmaM4_640", std::to_string(measured640.Percentile95));
        RecordProperty("ThinWall_Ref1Spp_MeasuredEmaM4_2560", std::to_string(measuredLong.Percentile95));

        const double predToMeasuredRatio = measuredLong.Percentile95 / prediction.PredictedM4;
        RecordProperty("ThinWall_Ref1Spp_EmaMeasuredToPredRatio", std::to_string(predToMeasuredRatio));
        EXPECT_GE(predToMeasuredRatio, 0.70);
        EXPECT_LE(predToMeasuredRatio, 1.30);

        GIGateSample m4Sample{};
        m4Sample.TemporalStability = measured640;
        const GIGateReport m4Report = EvaluateGIGateReport(m4Sample, GIGateConfig{GIGateTier::T3});
        EXPECT_EQ(m4Report.M4, GIGateCheckStatus::Failed);
        EXPECT_FALSE(m4Report.AllPassed);
    }
}

TEST(GIGateSceneGpuTests, OutdoorTerrainWaterAndAirPointGateScene)
{
    using namespace GameEngine::Engine::Renderer::Pipeline;

    std::string skipReason;
    auto device = CreateGateRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDev = MakeScopeGuard([dev = device.get()]() { ShutdownGateDevice(dev); });

    GameEngine::TerrainECS::TerrainService::Initialize();
    const auto shutdownTerrainService =
        MakeScopeGuard([]() { GameEngine::TerrainECS::TerrainService::Shutdown(); });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeGuard([&services]() { services.Shutdown(); });

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeGuard([&tracer]() { tracer.StopSession(); });

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeGuard([&rgStream]() { rgStream.Frame.reset(); });

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    GameEngine::TerrainECS::RegisterTerrainPipelineNodes(registry);
    GameEngine::CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = services.EnsureFeature<GameEngine::TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(device.get()));
    auto& cbtFeature = services.EnsureFeature<GameEngine::CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*device, services))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    const TextureHandle heights = UploadOutdoorRidgeHeightmap(*device, 65u);
    const auto destroyHeights = MakeScopeGuard(
        [dev = device.get(), heights]()
        {
            if (dev && heights.IsValid())
                dev->DestroyTexture(heights);
        });
    ASSERT_TRUE(heights.IsValid());

    GameEngine::TerrainECS::TerrainInstanceInfo info{};
    info.Corner = GameEngine::TerrainECS::TerrainCorner(WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
    info.SizeX = 64.0f;
    info.SizeZ = 64.0f;
    info.AuthoredSizeX = 64.0f;
    info.AuthoredSizeZ = 64.0f;
    info.HeightScale = 24.0f;
    info.WorldMaxY = 24.0f;
    info.HeightmapTexture = heights;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    terrainFeature.SetActiveTerrains({info});

    GameEngine::CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbtFeature.SetActive(true, classify, 8.0f, GameEngine::Components::kNoTerrainSeaLevel,
                         GameEngine::CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

    auto& ocean = services.EnsureFeature<GameEngine::Ocean::OceanRenderFeature>();
    ocean.SetHasOcean(true);
    GameEngine::Ocean::OceanParamsGPU oceanParams{};
    oceanParams.SeaLevel = 4.0f;
    oceanParams.DeepColor = ColorLinear(0.04f, 0.12f, 0.48f, 1.0f);
    oceanParams.SubSurfaceShallowCol = ColorLinear(0.06f, 0.24f, 0.68f, 1.0f);
    ocean.SetParams(oceanParams);

    const CameraData outdoorCam = MakeGateCamera(
        Vector3(-12.0f, 20.0f, -12.0f), Vector3(0.0f, 6.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f, 0.25f, 2000.0f);
    const CameraId camId = services.Views().AllocateCamera("GIGateOutdoorCam");
    services.Views().SetCameraData(camId, outdoorCam, CameraRanges{0.25f, 2000.0f});
    const ViewId viewId = services.Views().AllocateView("GIGateOutdoorView", camId, ViewPurpose::Game);
    services.Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    RenderPipelineInstance pipeline(services, registry);
    pipeline.SetBlueprint(MakeOutdoorGateBlueprint());

    TextureDesc colorDesc{};
    colorDesc.width = 64u;
    colorDesc.height = 64u;
    colorDesc.depth = 1u;
    colorDesc.mipLevels = 1u;
    colorDesc.arrayLayers = 1u;
    colorDesc.sampleCount = 1u;
    colorDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    colorDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource |
                                            TextureUsage::TransferSrc | TextureUsage::TransferDst);
    colorDesc.debugName = "GIGateOutdoor.Color";

    TextureDesc depthDesc{};
    depthDesc.width = 64u;
    depthDesc.height = 64u;
    depthDesc.depth = 1u;
    depthDesc.mipLevels = 1u;
    depthDesc.arrayLayers = 1u;
    depthDesc.sampleCount = 1u;
    depthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    depthDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    depthDesc.debugName = "GIGateOutdoor.Depth";

    const ExtractedLight sun =
        MakeSunLight(Vector3(0.25f, -0.95f, 0.15f), ColorLinear(1.0f, 0.98f, 0.92f, 1.0f), 12.0f);

    GIReferenceSessionConfig outdoorCfg{};
    outdoorCfg.Mode = GIReferenceMode::IndirectDiffuse;
    outdoorCfg.WorldId = 21u;
    outdoorCfg.Width = 16u;
    outdoorCfg.Height = 16u;
    outdoorCfg.TargetSamples = 32u;
    outdoorCfg.SamplesPerFrame = 16u;
    outdoorCfg.MaxBounces = 6u;
    outdoorCfg.RussianRouletteStartBounce = 3u;
    outdoorCfg.SkyIntensityScale = 0.0f;
    outdoorCfg.Camera = outdoorCam;
    outdoorCfg.AirPoints = {
        {Vector3(0.0f, 15.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), false},
        {Vector3(-24.0f, 10.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), false},
        {Vector3(10.0f, 12.0f, 8.0f), Vector3(0.0f, 1.0f, 0.0f), true},
        {Vector3(-12.0f, 14.0f, -10.0f), Vector3(0.0f, -1.0f, 0.0f), true},
    };

    uint64_t nextFrame = 1u;
    outdoorCfg.SeedSalt = 501u;
    GIReferenceReadbackResult rb1{};
    RunOutdoorGateCapture(*device, *rgStream.Frame, nextFrame, services, *sceneAS, pipeline, tracer,
                          viewId, colorDesc, depthDesc, sun, outdoorCfg, rb1);

    outdoorCfg.SeedSalt = 502u;
    GIReferenceReadbackResult rb2{};
    RunOutdoorGateCapture(*device, *rgStream.Frame, nextFrame, services, *sceneAS, pipeline, tracer,
                          viewId, colorDesc, depthDesc, sun, outdoorCfg, rb2);

    EXPECT_EQ(rb1.TerrainStepCapTerminations, 0u);
    EXPECT_EQ(rb2.TerrainStepCapTerminations, 0u);
    // Occasional single-ray grazing secondary bounces on a steep ridge vary across GPU rounding.
    EXPECT_LE(rb1.TerrainBackFacingTerminations, 4u);
    EXPECT_LE(rb2.TerrainBackFacingTerminations, 4u);
    EXPECT_GT(rb1.MeanLuminance, 0.01) << "outdoor terrain/water indirect irradiance must be positive";
    ASSERT_EQ(rb1.AirPointIrradiance.size(), 4u);
    for (const ColorLinear& pt : rb1.AirPointIrradiance)
    {
        const float luma = GameEngine::ColorUtils::LinearRec709Luminance(pt);
        EXPECT_TRUE(std::isfinite(luma));
        EXPECT_GT(luma, 0.01f);
    }

    EXPECT_DOUBLE_EQ(
        EvaluateAirPointMeanRelativeError(rb1.AirPointIrradiance, rb1.AirPointIrradiance), 0.0);
    const double seedAirErr =
        EvaluateAirPointMeanRelativeError(rb2.AirPointIrradiance, rb1.AirPointIrradiance);
    ASSERT_TRUE(std::isfinite(seedAirErr));
    RecordProperty("OutdoorTerrainWater_MeanLuminance", std::to_string(rb1.MeanLuminance));
    RecordProperty("OutdoorTerrainWater_AirPointSeedErr", std::to_string(seedAirErr));
    EXPECT_LE(seedAirErr, 0.15);

    GIReferenceReadbackResult perturbed = rb1;
    for (ColorLinear& pt : perturbed.AirPointIrradiance)
        pt = ColorLinear(pt.r * 1.20f, pt.g * 1.20f, pt.b * 1.20f, pt.a);
    EXPECT_NEAR(
        EvaluateAirPointMeanRelativeError(perturbed.AirPointIrradiance, rb1.AirPointIrradiance),
        0.20, 1.0e-5);
}

TEST(GIGateSceneGpuTests, FarSectorParityGateSceneAtOneThousandKilometers)
{
    std::string skipReason;
    auto device = CreateGateRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDev = MakeScopeGuard([dev = device.get()]() { ShutdownGateDevice(dev); });

    // Sector 976 * 1024 m = 999,424 m (~1,000 km from world origin).
    const GIReferenceReadbackResult originRb = CaptureBoxInSector(*device, 0);
    const GIReferenceReadbackResult farRb = CaptureBoxInSector(*device, 976);

    const GIIrradianceErrorResult parity = EvaluateIrradianceAgainstReference(farRb, originRb);
    ASSERT_TRUE(parity.Valid);
    RecordProperty("FarSector1000km_M1", std::to_string(parity.M1LuminanceError));
    RecordProperty("FarSector1000km_M1c", std::to_string(parity.M1cChromaError));
    RecordProperty("FarSector1000km_M2", std::to_string(parity.M2EnergyRatio));
    // ~5x margin over the ~0.00095 float-offset delta at 1,000 km with matched seeds.
    EXPECT_LE(parity.M1LuminanceError, 0.005);
    EXPECT_LE(parity.M1cChromaError, 0.005);
    EXPECT_GE(parity.M2EnergyRatio, 0.995);
    EXPECT_LE(parity.M2EnergyRatio, 1.005);

    const double airErr =
        EvaluateAirPointMeanRelativeError(farRb.AirPointIrradiance, originRb.AirPointIrradiance);
    ASSERT_TRUE(std::isfinite(airErr));
    RecordProperty("FarSector1000km_AirPointErr", std::to_string(airErr));
    EXPECT_LE(airErr, 0.005);
}

// On a strictly grayscale uniform closed box, every pixel across multi-tick 64x64
// dispatches must remain grayscale (R == G == B) with no zeroed channels or tiles.
TEST(GIGateSceneGpuTests, UniformClosedBoxPreservesZeroChromaAcrossMultiTickDispatches)
{
    std::string skipReason;
    auto device = CreateGateRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDev = MakeScopeGuard([dev = device.get()]() { ShutdownGateDevice(dev); });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeGuard([&services]() { services.Shutdown(); });

    const GameEngine::Mesh cubeMesh = BuildInwardCubeMesh(2.0f, "UniformClosedBoxMultiTick");
    const uint32_t meshIdx = RegisterGateMesh(services, cubeMesh);
    const uint32_t matIdx = RegisterGateMaterial(
        services, "UniformClosedBoxMultiTickMat", ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
        ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 1.0f);
    services.GetGPUScene()->AddInstance(MakeGateInstance(meshIdx, matIdx));
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeGuard([&tracer]() { tracer.StopSession(); });

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeGuard([&rgStream]() { rgStream.Frame.reset(); });

    GIReferenceSessionConfig cfg{};
    cfg.Width = 64u;
    cfg.Height = 64u;
    cfg.TargetSamples = 256u;
    cfg.SamplesPerFrame = 4u;
    cfg.MaxBounces = 64u;
    cfg.RussianRouletteStartBounce = 3u;
    cfg.SkyIntensityScale = 0.0f;
    cfg.Camera = MakeGateCamera(Vector3(0.0f, 0.0f, -0.5f), Vector3(0.0f, 0.0f, 1.0f),
                                Vector3(0.0f, 1.0f, 0.0f), 1.0471976f, 1.0f);

    uint64_t nextFrame = 0u;
    const GIReferenceMode kModes[4] = {
        GIReferenceMode::IndirectDiffuse,
        GIReferenceMode::Full,
        GIReferenceMode::IndirectDiffuse,
        GIReferenceMode::Full,
    };
    for (uint32_t pass = 0u; pass < 4u; ++pass)
    {
        cfg.Mode = kModes[pass];
        cfg.SeedSalt = 301u + pass;
        GIReferenceReadbackResult rb{};
        RunIndoorReferenceCapture(*device, *rgStream.Frame, nextFrame, services, *sceneAS, tracer,
                                  cfg, {}, rb);
        ASSERT_EQ(rb.Pixels.size(), static_cast<size_t>(cfg.Width) * cfg.Height);

        uint32_t chromaCorruptPixels = 0u;
        uint32_t lowChannelPixels = 0u;
        uint32_t firstBadIdx = 0u;
        for (size_t i = 0u; i < rb.Pixels.size(); ++i)
        {
            const ColorLinear& p = rb.Pixels[i];
            const float maxDiff = std::max(
                std::fabs(p.r - p.g),
                std::max(std::fabs(p.r - p.b), std::fabs(p.g - p.b)));
            const float minCh = std::min(p.r, std::min(p.g, p.b));
            const bool badChroma = !std::isfinite(maxDiff) || maxDiff > 1.0e-4f;
            const bool badLow = !std::isfinite(minCh) || minCh <= 0.5f || !(p.a > 0.0f);
            if ((badChroma || badLow) && chromaCorruptPixels == 0u && lowChannelPixels == 0u)
                firstBadIdx = static_cast<uint32_t>(i);
            if (badChroma)
                ++chromaCorruptPixels;
            if (badLow)
                ++lowChannelPixels;
        }
        EXPECT_EQ(chromaCorruptPixels, 0u)
            << "pass=" << pass << " mode=" << static_cast<uint32_t>(cfg.Mode)
            << " firstBad=(" << (firstBadIdx % cfg.Width) << "," << (firstBadIdx / cfg.Width) << ")"
            << " rgb=(" << rb.Pixels[firstBadIdx].r << ", " << rb.Pixels[firstBadIdx].g << ", "
            << rb.Pixels[firstBadIdx].b << ", a=" << rb.Pixels[firstBadIdx].a << ")";
        EXPECT_EQ(lowChannelPixels, 0u)
            << "pass=" << pass << " mode=" << static_cast<uint32_t>(cfg.Mode)
            << " firstBad=(" << (firstBadIdx % cfg.Width) << "," << (firstBadIdx / cfg.Width) << ")"
            << " rgb=(" << rb.Pixels[firstBadIdx].r << ", " << rb.Pixels[firstBadIdx].g << ", "
            << rb.Pixels[firstBadIdx].b << ", a=" << rb.Pixels[firstBadIdx].a << ")";
    }
}
