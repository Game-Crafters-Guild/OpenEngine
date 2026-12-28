#include "Engine/Rendering/GIReferencePathTracer.h"

#include "GIReferencePathTracerDetail.h"
#include "CBTTerrain/GITerrainClipmap.h"
#include "CBTTerrain/GIWaterPlaneList.h"
#include "CBTTerrainECS/GITraceSceneFeature.h"
#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/DDGISkinnedGeometry.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include <glm/glm.hpp>

namespace GameEngine::Engine::Renderer
{

namespace
{

constexpr uint32_t kMaxImageDimension = 4096u;
constexpr uint32_t kMaxSamplesPerDispatch = 512u;
constexpr uint32_t kMaxTerrainMarchStepsLimit = 4096u;
constexpr uint64_t kMeshGeometryRowBytes = 40u;

constexpr TlasInstanceUploadRing::SlotNames kGIReferenceTlasInstanceSlotNames = {
    "GIReference.TlasInstances.0",
    "GIReference.TlasInstances.1",
    "GIReference.TlasInstances.2",
    "GIReference.TlasInstances.3",
    "GIReference.TlasInstances.4",
};
static_assert(kGIReferenceTlasInstanceSlotNames.size() == 5u,
              "Update kGIReferenceTlasInstanceSlotNames when kMaxSupportedFramesInFlight changes");

uint64_t AlignUp256(uint64_t value)
{
    return (value + 255ull) & ~255ull;
}

double ComputeMeanLuminance(std::span<const ColorLinear> colors)
{
    if (colors.empty())
        return 0.0;
    double sum = 0.0;
    for (const ColorLinear& color : colors)
    {
        sum += 0.2126 * static_cast<double>(color.r) +
               0.7152 * static_cast<double>(color.g) +
               0.0722 * static_cast<double>(color.b);
    }
    return sum / static_cast<double>(colors.size());
}

uint64_t ComputeSkinPoseHash(Rendering::IDevice* device, const SkinPaletteAtlas& palette,
                             const std::vector<Rendering::GPUInstance>& instances,
                             std::span<const DDGISkinnedGeometry::SkinnedTlasRow> tlasRows)
{
    uint64_t hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, palette.GetCurrentFrameTotalBones());
    hash = Hashing::Fnv1a64Value(hash, tlasRows.size());
    for (const DDGISkinnedGeometry::SkinnedTlasRow& row : tlasRows)
    {
        if (row.InstanceIndex >= instances.size())
            continue;
        const Rendering::GPUInstance& inst = instances[row.InstanceIndex];
        hash = Hashing::Fnv1a64Value(hash, row.InstanceIndex);
        hash = Hashing::Fnv1a64Value(hash, inst.runtimeId);
        hash = Hashing::Fnv1a64Value(hash, inst.skinPaletteOffset);
    }
    const Rendering::BufferHandle paletteBuf = palette.GetBuffer();
    const uint64_t usedBones =
        static_cast<uint64_t>(SkinPaletteAtlas::kIdentityBoneCount) + palette.GetCurrentFrameTotalBones();
    const uint64_t hashBytes = std::min(palette.GetBufferBytes(), usedBones * SkinPaletteAtlas::kBytesPerBone);
    if (device && paletteBuf.IsValid() && hashBytes > 0u)
    {
        if (const void* mapped = device->MapBuffer(paletteBuf))
            hash = Hashing::Fnv1a64(mapped, static_cast<size_t>(hashBytes), hash);
    }
    return hash;
}

Mathematics::WorldPosition ResolveCameraEyeWS(const Rendering::CameraData& camera)
{
    const bool eyeFinite =
        std::isfinite(camera.Eye.X) && std::isfinite(camera.Eye.Y) && std::isfinite(camera.Eye.Z);
    if (eyeFinite && CameraEyeMatchesSector(camera))
        return CameraEye(camera);
    return Mathematics::WorldPosition(static_cast<double>(camera.cameraPos.x),
                                      static_cast<double>(camera.cameraPos.y),
                                      static_cast<double>(camera.cameraPos.z));
}

bool CheckOutdoorPointDistance(std::string_view label, double x, double y, double z,
                               double limitMeters, std::string& outError)
{
    const double limitKm = limitMeters * 1.0e-3;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
    {
        outError = std::format(
            "Outdoor GI reference capture refused: {} position is not finite. Move the camera and "
            "air points within {:.0f} km ({:.0f} m) of the world origin where float32 spacing stays "
            "below the 2 cm terrain shadow offset (anchor-relative reference tracing is a follow-up).",
            label, limitKm, limitMeters);
        return false;
    }
    const double dist = std::sqrt(x * x + y * y + z * z);
    if (!std::isfinite(dist) || dist > limitMeters)
    {
        outError = std::format(
            "Outdoor GI reference capture refused: {} is {:.1f} km from the world origin, exceeding "
            "the {:.0f} km ({:.0f} m) limit where float32 spacing approaches the 2 cm terrain shadow "
            "offset. Move the camera and air points within {:.0f} km of the world origin "
            "(anchor-relative reference tracing is a follow-up).",
            label, dist * 1.0e-3, limitKm, limitMeters, limitKm);
        return false;
    }
    return true;
}

Mathematics::WorldPosition ResolveTraceSceneCenterWS(const GIReferenceSessionConfig& config)
{
    if (config.Mode == GIReferenceMode::AirPoints && !config.AirPoints.empty())
    {
        const Mathematics::Vector3& pt = config.AirPoints[0].Position;
        return Mathematics::WorldPosition(static_cast<double>(pt.x), static_cast<double>(pt.y),
                                          static_cast<double>(pt.z));
    }
    return ResolveCameraEyeWS(config.Camera);
}

uint64_t HashTraceSceneState(const CBTTerrainECS::GITraceSceneFrame& traceScene)
{
    const bool hasTerrain = traceScene.HasTerrainClipmap();
    const bool hasWater = traceScene.HasWaterPlanes();
    uint64_t hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, static_cast<uint8_t>(hasTerrain));
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint8_t>(hasWater));
    if (hasTerrain)
    {
        hash = Hashing::Fnv1a64Value(hash, traceScene.TerrainBakeSerial);
        hash = Hashing::Fnv1a64(&traceScene.ClipmapGPUParams, sizeof(traceScene.ClipmapGPUParams), hash);
    }
    if (hasWater)
    {
        hash = Hashing::Fnv1a64Value(hash, traceScene.WaterPlaneCount);
        hash = Hashing::Fnv1a64Value(hash, traceScene.WaterContentKey);
        hash = Hashing::Fnv1a64Value(hash, traceScene.WaterAnchorSector.x);
        hash = Hashing::Fnv1a64Value(hash, traceScene.WaterAnchorSector.z);
    }
    return hash;
}

struct DummyTexUploadData
{
    Rendering::RenderGraph::RGTexture TargetRG{};
    Rendering::BufferHandle UploadBuf{};
    uint64_t UploadOffset = 0u;
    size_t RowPitchBytes = 8u;
};

void DeclareDummyTexUpload(Rendering::RenderGraph::RGPassBuilder& builder,
                           Rendering::RenderGraph::RGTexture targetRG)
{
    builder.Write(targetRG, Rendering::RenderGraph::RGTextureWrite::CopyDst);
}

void ExecuteDummyTexUpload(Rendering::RenderGraph::RGContext& ctx, const DummyTexUploadData& data)
{
    if (!ctx.Cmd)
        return;
    const Rendering::TextureHandle tex = ctx.GetTexture(data.TargetRG);
    if (!tex.IsValid())
        return;
    ctx.Cmd->CopyBufferToTextureSubresource(data.UploadBuf, tex, 0u, 0u, 1u, 1u,
                                            static_cast<size_t>(data.UploadOffset), data.RowPitchBytes,
                                            1u, 0u, 0u, 0u, Rendering::ResourceState::CopyDest);
}

Rendering::RenderGraph::RGTexture ImportDummyClipmapTexture(Rendering::RenderGraph::RGFrame& frame,
                                                            const char* name,
                                                            const char* initPassName,
                                                            Rendering::TextureFormat format,
                                                            const void* initBytes, size_t byteCount)
{
    Rendering::TextureDesc desc{};
    desc.width = 1u;
    desc.height = 1u;
    desc.depth = 1u;
    desc.mipLevels = 1u;
    desc.arrayLayers = 1u;
    desc.sampleCount = 1u;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource |
                                       Rendering::TextureUsage::TransferDst);
    desc.flags = Rendering::TextureCreateFlags::ForceArrayView;
    desc.debugName = name;
    bool fresh = false;
    const Rendering::RenderGraph::RGTexture texRG = frame.ImportPersistentTexture(name, desc, &fresh);
    if (fresh && texRG.IsValid())
    {
        auto upload = frame.AllocUpload(byteCount, 16u);
        if (upload.Valid())
        {
            std::memcpy(upload.Ptr, initBytes, byteCount);
            const DummyTexUploadData data{texRG, upload.Buffer, upload.Offset, byteCount};
            frame.AddPass(
                initPassName, Rendering::PassPhase::kEarlySetup,
                [texRG](Rendering::RenderGraph::RGPassBuilder& b) { DeclareDummyTexUpload(b, texRG); },
                [data](Rendering::RenderGraph::RGContext& ctx) { ExecuteDummyTexUpload(ctx, data); });
            frame.MarkPersistentTextureInitialized(texRG);
        }
        else
        {
            return {};
        }
    }
    return texRG;
}

Rendering::RenderGraph::RGBuffer ImportDummyWaterBuffer(Rendering::RenderGraph::RGFrame& frame)
{
    Rendering::BufferDesc desc{};
    desc.size = sizeof(CBTTerrain::GIWaterPlaneBufferGPU);
    desc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage |
                                       Rendering::BufferUsage::TransferDst);
    desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    desc.debugName = "GIReference.DummyWaterPlanes";
    bool fresh = false;
    const Rendering::RenderGraph::RGBuffer bufRG =
        frame.ImportPersistentBuffer("GIReference.DummyWaterPlanes", desc, &fresh);
    if (fresh && bufRG.IsValid())
        frame.AddBufferZeroInit(bufRG, "GIReference.DummyWaterPlanes.ZeroInit");
    return bufRG;
}

