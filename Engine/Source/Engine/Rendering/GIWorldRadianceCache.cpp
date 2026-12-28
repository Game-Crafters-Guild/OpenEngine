#include "Engine/Rendering/GIWorldRadianceCache.h"

#include "Engine/Rendering/GIStaticSetTracker.h"
#include "Engine/Rendering/MaterialSsboLayout.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/VectorOps.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace GameEngine::Engine::Renderer
{

namespace
{

namespace RG = Rendering::RenderGraph;

constexpr uint32_t kWorkgroupSize = 64u;
constexpr uint32_t kMaxChangeBoxesGpu = 64u;
constexpr uint32_t kMaxGenCellsGpu = 65536u;
constexpr float kHighLoadThreshold = 0.80f;
constexpr float kCriticalLoadThreshold = 0.90f;
constexpr uint32_t kHighLoadEvictAge = 4096u;
constexpr uint32_t kCriticalLoadEvictAge = 512u;
constexpr uint64_t kPackedMaterialRowBytes = kMaterialEntryStride;
// std140 byte size of DDGIVolumeParams / DDGIVolumeParamsFine (7 x 16-byte rows, matching DDGIProbeFeature::TraceParamsUBO).
constexpr uint64_t kDdgiVolumeParamsBytes = 7u * 16u;
std::atomic<bool> g_RadianceCacheEnabled{false};
static_assert(Mathematics::kWorldSectorSize == 1024.0,
              "GE_GI_CACHE_SECTOR_SIZE must match kWorldSectorSize");
static_assert(kPackedMaterialRowBytes >= 784u,
              "Fallback DDGIMaterialBuffer must cover full 784-byte GE_DDGIMaterialData stride");

struct ClearCountersPassArgs
{
    RG::RGBuffer WorklistsRG{};
    Rendering::BufferHandle ZeroBuffer{};
    uint64_t ZeroOffset = 0u;
    uint64_t DstOffset = 0u;
    uint64_t Bytes = 0u;
};

void SetupClearCountersPass(RG::RGPassBuilder& builder, const ClearCountersPassArgs& args)
{
    builder.PreventCulling();
    builder.Write(args.WorklistsRG, RG::RGBufferWrite::CopyDst);
}

void ExecuteClearCountersPass(RG::RGContext& ctx, const ClearCountersPassArgs& args)
{
    if (!ctx.Cmd)
        return;
    const Rendering::BufferHandle dstBuf = ctx.GetBuffer(args.WorklistsRG);
    if (dstBuf.IsValid())
        ctx.Cmd->CopyBuffer(args.ZeroBuffer, dstBuf, args.Bytes, args.ZeroOffset, args.DstOffset);
}

float UintBitsToFloat(uint32_t bits)
{
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t DivideRoundUp(uint32_t numerator, uint32_t denominator)
{
    return (numerator + denominator - 1u) / denominator;
}

struct FallbackTextureSetupArgs
{
    RG::RGTexture TexRG{};
    RG::RGUploadRing::Alloc ZeroUpload{};
    uint32_t ArrayLayers = 1u;
};

void SetupFallbackTexturePass(RG::RGPassBuilder& builder, RG::RGTexture texRG)
{
    builder.PreventCulling();
    builder.Write(texRG, RG::RGTextureWrite::CopyDst);
}

void ExecuteFallbackTexturePass(RG::RGContext& ctx, const FallbackTextureSetupArgs& args)
{
    const Rendering::TextureHandle tex = ctx.GetTexture(args.TexRG);
    if (!tex.IsValid() || !ctx.Cmd)
        return;
    for (uint32_t layer = 0u; layer < args.ArrayLayers; ++layer)
    {
        ctx.Cmd->CopyBufferToTextureSubresource(args.ZeroUpload.Buffer, tex, 0u, layer, 1u, 1u,
                                                args.ZeroUpload.Offset, 256u);
    }
}

RG::RGTexture EnsureFallbackBlackTexture(RG::RGFrame& frame, const char* name, const char* initPassName,
                                         Rendering::TextureCreateFlags createFlags, uint32_t arrayLayers)
{
    Rendering::TextureDesc desc{};
    desc.width = 1u;
    desc.height = 1u;
    desc.depth = 1u;
    desc.mipLevels = 1u;
    desc.arrayLayers = arrayLayers;
    desc.format = static_cast<uint32_t>(Rendering::TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource) |
                 static_cast<uint32_t>(Rendering::TextureUsage::TransferDst);
    desc.flags = createFlags;
    desc.debugName = name;

    bool needsInit = false;
    const RG::RGTexture texRG = frame.ImportPersistentTexture(name, desc, &needsInit);
    if (texRG.IsValid() && needsInit)
    {
        const RG::RGUploadRing::Alloc zeroUpload = frame.AllocUpload(256u, 256u);
        if (zeroUpload.Ptr)
        {
            std::memset(zeroUpload.Ptr, 0, 256u);
            const FallbackTextureSetupArgs args{texRG, zeroUpload, arrayLayers};
            frame.AddPass(
                initPassName, Rendering::PassPhase::kEarlySetup,
                [texRG](RG::RGPassBuilder& p) { SetupFallbackTexturePass(p, texRG); },
                [args](RG::RGContext& ctx) { ExecuteFallbackTexturePass(ctx, args); });
            frame.MarkPersistentTextureInitialized(texRG);
        }
    }
    return texRG;
}

struct RecenterPassArgs
{
    Rendering::ComputePipelineId PipelineId{};
    const Rendering::DescriptorSetLayoutDesc* Set0Layout = nullptr;
    const Rendering::ShaderMeta* Meta = nullptr;
    Rendering::BufferHandle ParamsBuffer{};
    uint64_t ParamsOffset = 0u;
    RG::RGBuffer CheckRG{};
    uint64_t CheckBytes = 0u;
    RG::RGBuffer PayloadRG{};
    uint64_t PayloadBytes = 0u;
    RG::RGBuffer WorklistsRG{};
    uint64_t WorklistsBytes = 0u;
    uint32_t Groups = 0u;
};

void SetupRecenterPass(RG::RGPassBuilder& builder, const RecenterPassArgs& args)
{
    builder.RequestAsyncCompute();
    builder.PreventCulling();
    builder.Read(args.CheckRG, RG::RGBufferRead::Storage);
    builder.Write(args.CheckRG, RG::RGBufferWrite::Storage);
    builder.Read(args.PayloadRG, RG::RGBufferRead::Storage);
    builder.Write(args.PayloadRG, RG::RGBufferWrite::Storage);
    builder.Read(args.WorklistsRG, RG::RGBufferRead::Storage);
    builder.Write(args.WorklistsRG, RG::RGBufferWrite::Storage);
}

void ExecuteRecenterPass(RG::RGContext& ctx, const RecenterPassArgs& args)
{
    auto* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    if (!dev || !cl || !args.Meta || !args.Set0Layout)
        return;

    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = *args.Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GI.CacheRecenter.Set0";
    const auto ds = dev->CreateDescriptorSet(dsDesc);

    Rendering::NamedDescriptorWriter wd(dev, ds, *args.Meta, 0u);
    wd.AddUniformBuffer("GICacheParams", args.ParamsBuffer, args.ParamsOffset,
                        sizeof(GIWorldRadianceCache::ParamsGPU));
    wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(args.CheckRG), 0u, args.CheckBytes);
    wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(args.PayloadRG), 0u, args.PayloadBytes);
    wd.AddStorageBuffer("GICacheWorklists", ctx.GetBuffer(args.WorklistsRG), 0u, args.WorklistsBytes);
    wd.Flush();

    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(args.PipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0u, ds, pipe);
    cl->Dispatch(args.Groups, 1u, 1u);
}

struct IngestRequestsPassArgs
{
    Rendering::ComputePipelineId PipelineId{};
    const Rendering::DescriptorSetLayoutDesc* Set0Layout = nullptr;
    const Rendering::ShaderMeta* Meta = nullptr;
    Rendering::BufferHandle ParamsBuffer{};
    uint64_t ParamsOffset = 0u;
    RG::RGBuffer CheckRG{};
    uint64_t CheckBytes = 0u;
    RG::RGBuffer PayloadRG{};
    uint64_t PayloadBytes = 0u;
    RG::RGBuffer RequestsRG{};
    uint64_t RequestsBytes = 0u;
    RG::RGBuffer WorklistsRG{};
    uint64_t WorklistsBytes = 0u;
    Rendering::BufferHandle GenCellsBuffer{};
    uint64_t GenCellsOffset = 0u;
    uint64_t GenCellsBytes = 0u;
    Rendering::BufferHandle MaterialBuffer{};
    uint64_t MaterialOffset = 0u;
    uint64_t MaterialSize = 0u;
    Rendering::BufferHandle MapTableBuffer{};
    uint64_t MapTableOffset = 0u;
    uint64_t MapTableBytes = 0u;
    bool UseExternalAtlas = false;
    Rendering::TextureHandle ExternalAtlasTexture{};
    RG::RGTexture FallbackAtlasRG{};
    RG::RGTexture ExternalMapAtlasRG{};
    RG::RGBuffer ExternalMapTableRG{};
    Rendering::SamplerHandle AtlasSampler{};
    uint32_t Groups = 0u;
    uint64_t ContentKey = 0u;
    bool CommitContentKey = false;
};

void SetupIngestRequestsPass(RG::RGPassBuilder& builder, const IngestRequestsPassArgs& args)
{
    builder.RequestAsyncCompute();
    builder.PreventCulling();
    builder.Read(args.RequestsRG, RG::RGBufferRead::Storage);
    builder.Read(args.CheckRG, RG::RGBufferRead::Storage);
    builder.Write(args.CheckRG, RG::RGBufferWrite::Storage);
    if (args.CommitContentKey)
        builder.CommitsContentKey(args.CheckRG);
    builder.Read(args.PayloadRG, RG::RGBufferRead::Storage);
    builder.Write(args.PayloadRG, RG::RGBufferWrite::Storage);
    builder.Read(args.WorklistsRG, RG::RGBufferRead::Storage);
    builder.Write(args.WorklistsRG, RG::RGBufferWrite::Storage);
    if (args.ExternalMapAtlasRG.IsValid())
        builder.Read(args.ExternalMapAtlasRG, RG::RGTextureRead::Sampled);
    if (args.ExternalMapTableRG.IsValid())
        builder.Read(args.ExternalMapTableRG, RG::RGBufferRead::Storage);
    if (args.FallbackAtlasRG.IsValid())
        builder.Read(args.FallbackAtlasRG, RG::RGTextureRead::Sampled);
}

void ExecuteIngestRequestsPass(RG::RGContext& ctx, const IngestRequestsPassArgs& args)
{
    auto* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    if (!dev || !cl || !args.Meta || !args.Set0Layout)
        return;

    const Rendering::TextureHandle atlasTex =
        args.UseExternalAtlas ? args.ExternalAtlasTexture : ctx.GetTexture(args.FallbackAtlasRG);
    if (!atlasTex.IsValid() || !args.AtlasSampler.IsValid())
        return;

    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = *args.Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GI.CacheIngestRequests.Set0";
    const auto ds = dev->CreateDescriptorSet(dsDesc);

    Rendering::NamedDescriptorWriter wd(dev, ds, *args.Meta, 0u);
    wd.AddUniformBuffer("GICacheParams", args.ParamsBuffer, args.ParamsOffset,
                        sizeof(GIWorldRadianceCache::ParamsGPU));
    wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(args.CheckRG), 0u, args.CheckBytes);
    wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(args.PayloadRG), 0u, args.PayloadBytes);
    wd.AddStorageBuffer("GICacheRequests", ctx.GetBuffer(args.RequestsRG), 0u, args.RequestsBytes);
    wd.AddStorageBuffer("GICacheWorklists", ctx.GetBuffer(args.WorklistsRG), 0u, args.WorklistsBytes);
    wd.AddStorageBuffer("GIGenerationCells", args.GenCellsBuffer, args.GenCellsOffset, args.GenCellsBytes);
    wd.AddStorageBuffer("DDGIMaterialBuffer", args.MaterialBuffer, args.MaterialOffset, args.MaterialSize);
    wd.AddStorageBuffer("DDGIMapTable", args.MapTableBuffer, args.MapTableOffset, args.MapTableBytes);
    wd.AddCombinedImageSampler("ge_ddgiMapAtlas", atlasTex, args.AtlasSampler);
    wd.Flush();

    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(args.PipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0u, ds, pipe);
    cl->Dispatch(args.Groups, 1u, 1u);
    if (args.CommitContentKey)
        ctx.CommitContentKey(args.CheckRG, args.ContentKey);
}