struct TracePassDeclareState
{
    Rendering::RenderGraph::RGAccelerationStructure TlasRG{};
    Rendering::RenderGraph::RGBuffer InstancesRG{};
    Rendering::RenderGraph::RGTexture MapAtlasRG{};
    Rendering::RenderGraph::RGBuffer MapTableRG{};
    Rendering::RenderGraph::RGTexture SkyRG{};
    Rendering::RenderGraph::RGTexture ClipmapBaseRG{};
    Rendering::RenderGraph::RGTexture ClipmapMinMaxRG{};
    Rendering::RenderGraph::RGBuffer WaterPlanesRG{};
    Rendering::RenderGraph::RGBuffer TerrainCountersRG{};
    Rendering::RenderGraph::RGTexture AccumRG{};
    Rendering::RenderGraph::RGBuffer AirAccumRG{};
    GIReferenceMode PassMode = GIReferenceMode::Full;
};

void DeclareTracePassResources(Rendering::RenderGraph::RGPassBuilder& builder,
                               const TracePassDeclareState& state)
{
    builder.RequestAsyncCompute();
    namespace RG = Rendering::RenderGraph;
    builder.PreventCulling();
    builder.Read(state.TlasRG);
    if (state.InstancesRG.IsValid())
        builder.Read(state.InstancesRG, RG::RGBufferRead::Storage);
    if (state.MapAtlasRG.IsValid())
        builder.Read(state.MapAtlasRG, RG::RGTextureRead::Sampled);
    if (state.MapTableRG.IsValid())
        builder.Read(state.MapTableRG, RG::RGBufferRead::Storage);
    if (state.SkyRG.IsValid())
        builder.Read(state.SkyRG, RG::RGTextureRead::Sampled);
    if (state.ClipmapBaseRG.IsValid())
        builder.Read(state.ClipmapBaseRG, RG::RGTextureRead::SampledCompute);
    if (state.ClipmapMinMaxRG.IsValid())
        builder.Read(state.ClipmapMinMaxRG, RG::RGTextureRead::SampledCompute);
    if (state.WaterPlanesRG.IsValid())
        builder.Read(state.WaterPlanesRG, RG::RGBufferRead::Storage);
    if (state.TerrainCountersRG.IsValid())
        builder.Write(state.TerrainCountersRG, RG::RGBufferWrite::Storage);
    if (state.PassMode == GIReferenceMode::AirPoints)
    {
        builder.Write(state.AirAccumRG, RG::RGBufferWrite::Storage);
        builder.Read(state.AccumRG, RG::RGTextureRead::Storage);
    }
    else
    {
        builder.Write(state.AccumRG, RG::RGTextureWrite::Storage);
        builder.Read(state.AirAccumRG, RG::RGBufferRead::Storage);
    }
}

struct TracePassExecState
{
    GIReferenceDetail::GIReferenceDispatchBindArgs BindArgs{};
    Rendering::RenderGraph::RGTexture AccumRG{};
    Rendering::RenderGraph::RGBuffer AirAccumRG{};
    Rendering::RenderGraph::RGTexture ClipmapBaseRG{};
    Rendering::RenderGraph::RGTexture ClipmapMinMaxRG{};
    Rendering::RenderGraph::RGBuffer WaterPlanesRG{};
    Rendering::RenderGraph::RGBuffer TerrainCountersRG{};
    Rendering::ComputePipelineId PipeId{};
    Rendering::DescriptorSetLayoutDesc SetLayout{};
    const Rendering::ShaderMeta* Meta = nullptr;
    const char* PassName = nullptr;
};

void ExecuteTracePass(Rendering::RenderGraph::RGContext& ctx, TracePassExecState state)
{
    Rendering::IDevice* dev = ctx.GetDevice();
    Rendering::CommandList* cmd = ctx.Cmd;
    if (!dev || !cmd || !state.Meta)
        return;
    state.BindArgs.AccumTarget = ctx.GetTexture(state.AccumRG);
    state.BindArgs.AirPointAccumBuffer = ctx.GetBuffer(state.AirAccumRG);
    state.BindArgs.ClipmapBase = ctx.GetTexture(state.ClipmapBaseRG);
    state.BindArgs.ClipmapMinMax = ctx.GetTexture(state.ClipmapMinMaxRG);
    state.BindArgs.WaterPlanesBuffer = ctx.GetBuffer(state.WaterPlanesRG);
    state.BindArgs.TerrainCountersBuffer = ctx.GetBuffer(state.TerrainCountersRG);
    if (!state.BindArgs.AccumTarget.IsValid() || !state.BindArgs.AirPointAccumBuffer.IsValid() ||
        !state.BindArgs.ClipmapBase.IsValid() || !state.BindArgs.ClipmapMinMax.IsValid() ||
        !state.BindArgs.WaterPlanesBuffer.IsValid() ||
        !state.BindArgs.TerrainCountersBuffer.IsValid())
    {
        return;
    }
    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(state.PipeId);
    if (!pipe.IsValid())
        return;
    GIReferenceDetail::BindAndDispatchGIReferenceKernel(*dev, *cmd, pipe, state.SetLayout,
                                                        *state.Meta, state.BindArgs, state.PassName);
}

bool IsFiniteDMat4(const glm::dmat4& matrix)
{
    constexpr double kMaxFloat = static_cast<double>(std::numeric_limits<float>::max());
    for (int col = 0; col < 4; ++col)
    {
        for (int row = 0; row < 4; ++row)
        {
            const double value = matrix[col][row];
            if (!std::isfinite(value) || std::fabs(value) > kMaxFloat)
                return false;
        }
    }
    return true;
}

// Camera-relative inverse view-projection (clip -> world offset from cameraPos.xyz) built in
// double precision to avoid near/mid cancellation when the camera is far from the world origin.
Mathematics::Matrix4x4 ComputeInvViewProjCamRel(const Rendering::CameraData& camera)
{
    const Mathematics::Matrix4x4 zeroMatrix(glm::mat4(0.0f));
    const bool hasProj = camera.proj != zeroMatrix;
    const bool hasView = camera.view != zeroMatrix;
    const bool hasViewRel = camera.viewRel != zeroMatrix;
    if (hasProj && (hasView || hasViewRel))
    {
        const Mathematics::Matrix4x4& viewSource = hasView ? camera.view : camera.viewRel;
        const glm::dmat4 viewRot(glm::dmat3(glm::dmat4(viewSource.GetGLM())));
        const glm::dmat4 vpCamRel = glm::dmat4(camera.proj.GetGLM()) * viewRot;
        const double det = glm::determinant(vpCamRel);
        if (std::isfinite(det) && det != 0.0)
        {
            const glm::dmat4 invCamRel = glm::inverse(vpCamRel);
            if (IsFiniteDMat4(invCamRel))
                return Mathematics::Matrix4x4(glm::mat4(invCamRel));
        }
    }

    if (camera.viewProj != zeroMatrix)
    {
        const glm::dmat4 vp(camera.viewProj.GetGLM());
        const double det = glm::determinant(vp);
        if (std::isfinite(det) && det != 0.0)
        {
            const glm::dmat4 invVp = glm::inverse(vp);
            const double eyeX = static_cast<double>(camera.cameraPos.x);
            const double eyeY = static_cast<double>(camera.cameraPos.y);
            const double eyeZ = static_cast<double>(camera.cameraPos.z);
            glm::dmat4 invCamRel = invVp;
            // Left-multiply by Translate(-eye): p_rel = p_world - eye * w.
            for (int col = 0; col < 4; ++col)
            {
                const double w = invVp[col][3];
                invCamRel[col][0] -= eyeX * w;
                invCamRel[col][1] -= eyeY * w;
                invCamRel[col][2] -= eyeZ * w;
            }
            if (IsFiniteDMat4(invCamRel))
                return Mathematics::Matrix4x4(glm::mat4(invCamRel));
        }
    }

    return Mathematics::Matrix4x4::Identity();
}

}  // namespace