struct EvictPassArgs
{
    Rendering::ComputePipelineId PipelineId{};
    const Rendering::DescriptorSetLayoutDesc* Set0Layout = nullptr;
    const Rendering::ShaderMeta* Meta = nullptr;
    GIWorldRadianceCache::FrameBindings Bindings{};
    GIWorldLightGrid::FrameBindings LightGrid{};
    Rendering::BufferHandle LgParamsBuffer{};
    uint64_t LgParamsOffset = 0u;
    uint64_t LgParamsBytes = 0u;
    Rendering::BufferHandle LgDummyBuffer{};
    uint64_t LgDummyOffset = 0u;
    uint32_t Groups = 0u;
};

void SetupEvictPass(RG::RGPassBuilder& builder, const EvictPassArgs& args)
{
    builder.RequestAsyncCompute();
    builder.PreventCulling();
    builder.Read(args.Bindings.CheckRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.CheckRG, RG::RGBufferWrite::Storage);
    builder.Read(args.Bindings.PayloadRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.PayloadRG, RG::RGBufferWrite::Storage);
    builder.Read(args.Bindings.WorklistsRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.WorklistsRG, RG::RGBufferWrite::Storage);
    builder.Read(args.Bindings.RequestsRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.RequestsRG, RG::RGBufferWrite::Storage);
    if (args.LightGrid.Valid)
    {
        builder.Read(args.LightGrid.CellMetaRG, RG::RGBufferRead::Storage);
        builder.Read(args.LightGrid.CellIndicesRG, RG::RGBufferRead::Storage);
    }
}

void ExecuteEvictPass(RG::RGContext& ctx, const EvictPassArgs& args)
{
    auto* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    if (!dev || !cl || !args.Meta || !args.Set0Layout)
        return;

    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = *args.Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GI.CacheEvict.Set0";
    const auto ds = dev->CreateDescriptorSet(dsDesc);

    Rendering::NamedDescriptorWriter wd(dev, ds, *args.Meta, 0u);
    wd.AddUniformBuffer("GICacheParams", args.Bindings.ParamsBuffer, args.Bindings.ParamsOffset,
                        args.Bindings.ParamsBytes);
    wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(args.Bindings.CheckRG), 0u, args.Bindings.CheckBytes);
    wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(args.Bindings.PayloadRG), 0u,
                        args.Bindings.PayloadBytes);
    wd.AddStorageBuffer("GICacheWorklists", ctx.GetBuffer(args.Bindings.WorklistsRG), 0u,
                        args.Bindings.WorklistsBytes);
    wd.AddStorageBuffer("GICacheRequests", ctx.GetBuffer(args.Bindings.RequestsRG), 0u,
                        args.Bindings.RequestsBytes);
    wd.AddStorageBuffer("GIChangeBoxes", args.Bindings.ChangeBoxesBuffer, args.Bindings.ChangeBoxesOffset,
                        args.Bindings.ChangeBoxesBytes);
    wd.AddStorageBuffer("GIGenerationCells", args.Bindings.GenCellsBuffer, args.Bindings.GenCellsOffset,
                        args.Bindings.GenCellsBytes);
    wd.AddUniformBuffer("GILightGridParams", args.LgParamsBuffer, args.LgParamsOffset, args.LgParamsBytes);
    if (args.LightGrid.Valid)
    {
        wd.AddStorageBuffer("GILightGridCellMeta", ctx.GetBuffer(args.LightGrid.CellMetaRG), 0u,
                            args.LightGrid.CellMetaBytes);
        wd.AddStorageBuffer("GILightGridCellIndices", ctx.GetBuffer(args.LightGrid.CellIndicesRG), 0u,
                            args.LightGrid.CellIndicesBytes);
    }
    else
    {
        wd.AddStorageBuffer("GILightGridCellMeta", args.LgDummyBuffer, args.LgDummyOffset,
                            sizeof(GIWorldLightGrid::LightTemporalGPU));
        wd.AddStorageBuffer("GILightGridCellIndices", args.LgDummyBuffer, args.LgDummyOffset,
                            sizeof(GIWorldLightGrid::LightTemporalGPU));
    }
    wd.Flush();

    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(args.PipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0u, ds, pipe);
    cl->Dispatch(args.Groups, 1u, 1u);
}

struct SplitPassArgs
{
    Rendering::ComputePipelineId PipelineId{};
    const Rendering::DescriptorSetLayoutDesc* Set0Layout = nullptr;
    const Rendering::ShaderMeta* Meta = nullptr;
    GIWorldRadianceCache::FrameBindings Bindings{};
    Rendering::TlasSlotHandle TlasSlot{};
    RG::RGAccelerationStructure TlasRG{};
    RG::RGBuffer InstancesRG{};
    Rendering::BufferHandle InstBuffer{};
    uint64_t InstOffset = 0u;
    uint64_t InstBytes = 0u;
    Rendering::BufferHandle MeshBuffer{};
    uint64_t MeshOffset = 0u;
    uint64_t MeshBytes = 0u;
    uint32_t Groups = 0u;
};

void SetupSplitPass(RG::RGPassBuilder& builder, const SplitPassArgs& args)
{
    builder.RequestAsyncCompute();
    builder.PreventCulling();
    if (args.TlasRG.IsValid())
        builder.Read(args.TlasRG);
    if (args.InstancesRG.IsValid())
        builder.Read(args.InstancesRG, RG::RGBufferRead::Storage);
    builder.Read(args.Bindings.CheckRG, RG::RGBufferRead::Storage);
    builder.Read(args.Bindings.PayloadRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.PayloadRG, RG::RGBufferWrite::Storage);
    builder.Read(args.Bindings.WorklistsRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.WorklistsRG, RG::RGBufferWrite::Storage);
}

void ExecuteSplitPass(RG::RGContext& ctx, const SplitPassArgs& args)
{
    auto* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    if (!dev || !cl || !args.Meta || !args.Set0Layout)
        return;

    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = *args.Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GI.CacheSplit.Set0";
    const auto ds = dev->CreateDescriptorSet(dsDesc);

    Rendering::NamedDescriptorWriter wd(dev, ds, *args.Meta, 0u);
    wd.AddUniformBuffer("GICacheParams", args.Bindings.ParamsBuffer, args.Bindings.ParamsOffset,
                        args.Bindings.ParamsBytes);
    wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(args.Bindings.CheckRG), 0u, args.Bindings.CheckBytes);
    wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(args.Bindings.PayloadRG), 0u,
                        args.Bindings.PayloadBytes);
    wd.AddStorageBuffer("GICacheWorklists", ctx.GetBuffer(args.Bindings.WorklistsRG), 0u,
                        args.Bindings.WorklistsBytes);
    if (!wd.TryAddAccelerationStructure("uTlas", args.TlasSlot))
        return;
    wd.AddStorageBuffer("DDGIInstanceBuffer", args.InstBuffer, args.InstOffset, args.InstBytes);
    wd.AddStorageBuffer("DDGIMeshGeometryBuffer", args.MeshBuffer, args.MeshOffset, args.MeshBytes);
    wd.Flush();

    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(args.PipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0u, ds, pipe);
    cl->Dispatch(args.Groups, 1u, 1u);
}

struct ShadePassArgs
{
    Rendering::ComputePipelineId PipelineId{};
    const Rendering::DescriptorSetLayoutDesc* Set0Layout = nullptr;
    const Rendering::ShaderMeta* Meta = nullptr;
    GIWorldRadianceCache::FrameBindings Bindings{};
    Rendering::TlasSlotHandle TlasSlot{};
    RG::RGAccelerationStructure TlasRG{};
    RG::RGBuffer InstancesRG{};
    GIWorldLightGrid::FrameBindings LightGrid{};
    Rendering::BufferHandle LgParamsBuffer{};
    uint64_t LgParamsOffset = 0u;
    uint64_t LgParamsBytes = 0u;
    Rendering::BufferHandle LgDummyBuffer{};
    uint64_t LgDummyOffset = 0u;
    Rendering::BufferHandle DdgiParamsBuffer{};
    uint64_t DdgiParamsOffset = 0u;
    uint64_t DdgiParamsBytes = 0u;
    Rendering::BufferHandle ProbeStateBuffer{};
    uint64_t ProbeStateOffset = 0u;
    uint64_t ProbeStateBytes = 0u;
    RG::RGBuffer ProbeStateRG{};
    Rendering::BufferHandle DdgiFineParamsBuffer{};
    uint64_t DdgiFineParamsOffset = 0u;
    uint64_t DdgiFineParamsBytes = 0u;
    Rendering::BufferHandle ProbeStateFineBuffer{};
    uint64_t ProbeStateFineOffset = 0u;
    uint64_t ProbeStateFineBytes = 0u;
    RG::RGBuffer ProbeStateFineRG{};
    Rendering::BufferHandle LightBuffer{};
    uint64_t LightOffset = 0u;
    uint64_t LightBytes = 0u;
    Rendering::BufferHandle InstBuffer{};
    uint64_t InstOffset = 0u;
    uint64_t InstBytes = 0u;
    Rendering::BufferHandle MeshBuffer{};
    uint64_t MeshOffset = 0u;
    uint64_t MeshBytes = 0u;
    bool UseExternalAtlases = false;
    Rendering::TextureHandle ExtIrr{};
    Rendering::TextureHandle ExtDepth{};
    RG::RGTexture PrevIrrRG{};
    RG::RGTexture PrevDepthRG{};
    bool UseExternalFineAtlases = false;
    Rendering::TextureHandle ExtIrrFine{};
    Rendering::TextureHandle ExtDepthFine{};
    RG::RGTexture PrevIrrFineRG{};
    RG::RGTexture PrevDepthFineRG{};
    RG::RGTexture Fallback2DRG{};
    Rendering::SamplerHandle AtlasSampler{};
    bool UseExternalSky = false;
    Rendering::TextureHandle ExtSky{};
    RG::RGTexture SkyIrrRG{};
    RG::RGTexture FallbackCubeRG{};
    Rendering::SamplerHandle SkySampler{};
    RG::RGBuffer ShadeStagingRG{};
    uint64_t ShadeStagingBytes = 0u;
    uint32_t Groups = 0u;
    std::shared_ptr<std::atomic<bool>> ShadeExecuted;
};