namespace GIReferenceDetail
{

GIReferenceParamsUboGpu BuildGIReferenceParamsUbo(
    const Rendering::CameraData& camera, GIReferenceMode mode, uint32_t width, uint32_t height,
    uint32_t lightCount, uint32_t sampleBase, uint32_t samplesPerDispatch, uint32_t maxBounces,
    uint32_t rrStartBounce, uint32_t airPointCount, uint32_t seedSalt, float skyIntensityScale,
    const CBTTerrain::GITerrainClipmapGPUParams* terrainClipmap, bool waterEnabled)
{
    GIReferenceParamsUboGpu params{};
    params.InvViewProjCamRel = ComputeInvViewProjCamRel(camera);
    params.CameraPosWS = camera.cameraPos;
    params.Dispatch0[0] = width;
    params.Dispatch0[1] = height;
    params.Dispatch0[2] = static_cast<uint32_t>(mode);
    params.Dispatch0[3] = lightCount;
    params.Dispatch1[0] = sampleBase;
    params.Dispatch1[1] = std::max(samplesPerDispatch, 1u);
    params.Dispatch1[2] = std::clamp(maxBounces, 1u, kMaxBouncesLimit);
    params.Dispatch1[3] = std::min(rrStartBounce, params.Dispatch1[2]);
    params.Dispatch2[0] = airPointCount;
    params.Dispatch2[1] = seedSalt;
    params.Dispatch2[2] = waterEnabled ? 1u : 0u;
    params.SceneParams = Mathematics::Vector4(std::max(skyIntensityScale, 0.0f), kDefaultRayBiasScale,
                                              0.0f, 0.0f);
    if (terrainClipmap)
        params.TerrainClipmap = *terrainClipmap;
    return params;
}

void PackGIReferenceAirPoints(std::span<const GIReferenceAirPoint> airPoints,
                              std::vector<uint8_t>& outBytes)
{
    outBytes.resize(airPoints.size() * sizeof(GIReferenceAirPointGpu));
    auto* dst = reinterpret_cast<GIReferenceAirPointGpu*>(outBytes.data());
    for (size_t i = 0u; i < airPoints.size(); ++i)
    {
        GIReferenceAirPointGpu packed{};
        packed.PositionAndFlag = Mathematics::Vector4(airPoints[i].Position.x, airPoints[i].Position.y,
                                                      airPoints[i].Position.z,
                                                      airPoints[i].FullSphere ? 1.0f : 0.0f);
        packed.NormalAndPad =
            Mathematics::Vector4(airPoints[i].Normal.x, airPoints[i].Normal.y, airPoints[i].Normal.z, 0.0f);
        dst[i] = packed;
    }
}

bool BindAndDispatchGIReferenceKernel(Rendering::IDevice& device, Rendering::CommandList& cmd,
                                      Rendering::PipelineHandle pipeline,
                                      const Rendering::DescriptorSetLayoutDesc& layout,
                                      const Rendering::ShaderMeta& meta,
                                      const GIReferenceDispatchBindArgs& args,
                                      const char* debugName)
{
    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = layout;
    dsDesc.transient = true;
    dsDesc.debugName = debugName;
    const Rendering::DescriptorSetHandle ds = device.CreateDescriptorSet(dsDesc);
    if (!ds.IsValid())
        return false;

    if (!args.WaterPlanesBuffer.IsValid() || args.WaterPlanesBytes < sizeof(CBTTerrain::GIWaterPlaneBufferGPU) ||
        !args.TerrainCountersBuffer.IsValid() ||
        args.TerrainCountersBytes < sizeof(GIReferenceTerrainCountersGpu) ||
        !args.ClipmapBase.IsValid() || !args.ClipmapMinMax.IsValid() || !args.ClipmapPointSampler.IsValid())
    {
        Logger::Log::Error(
            "GIReferencePathTracer: missing terrain clipmap, water plane, or terrain counter bindings");
        return false;
    }

    Rendering::NamedDescriptorWriter writer(&device, ds, meta, 0u);
    bool bindingsOk = true;
    bindingsOk &= writer.TryAddUniformBuffer("GIReferenceParams", args.ParamsBuffer, args.ParamsOffset,
                                             sizeof(GIReferenceParamsUboGpu));
    bindingsOk &= writer.TryAddStorageBuffer("DDGIInstanceBuffer", args.InstanceBuffer, 0u,
                                             args.InstanceBytes);
    bindingsOk &= writer.TryAddStorageBuffer("DDGIMaterialBuffer", args.MaterialBuffer,
                                             args.MaterialOffset, args.MaterialBytes);
    bindingsOk &= writer.TryAddStorageBuffer("DDGILightBuffer", args.LightBuffer, args.LightOffset,
                                             args.LightBytes);
    bindingsOk &= writer.TryAddStorageBuffer("DDGIMeshGeometryBuffer", args.MeshGeomBuffer,
                                             args.MeshGeomOffset, args.MeshGeomBytes);
    bindingsOk &= writer.TryAddStorageBuffer("GIAirPointInput", args.AirPointInputBuffer,
                                             args.AirPointInputOffset, args.AirPointInputBytes);
    bindingsOk &= writer.TryAddStorageBuffer("GIAirPointAccum", args.AirPointAccumBuffer, 0u,
                                             args.AirPointAccumBytes);
    bindingsOk &= writer.TryAddStorageBuffer("DDGIMapTable", args.MapTableBuffer, 0u,
                                             args.MapTableBytes);
    bindingsOk &= writer.TryAddStorageBuffer("DDGISkinnedRowMap", args.SkinnedRowMapBuffer,
                                             args.SkinnedRowMapOffset, args.SkinnedRowMapBytes);
    bindingsOk &= writer.TryAddStorageBuffer("DDGISkinnedGeomRows", args.SkinnedGeomRowsBuffer,
                                             args.SkinnedGeomRowsOffset, args.SkinnedGeomRowsBytes);
    bindingsOk &= writer.TryAddStorageBuffer("GIWaterPlaneBuffer", args.WaterPlanesBuffer, 0u,
                                             args.WaterPlanesBytes);
    bindingsOk &= writer.TryAddStorageBuffer("GITerrainCounters", args.TerrainCountersBuffer, 0u,
                                             args.TerrainCountersBytes);
    bindingsOk &= writer.TryAddCombinedImageSampler("uClipmapBase", args.ClipmapBase,
                                                    args.ClipmapPointSampler);
    bindingsOk &= writer.TryAddCombinedImageSampler("uClipmapMinMax", args.ClipmapMinMax,
                                                    args.ClipmapPointSampler);
    if (args.MapAtlas.IsValid() && args.MapSampler.IsValid())
        bindingsOk &= writer.TryAddCombinedImageSampler("ge_ddgiMapAtlas", args.MapAtlas, args.MapSampler);
    if (!args.SkyCubeView.IsValid() && args.SkyCube.IsValid() && args.SkySampler.IsValid())
        bindingsOk &= writer.TryAddCombinedImageSampler("ge_giSkyRadiance", args.SkyCube, args.SkySampler);
    if (!writer.TryAddAccelerationStructure("uTlas", args.TlasSlot))
    {
        Logger::Log::Error("GIReferencePathTracer: shader reflects no 'uTlas' binding");
        return false;
    }
    if (!bindingsOk)
    {
        Logger::Log::Error("GIReferencePathTracer: one or more shader descriptor bindings failed to resolve");
        return false;
    }
    if (args.SkyCubeView.IsValid() && args.SkySampler.IsValid() &&
        !writer.TryAddCombinedImageSampler("ge_giSkyRadiance", args.SkyCubeView, args.SkySampler))
    {
        Logger::Log::Error("GIReferencePathTracer: shader reflects no 'ge_giSkyRadiance' binding");
        return false;
    }
    if (!args.AccumTarget.IsValid() || !writer.TryAddStorageImage("uAccumTarget", args.AccumTarget))
    {
        Logger::Log::Error("GIReferencePathTracer: failed to bind 'uAccumTarget' storage image");
        return false;
    }
    writer.Flush();

    cmd.SetPipeline(pipeline);
    cmd.BindDescriptorSet(0u, ds, pipeline);
    if (args.Mode == GIReferenceMode::AirPoints)
    {
        const uint32_t groupsX = (args.AirPointCount + 63u) / 64u;
        if (groupsX > 0u)
            cmd.Dispatch(groupsX, 1u, 1u);
    }
    else
    {
        const uint32_t groupsX = (args.Width + 7u) / 8u;
        const uint32_t groupsY = (args.Height + 7u) / 8u;
        if (groupsX > 0u && groupsY > 0u)
            cmd.Dispatch(groupsX, groupsY, 1u);
    }
    return true;
}

}  // namespace GIReferenceDetail

bool GIReferencePathTracer::ValidateOutdoorOriginDistance(const RenderServices& services,
                                                          const GIReferenceSessionConfig& config,
                                                          std::string& outError)
{
    outError.clear();
    if (!CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(services))
        return true;

    if (config.Mode != GIReferenceMode::AirPoints)
    {
        const Mathematics::WorldPosition eye = ResolveCameraEyeWS(config.Camera);
        if (!CheckOutdoorPointDistance("camera", eye.X, eye.Y, eye.Z,
                                       kMaxOutdoorOriginDistanceMeters, outError))
        {
            return false;
        }
    }
    for (size_t i = 0u; i < config.AirPoints.size(); ++i)
    {
        const Mathematics::Vector3& pt = config.AirPoints[i].Position;
        const std::string label = "airPoints[" + std::to_string(i) + "]";
        if (!CheckOutdoorPointDistance(label, static_cast<double>(pt.x), static_cast<double>(pt.y),
                                       static_cast<double>(pt.z), kMaxOutdoorOriginDistanceMeters,
                                       outError))
        {
            return false;
        }
    }
    return true;
}

GIReferencePathTracer::GIReferencePathTracer()
    : m_TlasInstanceRing(kGIReferenceTlasInstanceSlotNames)
{
}

GIReferencePathTracer::~GIReferencePathTracer()
{
    StopSession();
    ReleaseFallbackSampler();
}

bool GIReferencePathTracer::Initialize(Rendering::IDevice* device,
                                       SceneAccelerationStructureService* sceneAS,
                                       Rendering::GPUScene* gpuScene,
                                       Rendering::MeshGPURegistry* meshRegistry,
                                       MaterialSystem* materials)
{
    if (!device)
        return false;
    m_Device = device;
    m_SceneAS = sceneAS;
    m_GpuScene = gpuScene;
    m_MeshRegistry = meshRegistry;
    m_Materials = materials;
    return true;
}

void GIReferencePathTracer::OnDeviceRebuilt(Rendering::IDevice* device)
{
    if (m_SceneAS && m_TlasSlot.IsValid())
        m_SceneAS->ReleaseTlasChannel(m_TlasSlot);
    m_TlasSlot = {};
    m_Device = device;
    m_PathTraceKernel = {};
    m_MapAtlas.reset();
    if (m_SkinnedGeometry)
        m_SkinnedGeometry->AbandonDeviceObjects(device);
    m_SkinnedGeometry.reset();
    m_BuiltInstanceHash = 0u;
    m_PendingTlasHash = 0u;
    m_BuiltSceneContentHash = 0u;
    m_PendingSceneContentHash = 0u;
    m_HaveContentEpoch = false;
    m_LastContentEpoch = 0u;
    m_LastBlasAddressEpoch = 0u;
    m_HaveSkinPoseHash = false;
    m_LastSkinPoseHash = 0u;
    m_HaveMapAtlasLayoutEpoch = false;
    m_LastMapAtlasLayoutEpoch = 0u;
    m_HaveLightsHash = false;
    m_LastLightsHash = 0u;
    m_HaveMaterialStamp = false;
    m_LastMaterialStamp = {};
    m_HaveSkyStateHash = false;
    m_LastSkyStateHash = 0u;
    m_HaveTraceSceneHash = false;
    m_LastTraceSceneHash = 0u;
    m_TlasContentValid = false;
    m_HaveBuiltSceneContentHash = false;
    m_TlasBuildExecuted.reset();
    m_TlasConfirmTokenPool.Clear();
    m_TlasInstanceRing.Reset();
    m_TlasInstanceScratch.clear();
    m_PendingBlasBuildsScratch.clear();
    m_PackedAirPoints.clear();
    m_PackedLightsScratch.clear();
    m_ReadbackRing.Destroy(nullptr);
    m_FallbackSampler = {};
    m_PointSampler = {};
    m_LastError.clear();
    m_Active = false;
    m_ReadbackRequested = false;
    m_ReadbackInFlight = false;
    m_SampleCount = 0u;
}

void GIReferencePathTracer::OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                                               const Rendering::IDevice::GpuSyncToken& token)
{
    m_ReadbackRing.OnFrameSubmitted(frame, token);
    if (m_MapAtlas)
        m_MapAtlas->OnFrameSubmittedRG(frame, token);
    if (m_ReadbackInFlight && !m_ReadbackRing.HasPending())
    {
        m_ReadbackRing.Destroy(m_Device);
        m_ReadbackInFlight = false;
    }
}

void GIReferencePathTracer::OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame)
{
    m_ReadbackRing.OnFrameStreamRetired(frame);
    if (m_MapAtlas)
        m_MapAtlas->OnFrameStreamRetiredRG(frame);
    if (m_ReadbackInFlight && !m_ReadbackRing.HasPending())
    {
        m_ReadbackRing.Destroy(m_Device);
        m_ReadbackInFlight = false;
    }
}

bool GIReferencePathTracer::EnsureKernelsLoaded()
{
    return LoadDDGIComputeKernel(m_Device, "Shaders/gi_reference_pathtrace.shaderpkg",
                                 m_PathTraceKernel, "GIReference.PathTrace");
}

bool GIReferencePathTracer::EnsureFallbackSampler()
{
    if (!m_Device)
        return false;
    if (!m_FallbackSampler.IsValid())
    {
        m_FallbackSampler = m_Device->CreateSampler(
            Rendering::SamplerDesc::MaterialLinearClamp("GIReference.FallbackSampler"));
    }
    if (!m_PointSampler.IsValid())
    {
        m_PointSampler = m_Device->CreateSampler(
            Rendering::SamplerDesc::PointClamp("GIReference.ClipmapPointSampler"));
    }
    return m_FallbackSampler.IsValid() && m_PointSampler.IsValid();
}

void GIReferencePathTracer::ReleaseFallbackSampler()
{
    if (!m_Device)
        return;
    if (m_FallbackSampler.IsValid())
        m_Device->DestroySampler(m_FallbackSampler);
    m_FallbackSampler = {};
    if (m_PointSampler.IsValid())
        m_Device->DestroySampler(m_PointSampler);
    m_PointSampler = {};
}

bool GIReferencePathTracer::EnsureReadbackRing()
{
    if (m_ReadbackRing.IsInitialized())
        return true;
    if (!m_Device)
        return false;

    const bool hasImage = (m_Config.Mode != GIReferenceMode::AirPoints);
    const uint64_t imageBytes =
        hasImage ? static_cast<uint64_t>(m_Config.Width) * static_cast<uint64_t>(m_Config.Height) *
                       4u * sizeof(float)
                 : 0u;
    const uint64_t airOffset = AlignUp256(imageBytes);
    const uint64_t readbackAirBytes =
        static_cast<uint64_t>(m_Config.AirPoints.size()) * 4u * sizeof(float);
    const uint64_t countersOffset = AlignUp256(airOffset + readbackAirBytes);
    const uint64_t slotBytes =
        countersOffset + AlignUp256(sizeof(GIReferenceDetail::GIReferenceTerrainCountersGpu));

    Rendering::BufferDesc readbackDesc{};
    readbackDesc.size = slotBytes;
    readbackDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::TransferDst);
    readbackDesc.memoryUsage = Rendering::BufferMemoryUsage::Readback;
    readbackDesc.debugName = "GIReference.Readback";
    // Captures run one at a time, so a single host-visible slot suffices and is released
    // immediately after TryConsumeReadback finishes.
    return m_ReadbackRing.Init(m_Device, readbackDesc, /*count=*/1u);
}

void GIReferencePathTracer::CreateSessionResources()
{
    GIReferenceDetail::PackGIReferenceAirPoints(m_Config.AirPoints, m_PackedAirPoints);
    if (m_PackedAirPoints.empty())
        m_PackedAirPoints.resize(sizeof(GIReferenceDetail::GIReferenceAirPointGpu), 0u);
}

void GIReferencePathTracer::ReleaseSessionResources()
{
    m_ReadbackRing.Destroy(m_Device);
    m_PackedAirPoints.clear();
    m_PackedLightsScratch.clear();
    m_BuiltInstanceHash = 0u;
    m_PendingTlasHash = 0u;
    m_BuiltSceneContentHash = 0u;
    m_PendingSceneContentHash = 0u;
    m_HaveContentEpoch = false;
    m_LastContentEpoch = 0u;
    m_LastBlasAddressEpoch = 0u;
    m_HaveSkinPoseHash = false;
    m_LastSkinPoseHash = 0u;
    m_HaveMapAtlasLayoutEpoch = false;
    m_LastMapAtlasLayoutEpoch = 0u;
    m_HaveLightsHash = false;
    m_LastLightsHash = 0u;
    m_HaveMaterialStamp = false;
    m_LastMaterialStamp = {};
    m_HaveSkyStateHash = false;
    m_LastSkyStateHash = 0u;
    m_HaveTraceSceneHash = false;
    m_LastTraceSceneHash = 0u;
    m_TlasContentValid = false;
    m_HaveBuiltSceneContentHash = false;
    m_TlasBuildExecuted.reset();
    m_TlasConfirmTokenPool.Clear();
    m_TlasInstanceRing.Reset();
    m_TlasInstanceScratch.clear();
    m_PendingBlasBuildsScratch.clear();
    if (m_SkinnedGeometry)
    {
        m_SkinnedGeometry->RetireAll();
        m_SkinnedGeometry.reset();
    }
    m_MapAtlas.reset();
    if (m_SceneAS && m_TlasSlot.IsValid())
    {
        m_SceneAS->ReleaseTlasChannel(m_TlasSlot);
        m_TlasSlot = {};
    }
}

bool GIReferencePathTracer::StartSession(const GIReferenceSessionConfig& config)
{
    if (!m_Device || !m_SceneAS || !m_GpuScene || !m_MeshRegistry || !m_Materials)
    {
        Logger::Log::Warning("GIReferencePathTracer: cannot start session without initialized services");
        return false;
    }
    if (!m_Device->GetCapabilities().supportsRayQuery)
    {
        Logger::Log::Warning("GIReferencePathTracer: device does not support ray query");
        return false;
    }

    GIReferenceSessionConfig sanitized = config;
    sanitized.Width = std::clamp(sanitized.Width, 1u, kMaxImageDimension);
    sanitized.Height = std::clamp(sanitized.Height, 1u, kMaxImageDimension);
    sanitized.TargetSamples = std::max(sanitized.TargetSamples, 1u);
    sanitized.SamplesPerFrame = std::clamp(sanitized.SamplesPerFrame, 1u, kMaxSamplesPerDispatch);
    sanitized.MaxBounces = std::clamp(sanitized.MaxBounces, 1u, GIReferenceDetail::kMaxBouncesLimit);
    sanitized.RussianRouletteStartBounce = std::min(sanitized.RussianRouletteStartBounce, sanitized.MaxBounces);
    sanitized.TerrainMaxMarchSteps = std::min(sanitized.TerrainMaxMarchSteps, kMaxTerrainMarchStepsLimit);
    sanitized.SkyIntensityScale = std::max(sanitized.SkyIntensityScale, 0.0f);
    if (sanitized.Mode == GIReferenceMode::AirPoints && sanitized.AirPoints.empty())
    {
        Logger::Log::Warning("GIReferencePathTracer: AirPoints mode requires at least one air point");
        return false;
    }
    if (!EnsureKernelsLoaded() || !EnsureFallbackSampler())
        return false;

    StopSession();
    m_Config = std::move(sanitized);
    m_TlasSlot = m_SceneAS->AcquireTlasChannel("GIReference");
    if (!m_TlasSlot.IsValid())
    {
        Logger::Log::Warning("GIReferencePathTracer: failed to acquire GIReference TLAS channel");
        return false;
    }

    m_MapAtlas = std::make_unique<DDGIMaterialMapAtlas>(m_Device, m_Materials);
    m_SkinnedGeometry = std::make_unique<DDGISkinnedGeometry>(m_Device, m_MeshRegistry, m_SceneAS);
    CreateSessionResources();

    m_Active = true;
    m_LastError.clear();
    m_ReadbackRequested = false;
    m_ReadbackInFlight = false;
    m_SampleCount = 0u;
    return true;
}

void GIReferencePathTracer::StopSession()
{
    ReleaseSessionResources();
    m_Active = false;
    m_LastError.clear();
    m_ReadbackRequested = false;
    m_ReadbackInFlight = false;
    m_SampleCount = 0u;
}

GIReferenceStatus GIReferencePathTracer::GetStatus() const
{
    GIReferenceStatus status{};
    status.Active = m_Active;
    status.Mode = m_Config.Mode;
    status.Width = m_Config.Width;
    status.Height = m_Config.Height;
    status.SampleCount = m_SampleCount;
    status.TargetSamples = m_Config.TargetSamples;
    status.AirPointCount = static_cast<uint32_t>(m_Config.AirPoints.size());
    status.Complete = m_Active && (m_SampleCount >= m_Config.TargetSamples);
    return status;
}

bool GIReferencePathTracer::RequestReadback()
{
    if (!m_Active || !m_LastError.empty())
        return false;
    if (m_ReadbackRequested)
        return EnsureReadbackRing();
    if (m_ReadbackInFlight)
    {
        if (m_ReadbackRing.HasPending())
        {
            if (!m_ReadbackRing.MapNewestReady(m_Device, nullptr))
                return false;
            m_ReadbackRing.Unmap(m_Device);
        }
        m_ReadbackRing.Destroy(m_Device);
        m_ReadbackInFlight = false;
    }
    if (!EnsureReadbackRing())
        return false;
    m_ReadbackRequested = true;
    return true;
}

bool GIReferencePathTracer::TryConsumeReadback(GIReferenceReadbackResult& outResult)
{
    if (!m_Device || !m_ReadbackRing.IsInitialized())
        return false;

    ReadbackPayload payload{};
    const void* mapped = m_ReadbackRing.MapNewestReady(m_Device, &payload);
    if (!mapped)
        return false;

    const auto* bytes = static_cast<const uint8_t*>(mapped);
    outResult = {};
    outResult.Mode = payload.Mode;
    outResult.Width = payload.Width;
    outResult.Height = payload.Height;
    outResult.SampleCount = payload.SampleCount;

    if (payload.HasImage)
    {
        const size_t pixelCount = static_cast<size_t>(payload.Width) * static_cast<size_t>(payload.Height);
        outResult.Pixels.resize(pixelCount);
        outResult.PrimaryHitDistance.resize(pixelCount);
        const auto* floats = reinterpret_cast<const float*>(bytes);
        for (size_t i = 0u; i < pixelCount; ++i)
        {
            const float hitDistanceMeters = floats[i * 4u + 3u];
            outResult.Pixels[i] = ColorLinear(floats[i * 4u + 0u], floats[i * 4u + 1u],
                                              floats[i * 4u + 2u], hitDistanceMeters);
            outResult.PrimaryHitDistance[i] = hitDistanceMeters;
        }
    }
    if (payload.AirPointCount > 0u)
    {
        outResult.AirPointIrradiance.resize(payload.AirPointCount);
        const auto* floats = reinterpret_cast<const float*>(bytes + payload.AirPointByteOffset);
        for (uint32_t i = 0u; i < payload.AirPointCount; ++i)
        {
            outResult.AirPointIrradiance[i] = ColorLinear(floats[i * 4u + 0u], floats[i * 4u + 1u],
                                                          floats[i * 4u + 2u], floats[i * 4u + 3u]);
        }
    }

    GIReferenceDetail::GIReferenceTerrainCountersGpu counters{};
    std::memcpy(&counters, bytes + payload.CountersByteOffset, sizeof(counters));
    outResult.TerrainStepCapTerminations = counters.StepCapTerminations;
    outResult.TerrainBackFacingTerminations = counters.BackFacingTerminations;
    if (outResult.TerrainStepCapTerminations > 0u || outResult.TerrainBackFacingTerminations > 0u)
    {
        Logger::Log::Warning(
            "GIReferencePathTracer: unresolved terrain events darkened the capture "
            "(stepCapTerminations={}, backFacingTerminations={}). "
            "Increase TerrainMaxMarchSteps or inspect terrain normals and camera/ray placement.",
            outResult.TerrainStepCapTerminations, outResult.TerrainBackFacingTerminations);
    }

    m_ReadbackRing.Unmap(m_Device);
    m_ReadbackRing.Destroy(m_Device);
    m_ReadbackInFlight = false;
    outResult.MeanLuminance = payload.HasImage
                                  ? ComputeMeanLuminance(outResult.Pixels)
                                  : ComputeMeanLuminance(outResult.AirPointIrradiance);
    return true;
}