void SetupShadePass(RG::RGPassBuilder& builder, const ShadePassArgs& args)
{
    builder.RequestAsyncCompute();
    builder.PreventCulling();
    if (args.TlasRG.IsValid())
        builder.Read(args.TlasRG);
    if (args.InstancesRG.IsValid())
        builder.Read(args.InstancesRG, RG::RGBufferRead::Storage);
    builder.Read(args.Bindings.CheckRG, RG::RGBufferRead::Storage);
    builder.Read(args.Bindings.PayloadRG, RG::RGBufferRead::Storage);
    builder.Write(args.ShadeStagingRG, RG::RGBufferWrite::Storage);
    builder.Read(args.Bindings.WorklistsRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.WorklistsRG, RG::RGBufferWrite::Storage);
    builder.Read(args.Bindings.RequestsRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.RequestsRG, RG::RGBufferWrite::Storage);
    if (args.Bindings.MapTableRG.IsValid())
        builder.Read(args.Bindings.MapTableRG, RG::RGBufferRead::Storage);
    if (args.Bindings.MapAtlasRG.IsValid())
        builder.Read(args.Bindings.MapAtlasRG, RG::RGTextureRead::Sampled);
    if (args.Bindings.FallbackAtlasRG.IsValid())
        builder.Read(args.Bindings.FallbackAtlasRG, RG::RGTextureRead::Sampled);
    if (args.LightGrid.Valid)
    {
        builder.Read(args.LightGrid.CellMetaRG, RG::RGBufferRead::Storage);
        builder.Read(args.LightGrid.CellIndicesRG, RG::RGBufferRead::Storage);
    }
    if (args.ProbeStateRG.IsValid())
        builder.Read(args.ProbeStateRG, RG::RGBufferRead::Storage);
    if (args.ProbeStateFineRG.IsValid())
        builder.Read(args.ProbeStateFineRG, RG::RGBufferRead::Storage);
    if (args.PrevIrrRG.IsValid())
        builder.Read(args.PrevIrrRG, RG::RGTextureRead::Sampled);
    if (args.PrevDepthRG.IsValid())
        builder.Read(args.PrevDepthRG, RG::RGTextureRead::Sampled);
    if (args.PrevIrrFineRG.IsValid())
        builder.Read(args.PrevIrrFineRG, RG::RGTextureRead::Sampled);
    if (args.PrevDepthFineRG.IsValid())
        builder.Read(args.PrevDepthFineRG, RG::RGTextureRead::Sampled);
    if (args.SkyIrrRG.IsValid())
        builder.Read(args.SkyIrrRG, RG::RGTextureRead::Sampled);
    if (args.Fallback2DRG.IsValid())
        builder.Read(args.Fallback2DRG, RG::RGTextureRead::Sampled);
    if (args.FallbackCubeRG.IsValid())
        builder.Read(args.FallbackCubeRG, RG::RGTextureRead::Sampled);
}

void ExecuteShadePass(RG::RGContext& ctx, const ShadePassArgs& args)
{
    auto* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    if (!dev || !cl || !args.Meta || !args.Set0Layout)
        return;

    const Rendering::TextureHandle irrTex =
        args.UseExternalAtlases ? args.ExtIrr : ctx.GetTexture(args.Fallback2DRG);
    const Rendering::TextureHandle depthTex =
        args.UseExternalAtlases ? args.ExtDepth : ctx.GetTexture(args.Fallback2DRG);
    const Rendering::TextureHandle irrFineTex = args.UseExternalFineAtlases ? args.ExtIrrFine : irrTex;
    const Rendering::TextureHandle depthFineTex = args.UseExternalFineAtlases ? args.ExtDepthFine : depthTex;
    const Rendering::TextureHandle skyTex =
        args.UseExternalSky ? args.ExtSky : ctx.GetTexture(args.FallbackCubeRG);
    const Rendering::TextureHandle mapAtlasTex = args.Bindings.UseExternalAtlas
                                                     ? args.Bindings.MapAtlasTexture
                                                     : ctx.GetTexture(args.Bindings.FallbackAtlasRG);
    if (!irrTex.IsValid() || !depthTex.IsValid() || !irrFineTex.IsValid() || !depthFineTex.IsValid() ||
        !args.AtlasSampler.IsValid() || !skyTex.IsValid() || !args.SkySampler.IsValid() ||
        !mapAtlasTex.IsValid() || !args.Bindings.MapAtlasSampler.IsValid())
        return;

    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = *args.Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GI.CacheShade.Set0";
    const auto ds = dev->CreateDescriptorSet(dsDesc);

    Rendering::NamedDescriptorWriter wd(dev, ds, *args.Meta, 0u);
    wd.AddUniformBuffer("GICacheParams", args.Bindings.ParamsBuffer, args.Bindings.ParamsOffset,
                        args.Bindings.ParamsBytes);
    wd.AddUniformBuffer("GILightGridParams", args.LgParamsBuffer, args.LgParamsOffset, args.LgParamsBytes);
    wd.AddUniformBuffer("DDGIParams", args.DdgiParamsBuffer, args.DdgiParamsOffset, args.DdgiParamsBytes);
    if (!wd.TryAddAccelerationStructure("uTlas", args.TlasSlot))
        return;
    wd.AddCombinedImageSampler("uPrevIrradianceAtlas", irrTex, args.AtlasSampler);
    wd.AddCombinedImageSampler("uPrevDepthAtlas", depthTex, args.AtlasSampler);
    wd.AddCombinedImageSampler("ge_ddgiSkyIrradiance", skyTex, args.SkySampler);
    wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(args.Bindings.CheckRG), 0u, args.Bindings.CheckBytes);
    wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(args.Bindings.PayloadRG), 0u,
                        args.Bindings.PayloadBytes);
    wd.AddStorageBuffer("GICacheWorklists", ctx.GetBuffer(args.Bindings.WorklistsRG), 0u,
                        args.Bindings.WorklistsBytes);
    wd.AddStorageBuffer("GICacheRequests", ctx.GetBuffer(args.Bindings.RequestsRG), 0u,
                        args.Bindings.RequestsBytes);
    wd.AddStorageBuffer("GIChangeBoxes", args.Bindings.ChangeBoxesBuffer, args.Bindings.ChangeBoxesOffset,
                        args.Bindings.ChangeBoxesBytes);
    if (args.LightGrid.Valid)
    {
        wd.AddStorageBuffer("GILightGridCellMeta", ctx.GetBuffer(args.LightGrid.CellMetaRG), 0u,
                            args.LightGrid.CellMetaBytes);
        wd.AddStorageBuffer("GILightGridCellIndices", ctx.GetBuffer(args.LightGrid.CellIndicesRG), 0u,
                            args.LightGrid.CellIndicesBytes);
        wd.AddStorageBuffer("GILightTemporalBuffer", args.LightGrid.TemporalBuffer,
                            args.LightGrid.TemporalOffset, args.LightGrid.TemporalBytes);
    }
    else
    {
        wd.AddStorageBuffer("GILightGridCellMeta", args.LgDummyBuffer, args.LgDummyOffset,
                            sizeof(GIWorldLightGrid::LightTemporalGPU));
        wd.AddStorageBuffer("GILightGridCellIndices", args.LgDummyBuffer, args.LgDummyOffset,
                            sizeof(GIWorldLightGrid::LightTemporalGPU));
        wd.AddStorageBuffer("GILightTemporalBuffer", args.LgDummyBuffer, args.LgDummyOffset,
                            sizeof(GIWorldLightGrid::LightTemporalGPU));
    }
    wd.AddStorageBuffer("DDGILightBuffer", args.LightBuffer, args.LightOffset, args.LightBytes);
    wd.AddStorageBuffer("DDGIProbeStateRO", args.ProbeStateBuffer, args.ProbeStateOffset,
                        args.ProbeStateBytes);
    wd.AddStorageBuffer("DDGIInstanceBuffer", args.InstBuffer, args.InstOffset, args.InstBytes);
    wd.AddStorageBuffer("DDGIMeshGeometryBuffer", args.MeshBuffer, args.MeshOffset, args.MeshBytes);
    wd.AddStorageBuffer("GICacheShadeStaging", ctx.GetBuffer(args.ShadeStagingRG), 0u, args.ShadeStagingBytes);
    wd.AddStorageBuffer("DDGIMapTable", args.Bindings.MapTableBuffer, args.Bindings.MapTableOffset,
                        args.Bindings.MapTableBytes);
    wd.AddCombinedImageSampler("ge_ddgiMapAtlas", mapAtlasTex, args.Bindings.MapAtlasSampler);
    wd.AddUniformBuffer("DDGIParamsFine", args.DdgiFineParamsBuffer, args.DdgiFineParamsOffset,
                        args.DdgiFineParamsBytes);
    wd.AddCombinedImageSampler("uPrevIrradianceAtlasFine", irrFineTex, args.AtlasSampler);
    wd.AddCombinedImageSampler("uPrevDepthAtlasFine", depthFineTex, args.AtlasSampler);
    wd.AddStorageBuffer("DDGIProbeStateFineRO", args.ProbeStateFineBuffer, args.ProbeStateFineOffset,
                        args.ProbeStateFineBytes);
    wd.AddStorageBuffer("GICacheNonStaticMask", args.Bindings.NonStaticMaskBuffer,
                        args.Bindings.NonStaticMaskOffset, args.Bindings.NonStaticMaskBytes);
    wd.AddStorageBuffer("DDGIMaterialBuffer", args.Bindings.MaterialParamsBuffer,
                        args.Bindings.MaterialParamsOffset, args.Bindings.MaterialParamsSize);
    wd.Flush();

    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(args.PipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0u, ds, pipe);
    cl->Dispatch(args.Groups, 1u, 1u);
    if (args.ShadeExecuted)
        args.ShadeExecuted->store(true, std::memory_order_release);
}

struct ShadeCommitPassArgs
{
    Rendering::ComputePipelineId PipelineId{};
    const Rendering::DescriptorSetLayoutDesc* Set0Layout = nullptr;
    const Rendering::ShaderMeta* Meta = nullptr;
    GIWorldRadianceCache::FrameBindings Bindings{};
    RG::RGBuffer ShadeStagingRG{};
    uint64_t ShadeStagingBytes = 0u;
    uint32_t Groups = 0u;
    std::shared_ptr<std::atomic<bool>> ShadeExecuted;
};

void SetupShadeCommitPass(RG::RGPassBuilder& builder, const ShadeCommitPassArgs& args)
{
    builder.RequestAsyncCompute();
    builder.PreventCulling();
    builder.Read(args.Bindings.CheckRG, RG::RGBufferRead::Storage);
    builder.Read(args.ShadeStagingRG, RG::RGBufferRead::Storage);
    builder.Read(args.Bindings.PayloadRG, RG::RGBufferRead::Storage);
    builder.Write(args.Bindings.PayloadRG, RG::RGBufferWrite::Storage);
}

void ExecuteShadeCommitPass(RG::RGContext& ctx, const ShadeCommitPassArgs& args)
{
    if (!args.ShadeExecuted || !args.ShadeExecuted->load(std::memory_order_acquire))
        return;

    auto* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    if (!dev || !cl || !args.Meta || !args.Set0Layout)
        return;

    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = *args.Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GI.CacheShadeCommit.Set0";
    const auto ds = dev->CreateDescriptorSet(dsDesc);

    Rendering::NamedDescriptorWriter wd(dev, ds, *args.Meta, 0u);
    wd.AddUniformBuffer("GICacheParams", args.Bindings.ParamsBuffer, args.Bindings.ParamsOffset,
                        args.Bindings.ParamsBytes);
    wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(args.Bindings.CheckRG), 0u, args.Bindings.CheckBytes);
    wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(args.Bindings.PayloadRG), 0u,
                        args.Bindings.PayloadBytes);
    wd.AddStorageBuffer("GICacheShadeStaging", ctx.GetBuffer(args.ShadeStagingRG), 0u, args.ShadeStagingBytes);
    wd.Flush();

    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(args.PipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0u, ds, pipe);
    cl->Dispatch(args.Groups, 1u, 1u);
}

struct TelemetryCopyPassArgs
{
    RG::RGBuffer WorklistsRG{};
    RG::RGBuffer DstRG{};
    Rendering::BufferHandle DstSlot{};
    uint64_t SrcOffset = 0u;
    uint64_t SlotBytes = 0u;
};

void SetupTelemetryCopyPass(RG::RGPassBuilder& builder, const TelemetryCopyPassArgs& args)
{
    builder.PreventCulling();
    builder.Read(args.WorklistsRG, RG::RGBufferRead::CopySrc);
    builder.Write(args.DstRG, RG::RGBufferWrite::CopyDst);
}

void ExecuteTelemetryCopyPass(RG::RGContext& ctx, const TelemetryCopyPassArgs& args)
{
    if (!ctx.Cmd)
        return;
    const Rendering::BufferHandle srcBuf = ctx.GetBuffer(args.WorklistsRG);
    if (srcBuf.IsValid())
        ctx.Cmd->CopyBuffer(srcBuf, args.DstSlot, args.SlotBytes, args.SrcOffset, 0u);
}

}  // namespace

GIWorldRadianceCache::GIWorldRadianceCache() = default;

GIWorldRadianceCache::~GIWorldRadianceCache()
{
    Shutdown();
}

bool GIWorldRadianceCache::IsEnabled() noexcept
{
    return g_RadianceCacheEnabled.load(std::memory_order_relaxed);
}

void GIWorldRadianceCache::SetEnabled(bool enabled) noexcept
{
    g_RadianceCacheEnabled.store(enabled, std::memory_order_relaxed);
}

const char* GIWorldRadianceCache::TierName(Tier tier) noexcept
{
    switch (tier)
    {
    case Tier::T3: return "T3";
    case Tier::T2: return "T2";
    case Tier::T1: return "T1";
    case Tier::T0: return "T0";
    }
    return "T0";
}

GIWorldRadianceCache::Tier GIWorldRadianceCache::SelectTierForCapabilities(
    const Rendering::RenderingDeviceCapabilities& caps)
{
    switch (GIWorldLightGrid::SelectTierForCapabilities(caps))
    {
    case GIWorldLightGrid::Tier::T3: return Tier::T3;
    case GIWorldLightGrid::Tier::T2: return Tier::T2;
    case GIWorldLightGrid::Tier::T1: return Tier::T1;
    case GIWorldLightGrid::Tier::T0: return Tier::T0;
    }
    return Tier::T0;
}

GIWorldRadianceCache::TierConfig GIWorldRadianceCache::ConfigForTier(Tier tier)
{
    switch (tier)
    {
    case Tier::T3: return TierConfig{1u << 20u, 4096u, 20000u, 40000u, 2000u, kBaseCellSizeMeters};
    case Tier::T2: return TierConfig{1u << 19u, 2048u, 10000u, 20000u, 1000u, kBaseCellSizeMeters};
    case Tier::T1: return TierConfig{1u << 18u, 1024u, 4000u, 8000u, 400u, kBaseCellSizeMeters};
    case Tier::T0: return TierConfig{0u, 0u, 0u, 0u, 0u, kBaseCellSizeMeters};
    }
    return TierConfig{1u << 20u, 4096u, 20000u, 40000u, 2000u, kBaseCellSizeMeters};
}

float GIWorldRadianceCache::ComputeBounceCap(float sunAngularSpeedDegPerSec)
{
    if (!(sunAngularSpeedDegPerSec > kSunModeRateThresholdDegPerSec))
        return 32.0f;
    return std::clamp(1.0f + 21.0f / sunAngularSpeedDegPerSec, 8.0f, 32.0f);
}

bool GIWorldRadianceCache::Initialize(Rendering::IDevice* device)
{
    if (!device)
        return false;
    m_Device = device;
    SetTier(SelectTierForCapabilities(device->GetCapabilities()));
    if (!m_FallbackSampler.IsValid())
    {
        m_FallbackSampler = m_Device->CreateSampler(
            Rendering::SamplerDesc::MaterialLinearClamp("GI.Cache.FallbackSampler"));
    }
    return true;
}

void GIWorldRadianceCache::Shutdown()
{
    if (m_Device)
    {
        for (auto& entry : m_Worlds)
        {
            if (entry.second)
                entry.second->TelemetryRing.Destroy(m_Device);
        }
        if (m_FallbackSampler.IsValid())
        {
            m_Device->DestroySampler(m_FallbackSampler);
            m_FallbackSampler = {};
        }
    }
    m_Device = nullptr;
    m_RecenterKernel = {};
    m_RequestsKernel = {};
    m_EvictKernel = {};
    m_SplitKernel = {};
    m_ShadeKernel = {};
    m_CommitKernel = {};
    m_GlobalTick = 0u;
    m_WarnedGenCellOverflow = false;
    m_ChangeBoxesScratch.clear();
    m_GenCellsScratch.clear();
    m_Worlds.clear();
}

void GIWorldRadianceCache::OnDeviceRebuilt(Rendering::IDevice* device)
{
    m_Device = device;
    m_RecenterKernel = {};
    m_RequestsKernel = {};
    m_EvictKernel = {};
    m_SplitKernel = {};
    m_ShadeKernel = {};
    m_CommitKernel = {};
    m_FallbackSampler = {};

    if (m_Device)
    {
        SetTier(SelectTierForCapabilities(m_Device->GetCapabilities()));
        m_FallbackSampler = m_Device->CreateSampler(
            Rendering::SamplerDesc::MaterialLinearClamp("GI.Cache.FallbackSampler"));
    }

    for (auto& entry : m_Worlds)
    {
        if (!entry.second)
            continue;
        // Abandon stale-device readback ring handles without destroying on the rebuilt device.
        entry.second->TelemetryRing.Destroy(nullptr);
        entry.second->TelemetryRingBytes = 0u;
        entry.second->FrameIndex = 0u;
        entry.second->TickCounter = 0u;
        entry.second->LastTrackerFrame = 0u;
        entry.second->TrackerWorldFrame = 0u;
        entry.second->HasLastTrackerFrame = false;
        entry.second->ScanCursor = 0u;
        entry.second->HasOriginSector = false;
        entry.second->HasPrevAnchorSector = false;
        entry.second->HasPrevSunDir = false;
        entry.second->LevelBias = 0u;
        entry.second->ContentEpoch = ++m_NextContentEpoch;
        entry.second->Telemetry = {};
        if (entry.second->ShadeExecuted)
            entry.second->ShadeExecuted->store(false, std::memory_order_relaxed);
    }
}

void GIWorldRadianceCache::OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                                              const Rendering::IDevice::GpuSyncToken& token)
{
    for (auto& entry : m_Worlds)
    {
        if (entry.second && entry.second->TelemetryRing.IsInitialized())
            entry.second->TelemetryRing.OnFrameSubmitted(frame, token);
    }
}

void GIWorldRadianceCache::OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame)
{
    for (auto& entry : m_Worlds)
    {
        if (entry.second && entry.second->TelemetryRing.IsInitialized())
            entry.second->TelemetryRing.OnFrameStreamRetired(frame);
    }
}

void GIWorldRadianceCache::RemoveWorld(uint64_t worldId)
{
    const auto it = m_Worlds.find(worldId);
    if (it == m_Worlds.end())
        return;
    if (it->second && m_Device)
        it->second->TelemetryRing.Destroy(m_Device);
    m_Worlds.erase(it);
}

void GIWorldRadianceCache::PruneIdleWorlds()
{
    for (auto it = m_Worlds.begin(); it != m_Worlds.end();)
    {
        if (it->second && m_GlobalTick > it->second->LastDeclaredTick &&
            (m_GlobalTick - it->second->LastDeclaredTick) > kWorldMaxIdleFrames)
        {
            if (m_Device)
                it->second->TelemetryRing.Destroy(m_Device);
            it = m_Worlds.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void GIWorldRadianceCache::SetTier(Tier tier)
{
    m_Tier = tier;
    m_Config = ConfigForTier(tier);
    for (auto& entry : m_Worlds)
    {
        if (!entry.second)
            continue;
        entry.second->HasOriginSector = false;
        entry.second->HasPrevAnchorSector = false;
        entry.second->LastTrackerFrame = 0u;
        entry.second->TrackerWorldFrame = 0u;
        entry.second->HasLastTrackerFrame = false;
        entry.second->LevelBias = 0u;
        entry.second->ContentEpoch = ++m_NextContentEpoch;
        entry.second->Telemetry = {};
        if (entry.second->ShadeExecuted)
            entry.second->ShadeExecuted->store(false, std::memory_order_relaxed);
    }
}

GIWorldRadianceCache::WorklistLayout GIWorldRadianceCache::ComputeWorklistLayout() const
{
    WorklistLayout layout{};
    if (m_Config.Capacity == 0u)
        return layout;
    layout.P0Cap = std::max(m_Config.StillUpdateBudget / 4u, 64u);
    layout.P1Cap = std::max(m_Config.SunModeUpdateBudget / 4u, 64u);
    layout.P2Cap = std::max(m_Config.SunModeUpdateBudget, 64u);
    layout.P3Cap = std::max(m_Config.SunModeUpdateBudget, 64u);
    const uint32_t splitCap = std::max(m_Config.SplitBudget, 64u);

    layout.P0Offset = kCounterHeaderUints;
    layout.P1Offset = layout.P0Offset + layout.P0Cap;
    layout.P2Offset = layout.P1Offset + layout.P1Cap;
    layout.P3Offset = layout.P2Offset + layout.P2Cap;
    layout.SplitOffset = layout.P3Offset + layout.P3Cap;
    layout.TotalUints = layout.SplitOffset + splitCap;
    return layout;
}

uint64_t GIWorldRadianceCache::GetCheckBytes() const
{
    return static_cast<uint64_t>(m_Config.Capacity) * kBytesPerCellCheck;
}

uint64_t GIWorldRadianceCache::GetPayloadBytes() const
{
    return static_cast<uint64_t>(m_Config.Capacity) * kBytesPerCellPayload;
}

uint64_t GIWorldRadianceCache::GetRequestBufferBytes() const
{
    if (m_Config.Capacity == 0u || m_Config.MaxRequests == 0u)
        return 0u;
    return (static_cast<uint64_t>(m_Config.MaxRequests) + 1ull) * kBytesPerRequest;
}

uint64_t GIWorldRadianceCache::GetWorklistBytes() const
{
    const WorklistLayout layout = ComputeWorklistLayout();
    return static_cast<uint64_t>(layout.TotalUints) * sizeof(uint32_t);
}

uint64_t GIWorldRadianceCache::GetPerWorldGpuBytes() const
{
    return GetCheckBytes() + GetPayloadBytes() + GetRequestBufferBytes() + GetWorklistBytes();
}

uint64_t GIWorldRadianceCache::GetTotalGpuBytes() const
{
    if (m_Worlds.empty())
        return 0u;
    const uint64_t perWorld = GetPerWorldGpuBytes();
    uint64_t total = 0u;
    for (const auto& entry : m_Worlds)
    {
        if (!entry.second)
            continue;
        total += perWorld + entry.second->TelemetryRingBytes;
    }
    return total;
}

GIWorldRadianceCache::WorldState& GIWorldRadianceCache::GetOrCreateWorld(uint64_t worldId)
{
    const auto it = m_Worlds.find(worldId);
    if (it != m_Worlds.end())
        return *it->second;

    auto state = std::make_unique<WorldState>();
    const std::string suffix = std::to_string(worldId);
    state->CheckName = "GI.Cache.Check." + suffix;
    state->PayloadName = "GI.Cache.Payload." + suffix;
    state->RequestsName = "GI.Cache.Requests." + suffix;
    state->WorklistsName = "GI.Cache.Worklists." + suffix;
    state->ZeroCheckPassName = "GI.Cache.ZeroCheck." + suffix;
    state->ZeroPayloadPassName = "GI.Cache.ZeroPayload." + suffix;
    state->ZeroRequestsPassName = "GI.Cache.ZeroRequests." + suffix;
    state->ZeroWorklistsPassName = "GI.Cache.ZeroWorklists." + suffix;
    state->TelemetryRingName = "GI.Cache.Telemetry." + suffix;
    state->LastDeclaredTick = m_GlobalTick;
    state->ContentEpoch = ++m_NextContentEpoch;

    WorldState& ref = *state;
    m_Worlds.emplace(worldId, std::move(state));
    return ref;
}

const GIWorldRadianceCache::WorldState* GIWorldRadianceCache::FindWorld(uint64_t worldId) const
{
    const auto it = m_Worlds.find(worldId);
    return (it != m_Worlds.end()) ? it->second.get() : nullptr;
}

uint32_t GIWorldRadianceCache::GetFrameIndex(uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? world->FrameIndex : 0u;
}

Mathematics::Vector3Int GIWorldRadianceCache::GetOriginSector(uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? world->OriginSector : Mathematics::Vector3Int{};
}

GIWorldRadianceCache::TelemetrySnapshot GIWorldRadianceCache::GetTelemetry(uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? world->Telemetry : TelemetrySnapshot{};
}

bool GIWorldRadianceCache::LoadKernelIfNeeded(ComputeKernel& kernel, const char* pkgPath,
                                              const char* debugName)
{
    if (kernel.LoadAttempted)
        return kernel.PipelineId.IsValid();
    kernel.LoadAttempted = true;
    if (!m_Device)
        return false;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg(pkgPath, m_Device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning("GIWorldRadianceCache: failed to load {}: {}", pkgPath, loadErr);
        return false;
    }
    const auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        Logger::Log::Warning("GIWorldRadianceCache: {} missing cs stage", pkgPath);
        return false;
    }

    kernel.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));
    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    cd.DebugName = debugName;

    kernel.Set0Layout = Rendering::DescriptorSetLayoutDesc{};
    Rendering::DescriptorSetLayoutDesc* outLayout = &kernel.Set0Layout;
    auto captureSet0 = [outLayout](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& dsl)
    { if (setIndex == 0u) *outLayout = dsl; };
    std::string err;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, *kernel.Meta, cd, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128},
        captureSet0, &err);
    kernel.PipelineId = m_Device->InternComputePipeline(std::move(cd));
    return kernel.PipelineId.IsValid();
}