void GIReferencePathTracer::DeclareMapAtlasBlits(Rendering::RenderGraph::RGFrame& frame)
{
    if (!m_MapAtlas)
        return;
    m_MapAtlas->DeclareAtlasPasses(frame, "GIReference.MaterialMapAtlas");
}

bool GIReferencePathTracer::TickTlas(Rendering::RenderGraph::RGFrame& frame, RenderServices& services,
                                     bool anyBlasBecameReady, bool& outHasPendingBlasBuilds,
                                     bool& outSceneChanged)
{
    namespace RG = Rendering::RenderGraph;
    outHasPendingBlasBuilds = false;
    outSceneChanged = false;

    Rendering::IAccelerationStructureBackend* backend = m_SceneAS ? m_SceneAS->GetBackend() : nullptr;
    if (!backend || !m_TlasSlot.IsValid() || !m_GpuScene)
        return false;

    if (m_TlasBuildExecuted)
    {
        if (m_TlasBuildExecuted->load(std::memory_order_acquire))
        {
            m_TlasContentValid = true;
            m_BuiltInstanceHash = m_PendingTlasHash;
            m_BuiltSceneContentHash = m_PendingSceneContentHash;
            m_HaveBuiltSceneContentHash = true;
        }
        m_TlasBuildExecuted.reset();
    }

    const std::vector<Rendering::GPUInstance>& instances = m_GpuScene->GetInstances();
    const SkinPaletteAtlas& palette = services.GetSkinPaletteAtlas();
    DDGISkinnedGeometry::TickResult skinned;
    if (m_SkinnedGeometry)
    {
        // The skinned BLASes pose every skinned row of the scene, also a row that no view draws.
        services.RequireEveryPose(frame);
        skinned = m_SkinnedGeometry->Tick(frame, instances, palette.GetBuffer(), palette.GetBufferBytes(),
                                          /*hardwareLane=*/true);
    }
    const bool skinnedActive = !skinned.Builds.empty() || !skinned.TlasRows.empty();
    m_TickSkinnedRowMapBuffer = skinned.RowMapBuffer;
    m_TickSkinnedRowMapOffset = skinned.RowMapOffset;
    m_TickSkinnedRowMapBytes = skinned.RowMapBytes;
    m_TickSkinnedGeomRowsBuffer = skinned.GeomRowsBuffer;
    m_TickSkinnedGeomRowsOffset = skinned.GeomRowsOffset;
    m_TickSkinnedGeomRowsBytes = skinned.GeomRowsBytes;

    std::shared_ptr<SceneAccelerationStructureService::BuildConfirmToken> blasConfirmToken;
    m_SceneAS->CollectPendingBuilds(m_PendingBlasBuildsScratch, blasConfirmToken);
    outHasPendingBlasBuilds = !m_PendingBlasBuildsScratch.empty();

    const uint64_t contentEpoch = m_GpuScene->GetContentEpoch();
    const bool epochChanged = !m_HaveContentEpoch || contentEpoch != m_LastContentEpoch;
    const uint64_t blasAddressEpoch = m_SceneAS->GetBlasAddressEpoch();
    const bool blasAddressChanged = blasAddressEpoch != m_LastBlasAddressEpoch;
    const bool needRefresh = epochChanged || anyBlasBecameReady || blasAddressChanged ||
                             !m_TlasContentValid || skinnedActive;

    bool doTlasBuild = false;
    RG::RGBuffer tlasInstRG{};
    uint32_t instanceCount = 0u;
    if (needRefresh)
    {
        BuildDDGITlasInstanceRows(instances, *m_SceneAS, skinned.TlasRows, m_TlasInstanceScratch);

        instanceCount = static_cast<uint32_t>(m_TlasInstanceScratch.size());
        uint64_t refreshHash = Hashing::Fnv1a64(&instanceCount, sizeof(instanceCount));
        if (!m_TlasInstanceScratch.empty())
        {
            refreshHash = Hashing::Fnv1a64(m_TlasInstanceScratch.data(),
                                           m_TlasInstanceScratch.size() * sizeof(Rendering::TlasInstanceData),
                                           refreshHash);
        }
        const uint64_t meshContentRevision =
            m_MeshRegistry ? m_MeshRegistry->GetContentRevision() : 0ull;
        uint64_t sceneContentHash =
            Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, instanceCount);
        sceneContentHash = Hashing::Fnv1a64Value(sceneContentHash, meshContentRevision);
        for (const Rendering::TlasInstanceData& row : m_TlasInstanceScratch)
        {
            sceneContentHash =
                Hashing::Fnv1a64(row.Transform, sizeof(row.Transform), sceneContentHash);
            sceneContentHash = Hashing::Fnv1a64Value(sceneContentHash, row.CustomIndexAndMask);
            sceneContentHash = Hashing::Fnv1a64Value(sceneContentHash, row.SbtOffsetAndFlags);
            const uint32_t instanceIndex = row.CustomIndexAndMask & 0x00FFFFFFu;
            if (instanceIndex < instances.size())
            {
                const Rendering::GPUInstance& inst = instances[instanceIndex];
                sceneContentHash = Hashing::Fnv1a64Value(sceneContentHash, inst.meshIndex);
                sceneContentHash = Hashing::Fnv1a64Value(sceneContentHash, inst.materialIndex);
                sceneContentHash = Hashing::Fnv1a64Value(
                    sceneContentHash, inst.flags & Rendering::kInstanceFlagDoubleSided);
            }
        }
        bool skinPoseChanged = false;
        if (!skinned.TlasRows.empty())
        {
            const uint64_t skinPoseHash = ComputeSkinPoseHash(m_Device, palette, instances, skinned.TlasRows);
            skinPoseChanged = m_HaveSkinPoseHash && (skinPoseHash != m_LastSkinPoseHash);
            m_LastSkinPoseHash = skinPoseHash;
            m_HaveSkinPoseHash = true;
        }
        else if (m_HaveSkinPoseHash)
        {
            skinPoseChanged = true;
            m_HaveSkinPoseHash = false;
            m_LastSkinPoseHash = 0u;
        }

        doTlasBuild = !m_TlasContentValid || refreshHash != m_BuiltInstanceHash || !skinned.Builds.empty();
        // Compaction-only BLAS address swaps keep sceneContentHash identical so the TLAS
        // refreshes without restarting accumulated samples.
        outSceneChanged =
            m_HaveBuiltSceneContentHash && (sceneContentHash != m_BuiltSceneContentHash || skinPoseChanged);
        // A content change that needs no TLAS build is current once seen; latch it here, not on a build.
        if (!doTlasBuild)
            m_BuiltSceneContentHash = sceneContentHash;

        if (doTlasBuild)
        {
            tlasInstRG = m_TlasInstanceRing.Stage(frame, m_TlasInstanceScratch);
            if (!tlasInstRG.IsValid() || !backend->PrepareTlas(m_TlasSlot, instanceCount))
                return false;
            m_PendingTlasHash = refreshHash;
            m_PendingSceneContentHash = sceneContentHash;
            m_TlasContentValid = false;
            m_TlasBuildExecuted = m_TlasConfirmTokenPool.Acquire();
        }
    }
    m_HaveContentEpoch = true;
    m_LastContentEpoch = contentEpoch;
    m_LastBlasAddressEpoch = blasAddressEpoch;

    if (doTlasBuild || !m_PendingBlasBuildsScratch.empty() || !skinned.Builds.empty())
    {
        const bool recordTlas = doTlasBuild;
        auto tlasExecuted = m_TlasBuildExecuted;
        static_assert(std::is_trivially_copyable_v<SceneAccelerationStructureService::PendingBlasBuild>,
                      "Keep PendingBlasBuild trivially copyable for std::copy into the RGFrame arena");
        std::span<const SceneAccelerationStructureService::PendingBlasBuild> blasBuilds;
        if (!m_PendingBlasBuildsScratch.empty())
        {
            const std::span<SceneAccelerationStructureService::PendingBlasBuild> arenaBuilds =
                frame.AllocateArrayForOverwrite<SceneAccelerationStructureService::PendingBlasBuild>(
                    m_PendingBlasBuildsScratch.size());
            std::copy(m_PendingBlasBuildsScratch.begin(), m_PendingBlasBuildsScratch.end(),
                      arenaBuilds.begin());
            blasBuilds = arenaBuilds;
        }
        const std::span<const DDGISkinnedGeometry::PendingSkinnedBuild> skinnedBuilds = skinned.Builds;
        auto skinnedConfirm = skinned.ConfirmToken;
        const Rendering::TlasSlotHandle tlasSlot = m_TlasSlot;
        const RG::RGAccelerationStructure tlasRG =
            recordTlas ? frame.ImportAccelerationStructure("GIReference.TLAS", tlasSlot)
                       : RG::RGAccelerationStructure{};
        frame.AddPass(
            "GIReference.ASBuild", Rendering::PassPhase::kEarlySetup,
            [skinnedBuilds, tlasRG, tlasInstRG](RG::RGPassBuilder& builder)
            {
                builder.PreventCulling();
                if (tlasRG.IsValid())
                    builder.Write(tlasRG);
                if (tlasInstRG.IsValid())
                    builder.Read(tlasInstRG, RG::RGBufferRead::Storage);
                for (const DDGISkinnedGeometry::PendingSkinnedBuild& build : skinnedBuilds)
                {
                    if (build.SkinnedRG.IsValid())
                        builder.Read(build.SkinnedRG, RG::RGBufferRead::Storage);
                }
            },
            [backend, blasBuilds, skinnedBuilds, skinnedConfirm, blasConfirmToken, tlasSlot,
             tlasInstRG, instanceCount, recordTlas, tlasExecuted](RG::RGContext& ctx)
            {
                if (!ctx.Cmd)
                    return;
                backend->RecordPreBuildBarrier(*ctx.Cmd);
                for (const SceneAccelerationStructureService::PendingBlasBuild& build : blasBuilds)
                    backend->RecordBlasBuild(*ctx.Cmd, build.Handle, build.Geometry);
                for (const DDGISkinnedGeometry::PendingSkinnedBuild& build : skinnedBuilds)
                    backend->RecordBlasBuild(*ctx.Cmd, build.Handle, build.Geometry);
                bool builtTlas = !recordTlas;
                if (recordTlas && tlasInstRG.IsValid())
                {
                    const Rendering::BufferHandle instBuf = ctx.GetBuffer(tlasInstRG);
                    if (instBuf.IsValid())
                    {
                        backend->RecordTlasBuild(*ctx.Cmd, tlasSlot, instBuf, 0u, instanceCount);
                        builtTlas = true;
                    }
                }
                if (blasConfirmToken)
                    blasConfirmToken->MarkExecuted();
                if (skinnedConfirm)
                    skinnedConfirm->store(true, std::memory_order_release);
                if (tlasExecuted && builtTlas)
                    tlasExecuted->store(true, std::memory_order_release);
            });
    }

    return m_TlasContentValid || static_cast<bool>(m_TlasBuildExecuted);
}