bool GIWorldRadianceCache::EnsureKernelsLoaded()
{
    const bool okRecenter = LoadKernelIfNeeded(m_RecenterKernel, "Shaders/gi_cache_recenter.shaderpkg",
                                               "GI.CacheRecenter");
    const bool okRequests = LoadKernelIfNeeded(m_RequestsKernel, "Shaders/gi_cache_requests.shaderpkg",
                                               "GI.CacheIngestRequests");
    const bool okEvict =
        LoadKernelIfNeeded(m_EvictKernel, "Shaders/gi_cache_evict.shaderpkg", "GI.CacheEvict");
    const bool okSplit =
        LoadKernelIfNeeded(m_SplitKernel, "Shaders/gi_cache_split.shaderpkg", "GI.CacheSplit");
    const bool okShade =
        LoadKernelIfNeeded(m_ShadeKernel, "Shaders/gi_cache_shade.shaderpkg", "GI.CacheShade");
    const bool okCommit =
        LoadKernelIfNeeded(m_CommitKernel, "Shaders/gi_cache_commit.shaderpkg", "GI.CacheShadeCommit");
    return okRecenter && okRequests && okEvict && okSplit && okShade && okCommit;
}

void GIWorldRadianceCache::ReadbackTelemetry(WorldState& world)
{
    if (!m_Device || !world.TelemetryRing.IsInitialized())
        return;

    TelemetryPayload payload{};
    const void* mapped = world.TelemetryRing.MapNewestReady(m_Device, &payload);
    if (!mapped)
        return;

    const auto* cnt = static_cast<const uint32_t*>(mapped);
    TelemetrySnapshot snap{};
    snap.LiveCells = cnt[5];
    snap.PendingSplits = cnt[6];
    snap.SiblingCount = cnt[7];
    snap.PendingResets = cnt[8];
    snap.RecentReadCells = cnt[9];
    snap.TombstonesMarked = cnt[10];
    snap.TombstonesFreed = cnt[11];
    snap.FullUpdates = cnt[12];
    snap.SunOnlyUpdates = cnt[13];
    snap.RaysTraced = cnt[14];
    snap.SplitsFound = cnt[15];
    snap.SplitsTested = cnt[16];
    snap.LateSplitResets = cnt[17];
    snap.RecenterPreserved = cnt[18];
    snap.RecenterEvicted = cnt[19];
    snap.RequestsIngested = cnt[20];
    snap.RequestsInserted = cnt[21];
    snap.FailedInserts = cnt[22];
    world.TelemetryRing.Unmap(m_Device);

    const uint32_t cap = std::max(payload.Capacity, 1u);
    snap.LoadFactor = static_cast<float>(snap.LiveCells) / static_cast<float>(cap);
    const uint32_t activeCells = snap.RecentReadCells > 0u ? snap.RecentReadCells : snap.LiveCells;
    snap.UpdatePeriodFrames =
        (activeCells == 0u)
            ? 0.0f
            : std::max(1.0f, static_cast<float>(activeCells) /
                                 static_cast<float>(std::max(payload.ShadeBudget, 1u)));
    world.Telemetry = snap;

    if (snap.LoadFactor >= kCriticalLoadThreshold)
        world.LevelBias = 2u;
    else if (snap.LoadFactor >= kHighLoadThreshold)
        world.LevelBias = 1u;
    else
        world.LevelBias = 0u;
}