struct GIReferencePathTracer::TracePassInputs
{
    uint32_t LightCount = 0u;
    uint32_t SamplesThisTick = 1u;
    float EffectiveSkyScale = 0.0f;
    Rendering::BufferHandle InstanceBuffer{};
    uint64_t InstanceBytes = 0u;
    Rendering::RenderGraph::RGBuffer InstancesRG{};
    Rendering::BufferHandle MaterialBuffer{};
    uint64_t MaterialOffset = 0u;
    uint64_t MaterialBytes = 0u;
    Rendering::BufferHandle LightBuffer{};
    uint64_t LightOffset = 0u;
    uint64_t LightBytes = 0u;
    Rendering::BufferHandle MeshGeomBuffer{};
    uint64_t MeshGeomOffset = 0u;
    uint64_t MeshGeomBytes = 0u;
    Rendering::TextureHandle SkyCube{};
    Rendering::SamplerHandle SkySampler{};
    Rendering::RenderGraph::RGTexture SkyRG{};
    Rendering::TextureHandle MapAtlas{};
    Rendering::SamplerHandle MapSampler{};
    Rendering::BufferHandle MapTable{};
    uint64_t MapTableBytes = 0u;
    Rendering::RenderGraph::RGTexture MapAtlasRG{};
    Rendering::RenderGraph::RGBuffer MapTableRG{};
    Rendering::BufferHandle SkinnedRowMap{};
    uint64_t SkinnedRowMapOffset = 0u;
    uint64_t SkinnedRowMapBytes = 0u;
    Rendering::BufferHandle SkinnedGeomRows{};
    uint64_t SkinnedGeomRowsOffset = 0u;
    uint64_t SkinnedGeomRowsBytes = 0u;
    Rendering::BufferHandle AirInputBuffer{};
    uint64_t AirInputOffset = 0u;
    uint64_t AirInputBytes = 0u;
    uint64_t AirAccumBytes = 0u;
    Rendering::RenderGraph::RGAccelerationStructure TlasRG{};
    Rendering::RenderGraph::RGTexture AccumRG{};
    Rendering::RenderGraph::RGBuffer AirAccumRG{};
    CBTTerrain::GITerrainClipmapGPUParams TerrainClipmapParams{};
    Rendering::RenderGraph::RGTexture ClipmapBaseRG{};
    Rendering::RenderGraph::RGTexture ClipmapMinMaxRG{};
    Rendering::SamplerHandle ClipmapPointSampler{};
    Rendering::RenderGraph::RGBuffer WaterPlanesRG{};
    uint64_t WaterPlanesBytes = 0u;
    Rendering::RenderGraph::RGBuffer TerrainCountersRG{};
    uint64_t TerrainCountersBytes = 0u;
    bool WaterEnabled = false;
};

bool GIReferencePathTracer::ScheduleTracePass(Rendering::RenderGraph::RGFrame& frame,
                                              const TracePassInputs& inputs,
                                              GIReferenceMode passMode, const char* passName)
{
    namespace RG = Rendering::RenderGraph;
    auto paramsUpload = frame.AllocUpload<GIReferenceDetail::GIReferenceParamsUboGpu>();
    if (!paramsUpload.Valid())
        return false;
    *paramsUpload.Ptr = GIReferenceDetail::BuildGIReferenceParamsUbo(
        m_Config.Camera, passMode, m_Config.Width, m_Config.Height, inputs.LightCount,
        m_SampleCount, inputs.SamplesThisTick, m_Config.MaxBounces, m_Config.RussianRouletteStartBounce,
        static_cast<uint32_t>(m_Config.AirPoints.size()), m_Config.SeedSalt,
        inputs.EffectiveSkyScale, &inputs.TerrainClipmapParams, inputs.WaterEnabled);

    GIReferenceDetail::GIReferenceDispatchBindArgs bindArgs{};
    bindArgs.ParamsBuffer = paramsUpload.Buffer;
    bindArgs.ParamsOffset = paramsUpload.Offset;
    bindArgs.TlasSlot = m_TlasSlot;
    bindArgs.InstanceBuffer = inputs.InstanceBuffer;
    bindArgs.InstanceBytes = inputs.InstanceBytes;
    bindArgs.MaterialBuffer = inputs.MaterialBuffer;
    bindArgs.MaterialOffset = inputs.MaterialOffset;
    bindArgs.MaterialBytes = inputs.MaterialBytes;
    bindArgs.LightBuffer = inputs.LightBuffer;
    bindArgs.LightOffset = inputs.LightOffset;
    bindArgs.LightBytes = inputs.LightBytes;
    bindArgs.MeshGeomBuffer = inputs.MeshGeomBuffer;
    bindArgs.MeshGeomOffset = inputs.MeshGeomOffset;
    bindArgs.MeshGeomBytes = inputs.MeshGeomBytes;
    bindArgs.SkyCube = inputs.SkyCube;
    bindArgs.SkySampler = inputs.SkySampler;
    bindArgs.MapAtlas = inputs.MapAtlas;
    bindArgs.MapSampler = inputs.MapSampler;
    bindArgs.MapTableBuffer = inputs.MapTable;
    bindArgs.MapTableBytes = inputs.MapTableBytes;
    bindArgs.SkinnedRowMapBuffer = inputs.SkinnedRowMap;
    bindArgs.SkinnedRowMapOffset = inputs.SkinnedRowMapOffset;
    bindArgs.SkinnedRowMapBytes = inputs.SkinnedRowMapBytes;
    bindArgs.SkinnedGeomRowsBuffer = inputs.SkinnedGeomRows;
    bindArgs.SkinnedGeomRowsOffset = inputs.SkinnedGeomRowsOffset;
    bindArgs.SkinnedGeomRowsBytes = inputs.SkinnedGeomRowsBytes;
    bindArgs.AirPointInputBuffer = inputs.AirInputBuffer;
    bindArgs.AirPointInputOffset = inputs.AirInputOffset;
    bindArgs.AirPointInputBytes = inputs.AirInputBytes;
    bindArgs.AirPointAccumBytes = inputs.AirAccumBytes;
    bindArgs.ClipmapPointSampler = inputs.ClipmapPointSampler;
    bindArgs.WaterPlanesBytes = inputs.WaterPlanesBytes;
    bindArgs.TerrainCountersBytes = inputs.TerrainCountersBytes;
    bindArgs.Mode = passMode;
    bindArgs.Width = m_Config.Width;
    bindArgs.Height = m_Config.Height;
    bindArgs.AirPointCount = static_cast<uint32_t>(m_Config.AirPoints.size());

    const TracePassDeclareState declareState{
        inputs.TlasRG, inputs.InstancesRG, inputs.MapAtlasRG, inputs.MapTableRG, inputs.SkyRG,
        inputs.ClipmapBaseRG, inputs.ClipmapMinMaxRG, inputs.WaterPlanesRG,
        inputs.TerrainCountersRG, inputs.AccumRG, inputs.AirAccumRG, passMode};
    const TracePassExecState execState{
        bindArgs, inputs.AccumRG, inputs.AirAccumRG, inputs.ClipmapBaseRG, inputs.ClipmapMinMaxRG,
        inputs.WaterPlanesRG, inputs.TerrainCountersRG, m_PathTraceKernel.PipelineId,
        m_PathTraceKernel.Set0Layout, m_PathTraceKernel.Meta.get(), passName};

    frame.AddComputePass(
        passName, Rendering::PassPhase::kDefault,
        [declareState](RG::RGPassBuilder& b) { DeclareTracePassResources(b, declareState); },
        [execState](RG::RGContext& ctx) { ExecuteTracePass(ctx, execState); });
    return true;
}