GIWorldRadianceCache::FrameBindings GIWorldRadianceCache::DeclarePreTracePasses(
    Rendering::RenderGraph::RGFrame& frame, const PreTraceInputs& inputs)
{
    FrameBindings out{};
    if (!m_Device || m_Config.Capacity == 0u)
        return out;
    if (!m_Device->GetCapabilities().supportsRayQuery)
        return out;
    if (!EnsureKernelsLoaded())
        return out;

    ++m_GlobalTick;
    WorldState& world = GetOrCreateWorld(inputs.WorldId);
    world.LastDeclaredTick = m_GlobalTick;
    PruneIdleWorlds();
    ReadbackTelemetry(world);

    const bool hasUpdatedTracker = inputs.StaticSet && inputs.StaticSet->HasUpdated();
    const uint64_t trackerFrame = hasUpdatedTracker ? inputs.StaticSet->LastUpdatedFrameIndex() : 0u;
    uint32_t frameAdvance = 1u;
    if (hasUpdatedTracker && world.HasLastTrackerFrame && trackerFrame > world.LastTrackerFrame)
    {
        frameAdvance = static_cast<uint32_t>(std::min<uint64_t>(
            trackerFrame - world.LastTrackerFrame, GIStaticSetTracker::kChangeBoxRetentionFrames));
    }
    world.FrameIndex += frameAdvance;
    if (world.FrameIndex == 0u)
        ++world.FrameIndex;
    if (hasUpdatedTracker && (!world.HasLastTrackerFrame || trackerFrame != world.LastTrackerFrame))
    {
        world.LastTrackerFrame = trackerFrame;
        world.TrackerWorldFrame = world.FrameIndex;
        world.HasLastTrackerFrame = true;
    }
    const uint32_t frameIdx = world.FrameIndex;
    const uint32_t curSlot = (++world.TickCounter) & 1u;
    const uint32_t prevSlot = (world.TickCounter - 1u) & 1u;

    const Mathematics::Vector3 sunDir =
        inputs.SunDirectionWS.NormalizeOr(Mathematics::Vector3(0.0f, -1.0f, 0.0f));
    float sunSpeedDegPerSec = 0.0f;
    bool sunJumped = false;
    if (world.HasPrevSunDir)
    {
        const float dotVal =
            std::clamp(Mathematics::Vector3::Dot(sunDir, world.PrevSunDirWS), -1.0f, 1.0f);
        const float deltaDeg = std::acos(dotVal) * (180.0f / Mathematics::Pi);
        sunJumped = deltaDeg > kSunJumpThresholdDeg;
        if (inputs.DeltaTimeSeconds > 1.0e-5f)
            sunSpeedDegPerSec = deltaDeg / inputs.DeltaTimeSeconds;
    }
    if (inputs.SunAngularSpeedOverrideDegPerSec >= 0.0f)
        sunSpeedDegPerSec = inputs.SunAngularSpeedOverrideDegPerSec;
    world.PrevSunDirWS = sunDir;
    world.HasPrevSunDir = true;

    const bool sunModeActive = sunSpeedDegPerSec > kSunModeRateThresholdDegPerSec;
    const float bounceCap = ComputeBounceCap(sunSpeedDegPerSec);
    const uint32_t shadeBudget =
        sunModeActive ? m_Config.SunModeUpdateBudget : m_Config.StillUpdateBudget;

    Mathematics::Vector3Int sectorDelta{};
    bool recenterNeeded = false;
    if (!world.HasOriginSector)
    {
        world.OriginSector = inputs.AnchorSector;
        world.HasOriginSector = true;
    }
    else
    {
        const int32_t dx = inputs.AnchorSector.x - world.OriginSector.x;
        const int32_t dy = inputs.AnchorSector.y - world.OriginSector.y;
        const int32_t dz = inputs.AnchorSector.z - world.OriginSector.z;
        if (std::abs(dx) > kRecenterSectorThreshold || std::abs(dy) > kRecenterSectorThreshold ||
            std::abs(dz) > kRecenterSectorThreshold)
        {
            sectorDelta = Mathematics::Vector3Int(dx, dy, dz);
            world.OriginSector = inputs.AnchorSector;
            recenterNeeded = true;
        }
    }

    const WorklistLayout wl = ComputeWorklistLayout();
    const uint64_t checkBytes = GetCheckBytes();
    const uint64_t payloadBytes = GetPayloadBytes();
    const uint64_t requestsBytes = GetRequestBufferBytes();
    const uint64_t worklistsBytes = GetWorklistBytes();

    const uint32_t rwStorageUsage = static_cast<uint32_t>(Rendering::BufferUsage::Storage) |
                                    static_cast<uint32_t>(Rendering::BufferUsage::TransferDst) |
                                    static_cast<uint32_t>(Rendering::BufferUsage::TransferSrc);

    Rendering::BufferDesc checkDesc{};
    checkDesc.size = checkBytes;
    checkDesc.usage = rwStorageUsage;
    checkDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    checkDesc.debugName = world.CheckName.c_str();

    Rendering::BufferDesc payloadDesc{};
    payloadDesc.size = payloadBytes;
    payloadDesc.usage = rwStorageUsage;
    payloadDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    payloadDesc.debugName = world.PayloadName.c_str();

    Rendering::BufferDesc requestsDesc{};
    requestsDesc.size = requestsBytes;
    requestsDesc.usage = rwStorageUsage;
    requestsDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    requestsDesc.debugName = world.RequestsName.c_str();

    Rendering::BufferDesc worklistsDesc{};
    worklistsDesc.size = worklistsBytes;
    worklistsDesc.usage = rwStorageUsage;
    worklistsDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    worklistsDesc.debugName = world.WorklistsName.c_str();

    bool checkFresh = false;
    bool payloadFresh = false;
    bool requestsFresh = false;
    bool worklistsFresh = false;
    const RG::RGBuffer checkRG =
        frame.ImportPersistentBuffer(world.CheckName.c_str(), checkDesc, &checkFresh);
    const RG::RGBuffer payloadRG =
        frame.ImportPersistentBuffer(world.PayloadName.c_str(), payloadDesc, &payloadFresh);
    const RG::RGBuffer requestsRG =
        frame.ImportPersistentBuffer(world.RequestsName.c_str(), requestsDesc, &requestsFresh);
    const RG::RGBuffer worklistsRG =
        frame.ImportPersistentBuffer(world.WorklistsName.c_str(), worklistsDesc, &worklistsFresh);
    if (!checkRG.IsValid() || !payloadRG.IsValid() || !requestsRG.IsValid() || !worklistsRG.IsValid())
        return out;

    const bool epochMismatch = (frame.PersistentBufferContentKey(checkRG) != world.ContentEpoch);
    const bool needsZeroInit = checkFresh || payloadFresh || requestsFresh || worklistsFresh || epochMismatch;
    if (needsZeroInit)
    {
        frame.AddBufferZeroInit(checkRG, world.ZeroCheckPassName.c_str());
        frame.AddBufferZeroInit(payloadRG, world.ZeroPayloadPassName.c_str());
        frame.AddBufferZeroInit(requestsRG, world.ZeroRequestsPassName.c_str());
        frame.AddBufferZeroInit(worklistsRG, world.ZeroWorklistsPassName.c_str());
        recenterNeeded = false;
    }
    else
    {
        constexpr uint64_t kSlotBytes = static_cast<uint64_t>(kCounterSlotUints) * sizeof(uint32_t);
        const RG::RGUploadRing::Alloc zeroCounters = frame.AllocUpload(kSlotBytes, 256u);
        if (!zeroCounters.Ptr)
            return out;
        std::memset(zeroCounters.Ptr, 0, kSlotBytes);
        const ClearCountersPassArgs clrArgs{
            worklistsRG, zeroCounters.Buffer, zeroCounters.Offset,
            static_cast<uint64_t>(curSlot) * kSlotBytes, kSlotBytes};
        frame.AddPass(
            "GI.CacheClearCounters", Rendering::PassPhase::kEarlySetup,
            [&clrArgs](RG::RGPassBuilder& p) { SetupClearCountersPass(p, clrArgs); },
            [clrArgs](RG::RGContext& ctx) { ExecuteClearCountersPass(ctx, clrArgs); });
    }

    // Upload retained change boxes and 32 m streaming generation cells into reusable scratch buffers.
    m_ChangeBoxesScratch.clear();
    m_GenCellsScratch.clear();
    uint32_t globalGen = 0u;
    if (inputs.StaticSet)
    {
        globalGen = inputs.StaticSet->GlobalGeneration();
        if (hasUpdatedTracker)
        {
            const Mathematics::WorldPosition anchorSectorOrigin =
                Mathematics::WorldPosition::FromSector(inputs.AnchorSector, Mathematics::Vector3{});
            const std::span<const GIChangeBox> retained = inputs.StaticSet->GetRetainedChangeBoxes();
            const size_t startIdx =
                retained.size() > kMaxChangeBoxesGpu ? (retained.size() - kMaxChangeBoxesGpu) : 0u;
            for (size_t i = startIdx; i < retained.size(); ++i)
            {
                const GIChangeBox& box = retained[i];
                const uint64_t age = (trackerFrame >= box.FrameIndex) ? (trackerFrame - box.FrameIndex) : 0u;
                if (age >= GIStaticSetTracker::kChangeBoxRetentionFrames)
                    continue;
                const Mathematics::Vector3 minRel = box.MinWS - anchorSectorOrigin;
                const Mathematics::Vector3 maxRel = box.MaxWS - anchorSectorOrigin;
                const uint32_t stamp16 = (world.TrackerWorldFrame - static_cast<uint32_t>(age)) & 0xFFFFu;
                ChangeBoxGPU gpuBox{};
                gpuBox.MinAndStamp = Mathematics::Vector4(minRel.x, minRel.y, minRel.z, UintBitsToFloat(stamp16));
                gpuBox.MaxAndPad = Mathematics::Vector4(maxRel.x, maxRel.y, maxRel.z, 0.0f);
                m_ChangeBoxesScratch.push_back(gpuBox);
            }
        }

        const auto& grid = inputs.StaticSet->GetGenerationGrid();
        m_GenCellsScratch.reserve(grid.Size());
        if (grid.Size() <= kMaxGenCellsGpu)
        {
            for (const auto& kv : grid)
                m_GenCellsScratch.push_back(GenerationCellGPU{kv.first.x, kv.first.y, kv.first.z, kv.second});
        }
        else
        {
            if (!m_WarnedGenCellOverflow)
            {
                m_WarnedGenCellOverflow = true;
                Logger::Log::Warning(
                    "GIWorldRadianceCache: generation grid holds {} entries, exceeding the {} GPU upload cap; "
                    "retaining the {} cells nearest the cache anchor (prune stale streaming regions or raise "
                    "kMaxGenCellsGpu)",
                    grid.Size(), kMaxGenCellsGpu, kMaxGenCellsGpu);
            }
            for (const auto& kv : grid)
                m_GenCellsScratch.push_back(GenerationCellGPU{kv.first.x, kv.first.y, kv.first.z, kv.second});

            // 1024 m sector = 32 cells of 32 m per axis. Prioritize cells nearest the cache anchor.
            const int64_t anchorCellX =
                static_cast<int64_t>(inputs.AnchorSector.x) * 32ll +
                static_cast<int64_t>(std::floor(inputs.AnchorLocal.x / 32.0f));
            const int64_t anchorCellY =
                static_cast<int64_t>(inputs.AnchorSector.y) * 32ll +
                static_cast<int64_t>(std::floor(inputs.AnchorLocal.y / 32.0f));
            const int64_t anchorCellZ =
                static_cast<int64_t>(inputs.AnchorSector.z) * 32ll +
                static_cast<int64_t>(std::floor(inputs.AnchorLocal.z / 32.0f));
            const auto distSqToAnchor = [anchorCellX, anchorCellY, anchorCellZ](const GenerationCellGPU& c) -> uint64_t
            {
                const int64_t dx = static_cast<int64_t>(c.CellX) - anchorCellX;
                const int64_t dy = static_cast<int64_t>(c.CellY) - anchorCellY;
                const int64_t dz = static_cast<int64_t>(c.CellZ) - anchorCellZ;
                const uint64_t ux = static_cast<uint64_t>(std::min<int64_t>(std::abs(dx), 0x3FFFFFFFll));
                const uint64_t uy = static_cast<uint64_t>(std::min<int64_t>(std::abs(dy), 0x3FFFFFFFll));
                const uint64_t uz = static_cast<uint64_t>(std::min<int64_t>(std::abs(dz), 0x3FFFFFFFll));
                return ux * ux + uy * uy + uz * uz;
            };
            std::nth_element(m_GenCellsScratch.begin(),
                             m_GenCellsScratch.begin() + static_cast<std::ptrdiff_t>(kMaxGenCellsGpu),
                             m_GenCellsScratch.end(),
                             [&distSqToAnchor](const GenerationCellGPU& a, const GenerationCellGPU& b)
                             { return distSqToAnchor(a) < distSqToAnchor(b); });
            m_GenCellsScratch.resize(kMaxGenCellsGpu);
        }

        const auto genCellLess = [](const GenerationCellGPU& a, const GenerationCellGPU& b) noexcept
        {
            if (a.CellX != b.CellX)
                return a.CellX < b.CellX;
            if (a.CellY != b.CellY)
                return a.CellY < b.CellY;
            return a.CellZ < b.CellZ;
        };
        if (!std::is_sorted(m_GenCellsScratch.begin(), m_GenCellsScratch.end(), genCellLess))
            std::sort(m_GenCellsScratch.begin(), m_GenCellsScratch.end(), genCellLess);
    }

    const uint64_t changeBoxesBytes =
        std::max<size_t>(m_ChangeBoxesScratch.size(), 1u) * sizeof(ChangeBoxGPU);
    const RG::RGUploadRing::Alloc changeBoxUpload = frame.AllocUpload(changeBoxesBytes, 256u);
    if (!changeBoxUpload.Ptr)
        return out;
    if (!m_ChangeBoxesScratch.empty())
    {
        std::memcpy(changeBoxUpload.Ptr, m_ChangeBoxesScratch.data(),
                    m_ChangeBoxesScratch.size() * sizeof(ChangeBoxGPU));
    }
    else
    {
        std::memset(changeBoxUpload.Ptr, 0, sizeof(ChangeBoxGPU));
    }

    const uint64_t genCellsBytes =
        std::max<size_t>(m_GenCellsScratch.size(), 1u) * sizeof(GenerationCellGPU);
    const RG::RGUploadRing::Alloc genCellsUpload = frame.AllocUpload(genCellsBytes, 256u);
    if (!genCellsUpload.Ptr)
        return out;
    if (!m_GenCellsScratch.empty())
    {
        std::memcpy(genCellsUpload.Ptr, m_GenCellsScratch.data(),
                    m_GenCellsScratch.size() * sizeof(GenerationCellGPU));
    }
    else
    {
        std::memset(genCellsUpload.Ptr, 0, sizeof(GenerationCellGPU));
    }

    const std::span<const uint32_t> nonStaticBitset =
        inputs.StaticSet ? inputs.StaticSet->GetNonStaticBitset() : std::span<const uint32_t>{};
    const uint64_t nonStaticMaskBytes = std::max<size_t>(nonStaticBitset.size(), 1u) * sizeof(uint32_t);
    const RG::RGUploadRing::Alloc nonStaticMaskUpload = frame.AllocUpload(nonStaticMaskBytes, 256u);
    if (!nonStaticMaskUpload.Ptr)
        return out;
    if (!nonStaticBitset.empty())
    {
        std::memcpy(nonStaticMaskUpload.Ptr, nonStaticBitset.data(),
                    nonStaticBitset.size() * sizeof(uint32_t));
    }
    else
    {
        std::memset(nonStaticMaskUpload.Ptr, 0, sizeof(uint32_t));
    }

    uint32_t evictAgeThreshold = kUnreadEvictFrames;
    if (world.Telemetry.LoadFactor >= kCriticalLoadThreshold)
        evictAgeThreshold = kCriticalLoadEvictAge;
    else if (world.Telemetry.LoadFactor >= kHighLoadThreshold)
        evictAgeThreshold = kHighLoadEvictAge;

    uint32_t stateFlags = 0u;
    if (sunModeActive)
        stateFlags |= kStateSunModeActive;
    if (sunJumped)
        stateFlags |= kStateSunJumped;
    if (inputs.UseProbeTerm)
        stateFlags |= kStateUseProbeTerm;
    if (inputs.HasMovers)
        stateFlags |= kStateHasMovers;
    if (inputs.HasFoliage)
        stateFlags |= kStateHasFoliage;
    if (inputs.EnableSplitTest)
        stateFlags |= kStateEnableSplitTest;
    if (inputs.StaticSet != nullptr)
        stateFlags |= kStateHasNonStaticMask;

    auto paramsUpload = frame.AllocUpload<ParamsGPU>();
    if (!paramsUpload.Valid())
        return out;

    ParamsGPU params{};
    params.Config[0] = m_Config.Capacity;
    params.Config[1] = m_Config.MaxRequests;
    params.Config[2] = frameIdx;
    params.Config[3] = 1u;
    params.Budgets[0] = m_Config.StillUpdateBudget;
    params.Budgets[1] = shadeBudget;
    params.Budgets[2] = m_Config.SplitBudget;
    params.Budgets[3] = world.ScanCursor;
    params.WorklistOffsets[0] = wl.P0Offset;
    params.WorklistOffsets[1] = wl.P1Offset;
    params.WorklistOffsets[2] = wl.P2Offset;
    params.WorklistOffsets[3] = wl.P3Offset;
    params.WorklistCaps[0] = wl.P0Cap;
    params.WorklistCaps[1] = wl.P1Cap;
    params.WorklistCaps[2] = wl.P2Cap;
    params.WorklistCaps[3] = wl.P3Cap;
    params.QueueMeta[0] = wl.SplitOffset;
    params.QueueMeta[1] = world.LevelBias;
    params.QueueMeta[2] = static_cast<uint32_t>(m_ChangeBoxesScratch.size());
    params.QueueMeta[3] = static_cast<uint32_t>(m_GenCellsScratch.size());
    params.StateFlags[0] = globalGen;
    params.StateFlags[1] = stateFlags;
    params.StateFlags[2] = evictAgeThreshold;
    params.StateFlags[3] = curSlot;
    const Mathematics::Vector3Int prevAnchorSector =
        world.HasPrevAnchorSector ? world.PrevAnchorSector : inputs.AnchorSector;
    world.PrevAnchorSector = inputs.AnchorSector;
    world.HasPrevAnchorSector = true;

    params.OriginSector[0] = world.OriginSector.x;
    params.OriginSector[1] = world.OriginSector.y;
    params.OriginSector[2] = world.OriginSector.z;
    params.OriginSector[3] = static_cast<int32_t>(inputs.PrimarySunLightIndex);
    params.AnchorSector[0] = inputs.AnchorSector.x;
    params.AnchorSector[1] = inputs.AnchorSector.y;
    params.AnchorSector[2] = inputs.AnchorSector.z;
    params.AnchorSector[3] = 0;
    params.PrevAnchorSector[0] = prevAnchorSector.x;
    params.PrevAnchorSector[1] = prevAnchorSector.y;
    params.PrevAnchorSector[2] = prevAnchorSector.z;
    params.PrevAnchorSector[3] = 0;
    params.SectorDelta[0] = sectorDelta.x;
    params.SectorDelta[1] = sectorDelta.y;
    params.SectorDelta[2] = sectorDelta.z;
    params.SectorDelta[3] = 0;
    params.AnchorLocal = Mathematics::Vector4(inputs.AnchorLocal.x, inputs.AnchorLocal.y,
                                              inputs.AnchorLocal.z, m_Config.BaseCellSize);
    params.SunDirWS = Mathematics::Vector4(sunDir.x, sunDir.y, sunDir.z, sunSpeedDegPerSec);
    params.SunRadiance =
        Mathematics::Vector4(inputs.SunRadiance.r, inputs.SunRadiance.g, inputs.SunRadiance.b, bounceCap);
    params.ShadeParams = Mathematics::Vector4(inputs.TraceBiasWS, inputs.SkyScale,
                                              inputs.RadianceClamp, inputs.BounceIntensity);
    params.Misc[0] = frameIdx & 0xFFFFu;
    params.Misc[1] = prevSlot;
    params.Misc[2] = inputs.TotalLightCount;
    params.Misc[3] = inputs.InstanceCount;
    *paramsUpload.Ptr = params;

    // Advance scan cursor by an odd stride (coprime with power-of-2 capacity) for uniform coverage.
    world.ScanCursor = (world.ScanCursor + (shadeBudget | 1u)) & (m_Config.Capacity - 1u);

    // 1. Conditional GI.CacheRecenter when anchor shifted by > 256 sectors from table origin.
    if (recenterNeeded && !needsZeroInit)
    {
        const RecenterPassArgs recArgs{
            m_RecenterKernel.PipelineId, &m_RecenterKernel.Set0Layout, m_RecenterKernel.Meta.get(),
            paramsUpload.Buffer,         paramsUpload.Offset,          checkRG,
            checkBytes,                  payloadRG,                    payloadBytes,
            worklistsRG,                 worklistsBytes,               DivideRoundUp(m_Config.Capacity, kWorkgroupSize)};
        frame.AddComputePass(
            "GI.CacheRecenter", Rendering::PassPhase::kEarlySetup,
            [&recArgs](RG::RGPassBuilder& p) { SetupRecenterPass(p, recArgs); },
            [recArgs](RG::RGContext& ctx) { ExecuteRecenterPass(ctx, recArgs); });
    }

    // 2. GI.CacheIngestRequests: consumes the prior frame's request ring ahead of DDGI.TraceHW.
    Rendering::BufferHandle matBuf = inputs.MaterialParamsBuffer;
    uint64_t matOffset = inputs.MaterialParamsOffset;
    uint64_t matSize = inputs.MaterialParamsSize;
    if (!matBuf.IsValid() || matSize < kPackedMaterialRowBytes)
    {
        const RG::RGUploadRing::Alloc dummyMat = frame.AllocUpload(kPackedMaterialRowBytes, 256u);
        if (!dummyMat.Ptr)
            return out;
        std::memset(dummyMat.Ptr, 0, kPackedMaterialRowBytes);
        // Identity uv transforms, so a real map table row samples its layer at the hit's own uv.
        WriteIdentityTextureTransforms(static_cast<uint8_t*>(dummyMat.Ptr));
        matBuf = dummyMat.Buffer;
        matOffset = dummyMat.Offset;
        matSize = kPackedMaterialRowBytes;
    }

    Rendering::BufferHandle mapTableBuf = inputs.MapTableBuffer;
    uint64_t mapTableOffset = 0u;
    uint64_t mapTableBytes = inputs.MapTableBytes;
    if (!mapTableBuf.IsValid() || mapTableBytes == 0u)
    {
        // One GE_DDGIMaterialMapRecord (16 B): no layers.
        const Mathematics::Vector4 noMapRow(-1.0f, -1.0f, -1.0f, 0.0f);
        const RG::RGUploadRing::Alloc dummyMap = frame.AllocUpload(sizeof(noMapRow), 256u);
        if (!dummyMap.Ptr)
            return out;
        std::memcpy(dummyMap.Ptr, &noMapRow, sizeof(noMapRow));
        mapTableBuf = dummyMap.Buffer;
        mapTableOffset = dummyMap.Offset;
        mapTableBytes = sizeof(noMapRow);
    }

    const bool useExternalAtlas = inputs.MapAtlasTexture.IsValid() && inputs.MapAtlasSampler.IsValid();
    RG::RGTexture fallbackAtlasRG{};
    if (!useExternalAtlas)
    {
        fallbackAtlasRG = EnsureFallbackBlackTexture(frame, "GI.Cache.FallbackAtlas2DArray",
                                                     "GI.Cache.InitFallbackAtlas",
                                                     Rendering::TextureCreateFlags::ForceArrayView, 1u);
    }

    const IngestRequestsPassArgs reqArgs{
        m_RequestsKernel.PipelineId,
        &m_RequestsKernel.Set0Layout,
        m_RequestsKernel.Meta.get(),
        paramsUpload.Buffer,
        paramsUpload.Offset,
        checkRG,
        checkBytes,
        payloadRG,
        payloadBytes,
        requestsRG,
        requestsBytes,
        worklistsRG,
        worklistsBytes,
        genCellsUpload.Buffer,
        genCellsUpload.Offset,
        genCellsBytes,
        matBuf,
        matOffset,
        matSize,
        mapTableBuf,
        mapTableOffset,
        mapTableBytes,
        useExternalAtlas,
        inputs.MapAtlasTexture,
        fallbackAtlasRG,
        inputs.MapAtlasRG,
        inputs.MapTableRG,
        useExternalAtlas ? inputs.MapAtlasSampler : m_FallbackSampler,
        DivideRoundUp(std::max(m_Config.MaxRequests, 1u), kWorkgroupSize),
        world.ContentEpoch,
        needsZeroInit};

    frame.AddComputePass(
        "GI.CacheIngestRequests", Rendering::PassPhase::kEarlySetup,
        [&reqArgs](RG::RGPassBuilder& p) { SetupIngestRequestsPass(p, reqArgs); },
        [reqArgs](RG::RGContext& ctx) { ExecuteIngestRequestsPass(ctx, reqArgs); });

    out.ParamsBuffer = paramsUpload.Buffer;
    out.ParamsOffset = paramsUpload.Offset;
    out.ParamsBytes = sizeof(ParamsGPU);
    out.CheckRG = checkRG;
    out.CheckBytes = checkBytes;
    out.PayloadRG = payloadRG;
    out.PayloadBytes = payloadBytes;
    out.RequestsRG = requestsRG;
    out.RequestsBytes = requestsBytes;
    out.WorklistsRG = worklistsRG;
    out.WorklistsBytes = worklistsBytes;
    out.ChangeBoxesBuffer = changeBoxUpload.Buffer;
    out.ChangeBoxesOffset = changeBoxUpload.Offset;
    out.ChangeBoxesBytes = changeBoxesBytes;
    out.GenCellsBuffer = genCellsUpload.Buffer;
    out.GenCellsOffset = genCellsUpload.Offset;
    out.GenCellsBytes = genCellsBytes;
    out.NonStaticMaskBuffer = nonStaticMaskUpload.Buffer;
    out.NonStaticMaskOffset = nonStaticMaskUpload.Offset;
    out.NonStaticMaskBytes = nonStaticMaskBytes;
    out.MaterialParamsBuffer = matBuf;
    out.MaterialParamsOffset = matOffset;
    out.MaterialParamsSize = matSize;
    out.MapTableBuffer = mapTableBuf;
    out.MapTableOffset = mapTableOffset;
    out.MapTableBytes = mapTableBytes;
    out.MapTableRG = inputs.MapTableRG;
    out.UseExternalAtlas = useExternalAtlas;
    out.MapAtlasTexture = inputs.MapAtlasTexture;
    out.MapAtlasRG = inputs.MapAtlasRG;
    out.FallbackAtlasRG = fallbackAtlasRG;
    out.MapAtlasSampler = useExternalAtlas ? inputs.MapAtlasSampler : m_FallbackSampler;
    out.ForFrame.Stamp(frame);
    out.WorldId = inputs.WorldId;
    out.FrameIndex = frameIdx;
    out.CounterSlotCur = curSlot;
    out.ShadeBudget = shadeBudget;
    out.SplitBudget = m_Config.SplitBudget;
    out.Valid = true;
    out.RecenteredThisFrame = recenterNeeded && !needsZeroInit;
    out.SunModeActive = sunModeActive;
    out.SunJumpedThisFrame = sunJumped;
    return out;
}

void GIWorldRadianceCache::DeclarePostTracePasses(Rendering::RenderGraph::RGFrame& frame,
                                                  const FrameBindings& bindings,
                                                  const PostTraceInputs& inputs)
{
    if (!m_Device || !bindings.IsValidFor(frame) || m_Config.Capacity == 0u)
        return;

    // Fallback disabled light-grid bindings when caller runs without GIWorldLightGrid.
    Rendering::BufferHandle lgParamsBuf = inputs.LightGrid.ParamsBuffer;
    uint64_t lgParamsOffset = inputs.LightGrid.ParamsOffset;
    uint64_t lgParamsBytes = inputs.LightGrid.ParamsBytes;
    Rendering::BufferHandle lgDummyBuf{};
    uint64_t lgDummyOffset = 0u;
    if (!inputs.LightGrid.Valid)
    {
        auto disabledGrid = frame.AllocUpload<GIWorldLightGrid::GridParamsGPU>();
        const RG::RGUploadRing::Alloc dummySsbo = frame.AllocUpload(sizeof(GIWorldLightGrid::LightTemporalGPU), 256u);
        if (!disabledGrid.Valid() || !dummySsbo.Ptr)
            return;
        *disabledGrid.Ptr = GIWorldLightGrid::GridParamsGPU{};
        std::memset(dummySsbo.Ptr, 0, sizeof(GIWorldLightGrid::LightTemporalGPU));
        lgParamsBuf = disabledGrid.Buffer;
        lgParamsOffset = disabledGrid.Offset;
        lgParamsBytes = sizeof(GIWorldLightGrid::GridParamsGPU);
        lgDummyBuf = dummySsbo.Buffer;
        lgDummyOffset = dummySsbo.Offset;
    }

    // 3. Dedicated non-concurrent GI.CacheEvict pass.
    {
        const EvictPassArgs evictArgs{
            m_EvictKernel.PipelineId, &m_EvictKernel.Set0Layout, m_EvictKernel.Meta.get(),
            bindings,                 inputs.LightGrid,          lgParamsBuf,
            lgParamsOffset,           lgParamsBytes,             lgDummyBuf,
            lgDummyOffset,            DivideRoundUp(m_Config.Capacity, kWorkgroupSize)};
        frame.AddComputePass(
            "GI.CacheEvict", Rendering::PassPhase::kDefault,
            [&evictArgs](RG::RGPassBuilder& p) { SetupEvictPass(p, evictArgs); },
            [evictArgs](RG::RGContext& ctx) { ExecuteEvictPass(ctx, evictArgs); });
    }

    // Safe dummy buffers for optional scene / DDGI inputs in Split & Shade passes.
    Rendering::BufferHandle instBuf = inputs.GpuInstanceBuffer;
    uint64_t instOffset = 0u;
    uint64_t instBytes = inputs.GpuInstanceBytes;
    if (!instBuf.IsValid() || instBytes == 0u)
    {
        const RG::RGUploadRing::Alloc dummyInst = frame.AllocUpload(256u, 256u);
        if (!dummyInst.Ptr)
            return;
        std::memset(dummyInst.Ptr, 0, 256u);
        instBuf = dummyInst.Buffer;
        instOffset = dummyInst.Offset;
        instBytes = 256u;
    }

    Rendering::BufferHandle meshBuf = inputs.MeshGeomBuffer;
    uint64_t meshOffset = 0u;
    uint64_t meshBytes = inputs.MeshGeomBytes;
    if (!meshBuf.IsValid() || meshBytes == 0u)
    {
        const RG::RGUploadRing::Alloc dummyMesh = frame.AllocUpload(64u, 256u);
        if (!dummyMesh.Ptr)
            return;
        std::memset(dummyMesh.Ptr, 0, 64u);
        meshBuf = dummyMesh.Buffer;
        meshOffset = dummyMesh.Offset;
        meshBytes = 64u;
    }

    // 4. Static-only GI.CacheSplit pass.
    if (inputs.TlasSlot.IsValid() && bindings.SplitBudget > 0u)
    {
        const SplitPassArgs splitArgs{
            m_SplitKernel.PipelineId, &m_SplitKernel.Set0Layout, m_SplitKernel.Meta.get(),
            bindings,                 inputs.TlasSlot,           inputs.TlasRG,
            inputs.GpuInstancesRG,    instBuf,                   instOffset,
            instBytes,                meshBuf,                   meshOffset,
            meshBytes,                DivideRoundUp(bindings.SplitBudget, kWorkgroupSize)};
        frame.AddComputePass(
            "GI.CacheSplit", Rendering::PassPhase::kDefault,
            [&splitArgs](RG::RGPassBuilder& p) { SetupSplitPass(p, splitArgs); },
            [splitArgs](RG::RGContext& ctx) { ExecuteSplitPass(ctx, splitArgs); });
    }

    WorldState& world = GetOrCreateWorld(bindings.WorldId);

    // 5. GI.CacheShade (ShadeSurfacePoint + Sun Mode).
    if (inputs.TlasSlot.IsValid() && bindings.ShadeBudget > 0u)
    {
        Rendering::BufferHandle ddgiParamsBuf = inputs.DdgiParamsBuffer;
        uint64_t ddgiParamsOffset = inputs.DdgiParamsOffset;
        uint64_t ddgiParamsBytes = inputs.DdgiParamsBytes;
        if (!ddgiParamsBuf.IsValid() || ddgiParamsBytes == 0u)
        {
            const RG::RGUploadRing::Alloc dummyDdgi = frame.AllocUpload(kDdgiVolumeParamsBytes, 256u);
            if (!dummyDdgi.Ptr)
                return;
            std::memset(dummyDdgi.Ptr, 0, static_cast<size_t>(kDdgiVolumeParamsBytes));
            ddgiParamsBuf = dummyDdgi.Buffer;
            ddgiParamsOffset = dummyDdgi.Offset;
            ddgiParamsBytes = kDdgiVolumeParamsBytes;
        }

        Rendering::BufferHandle probeStateBuf = inputs.ProbeStateBuffer;
        uint64_t probeStateOffset = inputs.ProbeStateOffset;
        uint64_t probeStateBytes = inputs.ProbeStateBytes;
        if (!probeStateBuf.IsValid() || probeStateBytes == 0u)
        {
            const RG::RGUploadRing::Alloc dummyProbe = frame.AllocUpload(16u, 256u);
            if (!dummyProbe.Ptr)
                return;
            std::memset(dummyProbe.Ptr, 0, 16u);
            probeStateBuf = dummyProbe.Buffer;
            probeStateOffset = dummyProbe.Offset;
            probeStateBytes = 16u;
        }

        Rendering::BufferHandle lightBuf = inputs.LightBuffer;
        uint64_t lightOffset = inputs.LightOffset;
        uint64_t lightBytes = inputs.LightBytes;
        if (!lightBuf.IsValid() || lightBytes == 0u)
        {
            const RG::RGUploadRing::Alloc dummyLight = frame.AllocUpload(256u, 256u);
            if (!dummyLight.Ptr)
                return;
            std::memset(dummyLight.Ptr, 0, 256u);
            lightBuf = dummyLight.Buffer;
            lightOffset = dummyLight.Offset;
            lightBytes = 256u;
        }

        const bool useExternalAtlases = inputs.PrevIrradianceAtlas.IsValid() &&
                                        inputs.PrevDepthAtlas.IsValid() &&
                                        inputs.AtlasSampler.IsValid();
        const bool useExternalFineAtlases = useExternalAtlases &&
                                            inputs.DdgiFineParamsBuffer.IsValid() &&
                                            inputs.DdgiFineParamsBytes >= kDdgiVolumeParamsBytes &&
                                            inputs.ProbeStateFineBuffer.IsValid() &&
                                            inputs.ProbeStateFineBytes > 0u &&
                                            inputs.PrevIrradianceAtlasFine.IsValid() &&
                                            inputs.PrevDepthAtlasFine.IsValid();

        Rendering::BufferHandle ddgiFineParamsBuf = inputs.DdgiFineParamsBuffer;
        uint64_t ddgiFineParamsOffset = inputs.DdgiFineParamsOffset;
        uint64_t ddgiFineParamsBytes = inputs.DdgiFineParamsBytes;
        Rendering::BufferHandle probeStateFineBuf = inputs.ProbeStateFineBuffer;
        uint64_t probeStateFineOffset = inputs.ProbeStateFineOffset;
        uint64_t probeStateFineBytes = inputs.ProbeStateFineBytes;
        RG::RGBuffer probeStateFineRG = inputs.ProbeStateFineRG;
        RG::RGTexture prevIrrFineRG = inputs.PrevIrradianceFineRG;
        RG::RGTexture prevDepthFineRG = inputs.PrevDepthFineRG;
        if (!useExternalFineAtlases)
        {
            const RG::RGUploadRing::Alloc dummyFine = frame.AllocUpload(kDdgiVolumeParamsBytes, 256u);
            if (!dummyFine.Ptr)
                return;
            std::memset(dummyFine.Ptr, 0, static_cast<size_t>(kDdgiVolumeParamsBytes));
            ddgiFineParamsBuf = dummyFine.Buffer;
            ddgiFineParamsOffset = dummyFine.Offset;
            ddgiFineParamsBytes = kDdgiVolumeParamsBytes;
            probeStateFineBuf = probeStateBuf;
            probeStateFineOffset = probeStateOffset;
            probeStateFineBytes = probeStateBytes;
            probeStateFineRG = {};
            prevIrrFineRG = {};
            prevDepthFineRG = {};
        }

        RG::RGTexture fallback2DRG{};
        if (!useExternalAtlases)
        {
            fallback2DRG = EnsureFallbackBlackTexture(frame, "GI.Cache.Fallback2D",
                                                      "GI.Cache.InitFallback2D",
                                                      Rendering::TextureCreateFlags::None, 1u);
        }

        const bool useExternalSky = inputs.SkyIrradiance.IsValid() && inputs.SkySampler.IsValid();
        RG::RGTexture fallbackCubeRG{};
        if (!useExternalSky)
        {
            fallbackCubeRG = EnsureFallbackBlackTexture(frame, "GI.Cache.FallbackCube",
                                                        "GI.Cache.InitFallbackCube",
                                                        Rendering::TextureCreateFlags::CubeCompatible, 6u);
        }

        const uint64_t shadeStagingBytes =
            static_cast<uint64_t>(bindings.ShadeBudget) * kShadeStagingRecordBytes;
        Rendering::BufferDesc stagingDesc{};
        stagingDesc.size = shadeStagingBytes;
        stagingDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage);
        stagingDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
        stagingDesc.debugName = "GI.Cache.ShadeStaging";
        const RG::RGBuffer shadeStagingRG = frame.CreateBuffer("GI.Cache.ShadeStaging", stagingDesc);
        if (!shadeStagingRG.IsValid())
            return;

        if (!world.ShadeExecuted)
            world.ShadeExecuted = std::make_shared<std::atomic<bool>>(false);
        world.ShadeExecuted->store(false, std::memory_order_relaxed);

        const uint32_t shadeGroups = DivideRoundUp(bindings.ShadeBudget, kWorkgroupSize);
        const ShadePassArgs shadeArgs{
            m_ShadeKernel.PipelineId,
            &m_ShadeKernel.Set0Layout,
            m_ShadeKernel.Meta.get(),
            bindings,
            inputs.TlasSlot,
            inputs.TlasRG,
            inputs.GpuInstancesRG,
            inputs.LightGrid,
            lgParamsBuf,
            lgParamsOffset,
            lgParamsBytes,
            lgDummyBuf,
            lgDummyOffset,
            ddgiParamsBuf,
            ddgiParamsOffset,
            ddgiParamsBytes,
            probeStateBuf,
            probeStateOffset,
            probeStateBytes,
            inputs.ProbeStateRG,
            ddgiFineParamsBuf,
            ddgiFineParamsOffset,
            ddgiFineParamsBytes,
            probeStateFineBuf,
            probeStateFineOffset,
            probeStateFineBytes,
            probeStateFineRG,
            lightBuf,
            lightOffset,
            lightBytes,
            instBuf,
            instOffset,
            instBytes,
            meshBuf,
            meshOffset,
            meshBytes,
            useExternalAtlases,
            inputs.PrevIrradianceAtlas,
            inputs.PrevDepthAtlas,
            inputs.PrevIrradianceRG,
            inputs.PrevDepthRG,
            useExternalFineAtlases,
            inputs.PrevIrradianceAtlasFine,
            inputs.PrevDepthAtlasFine,
            prevIrrFineRG,
            prevDepthFineRG,
            fallback2DRG,
            useExternalAtlases ? inputs.AtlasSampler : m_FallbackSampler,
            useExternalSky,
            inputs.SkyIrradiance,
            inputs.SkyIrradianceRG,
            fallbackCubeRG,
            useExternalSky ? inputs.SkySampler : m_FallbackSampler,
            shadeStagingRG,
            shadeStagingBytes,
            shadeGroups,
            world.ShadeExecuted};

        frame.AddComputePass(
            "GI.CacheShade", Rendering::PassPhase::kDefault,
            [&shadeArgs](RG::RGPassBuilder& p) { SetupShadePass(p, shadeArgs); },
            [shadeArgs](RG::RGContext& ctx) { ExecuteShadePass(ctx, shadeArgs); });

        // 5b. GI.CacheShadeCommit: applies staged shade updates to GICachePayload after barrier.
        const ShadeCommitPassArgs commitArgs{
            m_CommitKernel.PipelineId, &m_CommitKernel.Set0Layout, m_CommitKernel.Meta.get(),
            bindings,                  shadeStagingRG,             shadeStagingBytes,
            shadeGroups,               world.ShadeExecuted};
        frame.AddComputePass(
            "GI.CacheShadeCommit", Rendering::PassPhase::kDefault,
            [&commitArgs](RG::RGPassBuilder& p) { SetupShadeCommitPass(p, commitArgs); },
            [commitArgs](RG::RGContext& ctx) { ExecuteShadeCommitPass(ctx, commitArgs); });
    }

    // 6. Telemetry counter readback copy (128 B counter slot -> RGReadbackRing).
    constexpr uint64_t kSlotBytes = static_cast<uint64_t>(kCounterSlotUints) * sizeof(uint32_t);
    if (!world.TelemetryRing.IsInitialized())
    {
        Rendering::BufferDesc rbDesc{};
        rbDesc.size = kSlotBytes;
        rbDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::TransferDst);
        rbDesc.memoryUsage = Rendering::BufferMemoryUsage::Readback;
        rbDesc.flags = Rendering::BufferCreateFlags::PersistentlyMapped;
        rbDesc.debugName = world.TelemetryRingName.c_str();
        const uint32_t ringSlots =
            std::max(1u, m_Device->GetFramesInFlight()) +
            RG::RGReadbackRing<TelemetryPayload>::kSlotsPastFramesInFlight;
        world.TelemetryRing.Init(m_Device, rbDesc, ringSlots);
        world.TelemetryRingBytes =
            world.TelemetryRing.IsInitialized() ? static_cast<uint64_t>(ringSlots) * kSlotBytes : 0u;
    }
    if (world.TelemetryRing.IsInitialized())
    {
        TelemetryPayload payload{};
        payload.Capacity = m_Config.Capacity;
        payload.ShadeBudget = bindings.ShadeBudget;
        const Rendering::BufferHandle dstSlot = world.TelemetryRing.BeginWrite(frame, payload);
        if (dstSlot.IsValid())
        {
            const uint64_t srcOffset =
                static_cast<uint64_t>(bindings.CounterSlotCur & 1u) * kSlotBytes;
            const RG::RGBuffer dstRG =
                frame.ImportExternalBuffer(world.TelemetryRingName.c_str(), dstSlot, kSlotBytes);
            const TelemetryCopyPassArgs copyArgs{bindings.WorklistsRG, dstRG, dstSlot, srcOffset, kSlotBytes};
            frame.AddPass(
                "GI.CacheTelemetryReadback", Rendering::PassPhase::kDefault,
                [&copyArgs](RG::RGPassBuilder& p) { SetupTelemetryCopyPass(p, copyArgs); },
                [copyArgs](RG::RGContext& ctx) { ExecuteTelemetryCopyPass(ctx, copyArgs); });
        }
    }
}

}  // namespace GameEngine::Engine::Renderer