void GIReferencePathTracer::TickAccumulate(Rendering::RenderGraph::RGFrame& frame,
                                           RenderServices& services,
                                           bool anyBlasBecameReady)
{
    namespace RG = Rendering::RenderGraph;
    if (!m_Active || !m_Device || !m_SceneAS || !m_GpuScene)
        return;
    if (!EnsureKernelsLoaded() || !EnsureFallbackSampler())
        return;

    DeclareMapAtlasBlits(frame);

    bool mapAtlasChanged = false;
    if (m_MapAtlas)
    {
        const uint64_t mapEpoch = m_MapAtlas->GetLayoutEpoch();
        mapAtlasChanged = m_HaveMapAtlasLayoutEpoch && (mapEpoch != m_LastMapAtlasLayoutEpoch);
        m_LastMapAtlasLayoutEpoch = mapEpoch;
        m_HaveMapAtlasLayoutEpoch = true;
    }

    bool hasPendingBlasBuilds = false;
    bool sceneChanged = false;
    const bool tlasReady =
        TickTlas(frame, services, anyBlasBecameReady, hasPendingBlasBuilds, sceneChanged);
    if (!tlasReady)
        return;
    // Wait until initial BLAS builds are confirmed ready before recording sample 0.
    if (hasPendingBlasBuilds && m_SampleCount == 0u)
        return;

    // Hash lights, material parameters, and sky state before the TargetSamples check so a
    // scene edit restarts accumulation even after a session has reached completion.
    const std::span<const ExtractedLight> worldLights = services.GetWorldLights(m_Config.WorldId);
    uint32_t lightCount = 0u;
    PackDDGIAnalyticLights(worldLights, m_PackedLightsScratch, lightCount);
    const uint64_t lightsHash =
        Hashing::Fnv1a64(m_PackedLightsScratch.data(), m_PackedLightsScratch.size());
    const bool lightsChanged = m_HaveLightsHash && (lightsHash != m_LastLightsHash);
    m_LastLightsHash = lightsHash;
    m_HaveLightsHash = true;

    const MaterialRegistryStamp materialStamp = services.Materials().GetRegistryStamp();
    const bool materialsChanged = m_HaveMaterialStamp && !(materialStamp == m_LastMaterialStamp);
    m_LastMaterialStamp = materialStamp;
    m_HaveMaterialStamp = true;

    auto* ibl = services.GetFeature<ImageBasedLightingFeature>();
    const bool hasSkyCube = ibl && ibl->GetPrefilterCube().IsValid();
    const Rendering::TextureHandle skyCube =
        hasSkyCube ? ibl->GetPrefilterCube() : services.Textures().GetDefaultBlackCubeTexture();
    const float iblIntensity = ibl ? std::max(ibl->GetIblIntensity(), 0.0f) : 1.0f;
    const float effectiveSkyScale = hasSkyCube ? (m_Config.SkyIntensityScale * iblIntensity) : 0.0f;
    uint64_t skyStateHash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, skyCube.id);
    skyStateHash = Hashing::Fnv1a64Value(skyStateHash, ibl ? ibl->GetBakeCount() : 0ull);
    skyStateHash = Hashing::Fnv1a64Value(skyStateHash, ibl ? ibl->GetLastBakedDigest() : 0ull);
    uint32_t skyScaleBits = 0u;
    std::memcpy(&skyScaleBits, &effectiveSkyScale, sizeof(skyScaleBits));
    skyStateHash = Hashing::Fnv1a64Value(skyStateHash, skyScaleBits);
    const bool skyChanged = m_HaveSkyStateHash && (skyStateHash != m_LastSkyStateHash);
    m_LastSkyStateHash = skyStateHash;
    m_HaveSkyStateHash = true;

    // Consumer-pull Class 0 gate: request GITraceSceneFeature only while traceable terrain or water exist.
    CBTTerrainECS::GITraceSceneFrame traceScene{};
    const bool hasSceneTerrainOrWater =
        CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(services);
    if (hasSceneTerrainOrWater)
    {
        std::string distanceError;
        if (!ValidateOutdoorOriginDistance(services, m_Config, distanceError))
        {
            if (m_LastError != distanceError)
                Logger::Log::Error("GIReferencePathTracer: {}", distanceError);
            m_LastError = std::move(distanceError);
            m_ReadbackRequested = false;
            m_SampleCount = 0u;
            return;
        }
        m_LastError.clear();

        auto& giTraceScene = services.EnsureFeature<CBTTerrainECS::GITraceSceneFeature>();
        CBTTerrainECS::GITraceSceneRequest req{};
        // AnchorSector {0, 0, 0} matches the tracer's current world-space TLAS, camera, and light frame.
        req.AnchorSector = Mathematics::Vector3Int{0, 0, 0};
        req.ClipmapCenterWS = ResolveTraceSceneCenterWS(m_Config);
        traceScene = giTraceScene.DeclareForConsumer(services, frame, req);
    }
    else
    {
        m_LastError.clear();
    }

    const uint64_t traceSceneHash = HashTraceSceneState(traceScene);
    const bool traceSceneChanged = m_HaveTraceSceneHash && (traceSceneHash != m_LastTraceSceneHash);
    m_LastTraceSceneHash = traceSceneHash;
    m_HaveTraceSceneHash = true;

    if (sceneChanged || mapAtlasChanged || lightsChanged || materialsChanged || skyChanged ||
        traceSceneChanged)
    {
        m_SampleCount = 0u;
    }

    const uint32_t textureWidth =
        (m_Config.Mode == GIReferenceMode::AirPoints) ? 1u : m_Config.Width;
    const uint32_t textureHeight =
        (m_Config.Mode == GIReferenceMode::AirPoints) ? 1u : m_Config.Height;
    Rendering::TextureDesc accumDesc{};
    accumDesc.width = textureWidth;
    accumDesc.height = textureHeight;
    accumDesc.depth = 1u;
    accumDesc.mipLevels = 1u;
    accumDesc.arrayLayers = 1u;
    accumDesc.sampleCount = 1u;
    accumDesc.format = static_cast<uint32_t>(Rendering::TextureFormat::R32G32B32A32_FLOAT);
    accumDesc.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                            Rendering::TextureUsage::ShaderResource |
                                            Rendering::TextureUsage::TransferSrc);
    accumDesc.debugName = "GIReference.AccumTarget";
    bool accumFresh = false;
    const RG::RGTexture accumRG =
        frame.ImportPersistentTexture("GIReference.AccumTarget", accumDesc, &accumFresh);

    const uint32_t airSlotCount = std::max<uint32_t>(static_cast<uint32_t>(m_Config.AirPoints.size()), 1u);
    const uint64_t airAccumBytes = static_cast<uint64_t>(airSlotCount) * 4u * sizeof(float);
    Rendering::BufferDesc airAccumDesc{};
    airAccumDesc.size = airAccumBytes;
    airAccumDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage |
                                               Rendering::BufferUsage::TransferSrc |
                                               Rendering::BufferUsage::TransferDst);
    airAccumDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    airAccumDesc.debugName = "GIReference.AirPointAccum";
    bool airFresh = false;
    const RG::RGBuffer airAccumRG =
        frame.ImportPersistentBuffer("GIReference.AirPointAccum", airAccumDesc, &airFresh);
    if (airFresh)
        frame.AddBufferZeroInit(airAccumRG, "GIReference.AirPointAccum.ZeroInit");
    if ((accumFresh && m_Config.Mode != GIReferenceMode::AirPoints) ||
        (airFresh && !m_Config.AirPoints.empty()))
    {
        m_SampleCount = 0u;
    }

    Rendering::BufferDesc countersDesc{};
    countersDesc.size = sizeof(GIReferenceDetail::GIReferenceTerrainCountersGpu);
    countersDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage |
                                               Rendering::BufferUsage::TransferSrc |
                                               Rendering::BufferUsage::TransferDst);
    countersDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    countersDesc.debugName = "GIReference.TerrainCounters";
    bool terrainCountersFresh = false;
    const RG::RGBuffer terrainCountersRG =
        frame.ImportPersistentBuffer("GIReference.TerrainCounters", countersDesc, &terrainCountersFresh);
    if (!terrainCountersRG.IsValid())
        return;
    if (terrainCountersFresh || m_SampleCount == 0u)
        frame.AddBufferZeroInit(terrainCountersRG, "GIReference.TerrainCounters.ZeroInit");

    if (m_SampleCount < m_Config.TargetSamples)
    {
        const uint32_t remaining = m_Config.TargetSamples - m_SampleCount;
        const uint32_t samplesThisTick = std::min(m_Config.SamplesPerFrame, remaining);

        auto lightUpload = frame.AllocUpload(m_PackedLightsScratch.size(), 256u);
        if (!lightUpload.Valid())
            return;
        std::memcpy(lightUpload.Ptr, m_PackedLightsScratch.data(), m_PackedLightsScratch.size());

        const size_t airInBytes =
            std::max(m_PackedAirPoints.size(), sizeof(GIReferenceDetail::GIReferenceAirPointGpu));
        auto airInUpload = frame.AllocUpload(airInBytes, 256u);
        if (!airInUpload.Valid())
            return;
        if (!m_PackedAirPoints.empty())
            std::memcpy(airInUpload.Ptr, m_PackedAirPoints.data(), m_PackedAirPoints.size());
        else
            std::memset(airInUpload.Ptr, 0, airInBytes);

        const auto materialParams = services.Materials().PackedMaterialParams();
        if (!materialParams.Buffer.IsValid() || materialParams.Size == 0u)
            return;
        const std::vector<Rendering::GPUInstance>& instances = m_GpuScene->GetInstances();
        const Rendering::BufferHandle instanceBuffer = m_GpuScene->GetInstanceBuffer();
        const uint64_t instanceBytes =
            std::max<uint64_t>(instances.size(), 1u) * sizeof(Rendering::GPUInstance);
        const RG::RGBuffer instancesRG = m_GpuScene->ImportFrameResources(frame).Instances;

        Rendering::BufferHandle meshGeomBuffer = m_SceneAS->PublishMeshGeometry();
        uint64_t meshGeomOffset = 0u;
        uint64_t meshGeomBytes = m_SceneAS->GetMeshGeometryCapacityBytes();
        if (!meshGeomBuffer.IsValid() || meshGeomBytes == 0u)
        {
            auto dummyMesh = frame.AllocUpload(kMeshGeometryRowBytes, 256u);
            if (!dummyMesh.Valid())
                return;
            std::memset(dummyMesh.Ptr, 0, static_cast<size_t>(kMeshGeometryRowBytes));
            meshGeomBuffer = dummyMesh.Buffer;
            meshGeomOffset = dummyMesh.Offset;
            meshGeomBytes = kMeshGeometryRowBytes;
        }

        Rendering::BufferHandle skinnedRowMap = m_TickSkinnedRowMapBuffer;
        uint64_t skinnedRowMapOffset = m_TickSkinnedRowMapOffset;
        uint64_t skinnedRowMapBytes = m_TickSkinnedRowMapBytes;
        Rendering::BufferHandle skinnedGeomRows = m_TickSkinnedGeomRowsBuffer;
        uint64_t skinnedGeomRowsOffset = m_TickSkinnedGeomRowsOffset;
        uint64_t skinnedGeomRowsBytes = m_TickSkinnedGeomRowsBytes;
        if (!skinnedRowMap.IsValid() || !skinnedGeomRows.IsValid())
        {
            auto dummyMap = frame.AllocUpload(sizeof(uint32_t), 256u);
            auto dummyRow = frame.AllocUpload(kMeshGeometryRowBytes, 256u);
            if (!dummyMap.Valid() || !dummyRow.Valid())
                return;
            *static_cast<uint32_t*>(dummyMap.Ptr) = 0xFFFFFFFFu;
            std::memset(dummyRow.Ptr, 0, static_cast<size_t>(kMeshGeometryRowBytes));
            skinnedRowMap = dummyMap.Buffer;
            skinnedRowMapOffset = dummyMap.Offset;
            skinnedRowMapBytes = sizeof(uint32_t);
            skinnedGeomRows = dummyRow.Buffer;
            skinnedGeomRowsOffset = dummyRow.Offset;
            skinnedGeomRowsBytes = kMeshGeometryRowBytes;
        }

        const Rendering::SamplerHandle skySampler =
            (ibl && ibl->GetCubeSampler().IsValid()) ? ibl->GetCubeSampler() : m_FallbackSampler;
        const RG::RGTexture skyRG =
            hasSkyCube ? frame.ImportExternalTexture("IBL_Prefilter", skyCube,
                                                     Rendering::ResourceState::ShaderResource,
                                                     Rendering::TextureFormat::R16G16B16A16_FLOAT,
                                                     ibl->GetPrefilterMipCount(),
                                                     ImageBasedLightingFeature::kNumCaptureFaces)
                       : RG::RGTexture{};

        const Rendering::TextureHandle mapAtlas =
            m_MapAtlas ? m_MapAtlas->GetTexture() : Rendering::TextureHandle{};
        const Rendering::SamplerHandle mapSampler =
            m_MapAtlas ? m_MapAtlas->GetSampler() : m_FallbackSampler;
        const Rendering::BufferHandle mapTable =
            m_MapAtlas ? m_MapAtlas->GetTableBuffer() : Rendering::BufferHandle{};
        const uint64_t mapTableBytes = m_MapAtlas ? m_MapAtlas->GetTableBytes() : 0u;
        const RG::RGTexture mapAtlasRG =
            (mapAtlas.IsValid() && m_MapAtlas)
                ? frame.ImportExternalTexture("GIReference.MaterialMapAtlas", mapAtlas,
                                              Rendering::ResourceState::ShaderResource,
                                              Rendering::TextureFormat::RGBA8_UNORM,
                                              DDGIMaterialMapAtlas::kMipCount,
                                              m_MapAtlas->GetTextureLayerCount())
                : RG::RGTexture{};
        const RG::RGBuffer mapTableRG =
            (mapTable.IsValid() && mapTableBytes > 0u)
                ? frame.ImportExternalBuffer("GIReference.MaterialMapTable", mapTable, mapTableBytes)
                : RG::RGBuffer{};

        const bool hasTerrain = traceScene.HasTerrainClipmap();
        const bool hasWater = traceScene.HasWaterPlanes();
        RG::RGTexture clipmapBaseRG = traceScene.TerrainBase;
        RG::RGTexture clipmapMinMaxRG = traceScene.TerrainMinMax;
        Rendering::SamplerHandle clipmapPointSampler =
            (hasTerrain && traceScene.ClipmapPointSampler.IsValid()) ? traceScene.ClipmapPointSampler
                                                                     : m_PointSampler;
        if (!hasTerrain)
        {
            const uint32_t zeroBase[2] = {0u, 0u};
            const Mathematics::Vector2 emptyMinMax(CBTTerrain::kGITerrainClipmapInvalidMinH,
                                                   CBTTerrain::kGITerrainClipmapInvalidMaxH);
            clipmapBaseRG = ImportDummyClipmapTexture(
                frame, "GIReference.DummyClipmapBase", "GIReference.DummyClipmapBase.Init",
                Rendering::TextureFormat::R32G32_UINT, zeroBase, sizeof(zeroBase));
            clipmapMinMaxRG = ImportDummyClipmapTexture(
                frame, "GIReference.DummyClipmapMinMax", "GIReference.DummyClipmapMinMax.Init",
                Rendering::TextureFormat::R32G32_FLOAT, &emptyMinMax, sizeof(emptyMinMax));
        }
        RG::RGBuffer waterPlanesRG = hasWater ? traceScene.WaterPlanes : ImportDummyWaterBuffer(frame);
        if (!clipmapBaseRG.IsValid() || !clipmapMinMaxRG.IsValid() || !waterPlanesRG.IsValid())
            return;

        TracePassInputs inputs{};
        inputs.LightCount = lightCount;
        inputs.SamplesThisTick = samplesThisTick;
        inputs.EffectiveSkyScale = effectiveSkyScale;
        inputs.InstanceBuffer = instanceBuffer;
        inputs.InstanceBytes = instanceBytes;
        inputs.InstancesRG = instancesRG;
        inputs.MaterialBuffer = materialParams.Buffer;
        inputs.MaterialOffset = materialParams.Offset;
        inputs.MaterialBytes = materialParams.Size;
        inputs.LightBuffer = lightUpload.Buffer;
        inputs.LightOffset = lightUpload.Offset;
        inputs.LightBytes = m_PackedLightsScratch.size();
        inputs.MeshGeomBuffer = meshGeomBuffer;
        inputs.MeshGeomOffset = meshGeomOffset;
        inputs.MeshGeomBytes = meshGeomBytes;
        inputs.SkyCube = skyCube;
        inputs.SkySampler = skySampler;
        inputs.SkyRG = skyRG;
        inputs.MapAtlas = mapAtlas;
        inputs.MapSampler = mapSampler;
        inputs.MapTable = mapTable;
        inputs.MapTableBytes = mapTableBytes;
        inputs.MapAtlasRG = mapAtlasRG;
        inputs.MapTableRG = mapTableRG;
        inputs.SkinnedRowMap = skinnedRowMap;
        inputs.SkinnedRowMapOffset = skinnedRowMapOffset;
        inputs.SkinnedRowMapBytes = skinnedRowMapBytes;
        inputs.SkinnedGeomRows = skinnedGeomRows;
        inputs.SkinnedGeomRowsOffset = skinnedGeomRowsOffset;
        inputs.SkinnedGeomRowsBytes = skinnedGeomRowsBytes;
        inputs.AirInputBuffer = airInUpload.Buffer;
        inputs.AirInputOffset = airInUpload.Offset;
        inputs.AirInputBytes = airInBytes;
        inputs.AirAccumBytes = airAccumBytes;
        inputs.TlasRG = frame.ImportAccelerationStructure("GIReference.TLAS", m_TlasSlot);
        inputs.AccumRG = accumRG;
        inputs.AirAccumRG = airAccumRG;
        if (hasTerrain)
        {
            inputs.TerrainClipmapParams = traceScene.ClipmapGPUParams;
            if (m_Config.TerrainMaxMarchSteps > 0u)
                inputs.TerrainClipmapParams.MaxMarchSteps = m_Config.TerrainMaxMarchSteps;
        }
        inputs.ClipmapBaseRG = clipmapBaseRG;
        inputs.ClipmapMinMaxRG = clipmapMinMaxRG;
        inputs.ClipmapPointSampler = clipmapPointSampler;
        inputs.WaterPlanesRG = waterPlanesRG;
        inputs.WaterPlanesBytes = sizeof(CBTTerrain::GIWaterPlaneBufferGPU);
        inputs.TerrainCountersRG = terrainCountersRG;
        inputs.TerrainCountersBytes = sizeof(GIReferenceDetail::GIReferenceTerrainCountersGpu);
        inputs.WaterEnabled = hasWater;

        bool scheduledAll = true;
        if (m_Config.Mode != GIReferenceMode::AirPoints)
        {
            if (ScheduleTracePass(frame, inputs, m_Config.Mode, "GIReference.TraceImage"))
                frame.MarkPersistentTextureInitialized(accumRG);
            else
                scheduledAll = false;
        }
        if (!m_Config.AirPoints.empty())
        {
            if (!ScheduleTracePass(frame, inputs, GIReferenceMode::AirPoints, "GIReference.TraceAirPoints"))
                scheduledAll = false;
        }

        if (scheduledAll)
            m_SampleCount += samplesThisTick;
    }

    if (m_ReadbackRequested && m_ReadbackRing.IsInitialized())
    {
        const bool hasImage = (m_Config.Mode != GIReferenceMode::AirPoints);
        const uint64_t imageBytes =
            hasImage ? static_cast<uint64_t>(m_Config.Width) * static_cast<uint64_t>(m_Config.Height) *
                           4u * sizeof(float)
                     : 0u;
        const uint64_t airOffset = AlignUp256(imageBytes);
        const uint32_t airCount = static_cast<uint32_t>(m_Config.AirPoints.size());
        const uint64_t airBytes = static_cast<uint64_t>(airCount) * 4u * sizeof(float);
        const uint64_t countersOffset = AlignUp256(airOffset + airBytes);
        constexpr uint64_t countersBytes = sizeof(GIReferenceDetail::GIReferenceTerrainCountersGpu);

        ReadbackPayload payload{};
        payload.Mode = m_Config.Mode;
        payload.Width = hasImage ? m_Config.Width : 0u;
        payload.Height = hasImage ? m_Config.Height : 0u;
        payload.SampleCount = m_SampleCount;
        payload.AirPointCount = airCount;
        payload.AirPointByteOffset = airOffset;
        payload.CountersByteOffset = countersOffset;
        payload.HasImage = hasImage;

        const Rendering::BufferHandle slot = m_ReadbackRing.BeginWrite(frame, payload);
        if (slot.IsValid())
        {
            m_ReadbackRequested = false;
            m_ReadbackInFlight = true;
            const uint32_t copyWidth = m_Config.Width;
            const uint32_t copyHeight = m_Config.Height;

            frame.AddPass(
                "GIReference.Readback", Rendering::PassPhase::kDefault,
                [accumRG, airAccumRG, terrainCountersRG, hasImage, airCount](RG::RGPassBuilder& builder)
                {
                    builder.PreventCulling();
                    if (hasImage)
                        builder.Read(accumRG, RG::RGTextureRead::CopySrc);
                    if (airCount > 0u)
                        builder.Read(airAccumRG, RG::RGBufferRead::CopySrc);
                    builder.Read(terrainCountersRG, RG::RGBufferRead::CopySrc);
                },
                [slot, accumRG, airAccumRG, terrainCountersRG, hasImage, copyWidth, copyHeight,
                 airCount, airOffset, airBytes, countersOffset](RG::RGContext& ctx)
                {
                    if (!ctx.Cmd)
                        return;
                    if (hasImage)
                    {
                        const Rendering::TextureHandle accumTex = ctx.GetTexture(accumRG);
                        if (accumTex.IsValid())
                        {
                            const size_t rowPitch = static_cast<size_t>(copyWidth) * 4u * sizeof(float);
                            ctx.Cmd->CopyTextureToBuffer(accumTex, slot, copyWidth, copyHeight, 0u, 0u,
                                                         0u, rowPitch);
                        }
                    }
                    if (airCount > 0u)
                    {
                        const Rendering::BufferHandle airBuf = ctx.GetBuffer(airAccumRG);
                        if (airBuf.IsValid())
                        {
                            ctx.Cmd->CopyBuffer(airBuf, slot, static_cast<size_t>(airBytes), 0u,
                                                static_cast<size_t>(airOffset));
                        }
                    }
                    const Rendering::BufferHandle countersBuf = ctx.GetBuffer(terrainCountersRG);
                    if (countersBuf.IsValid())
                    {
                        ctx.Cmd->CopyBuffer(countersBuf, slot, static_cast<size_t>(countersBytes), 0u,
                                            static_cast<size_t>(countersOffset));
                    }
                });
        }
    }
}

}  // namespace GameEngine::Engine::Renderer
