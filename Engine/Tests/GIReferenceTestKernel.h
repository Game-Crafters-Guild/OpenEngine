#pragma once

// Test-only harness that dispatches the production gi_reference_pathtrace.shaderpkg
// kernel through an isolated RenderGraph frame using the production kernel loader,
// parameter UBO builder, and descriptor bind/dispatch helpers.

#include "../Source/Engine/Rendering/GIReferencePathTracerDetail.h"
#include "CBTTerrain/GITerrainClipmap.h"
#include "CBTTerrain/GIWaterPlaneList.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Mathematics/Vector2.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGWindowFrame.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace GameEngine::Tests
{

struct GIReferenceDirectDispatchDesc
{
    Rendering::TlasSlotHandle TlasSlot{};
    Rendering::BufferHandle InstanceBuffer{};
    uint64_t InstanceBufferBytes = 0u;
    Rendering::BufferHandle MaterialBuffer{};
    uint64_t MaterialBufferBytes = 0u;
    Rendering::BufferHandle LightBuffer{};
    uint64_t LightBufferBytes = 0u;
    uint32_t LightCount = 0u;
    Rendering::BufferHandle MeshGeometryBuffer{};
    uint64_t MeshGeometryBufferBytes = 0u;
    Rendering::TextureHandle SkyCube{};
    Rendering::TextureViewHandle SkyCubeView{};
    Rendering::SamplerHandle SkySampler{};
    Rendering::TextureHandle MapAtlas{};
    Rendering::SamplerHandle MapSampler{};
    Rendering::BufferHandle MapTableBuffer{};
    uint64_t MapTableBytes = 0u;
    Rendering::BufferHandle SkinnedRowMapBuffer{};
    uint64_t SkinnedRowMapBytes = 0u;
    Rendering::BufferHandle SkinnedGeomRowsBuffer{};
    uint64_t SkinnedGeomRowsBytes = 0u;
    Rendering::TextureHandle AccumTarget{};
    Rendering::BufferHandle AirPointInputBuffer{};
    uint64_t AirPointInputBytes = 0u;
    Rendering::BufferHandle AirPointAccumBuffer{};
    uint64_t AirPointAccumBytes = 0u;
    CBTTerrain::GITerrainClipmapGPUParams TerrainClipmap{};
    Rendering::TextureHandle ClipmapBase{};
    Rendering::TextureHandle ClipmapMinMax{};
    Rendering::SamplerHandle ClipmapPointSampler{};
    Rendering::BufferHandle WaterPlanesBuffer{};
    uint64_t WaterPlanesBytes = 0u;
    Rendering::BufferHandle TerrainCountersBuffer{};
    bool WaterEnabled = false;
    Engine::Renderer::GIReferenceMode Mode = Engine::Renderer::GIReferenceMode::Full;
    uint32_t Width = 1u;
    uint32_t Height = 1u;
    uint32_t AirPointCount = 0u;
    uint32_t SampleBase = 0u;
    uint32_t SamplesPerDispatch = 1u;
    uint32_t MaxBounces = 64u;
    uint32_t RussianRouletteStartBounce = 3u;
    uint32_t SeedSalt = 1u;
    float SkyIntensityScale = 0.0f;
    Rendering::CameraData Camera{};
};

class GIReferenceTestKernel
{
  public:
    ~GIReferenceTestKernel() { Shutdown(); }

    bool Initialize(Rendering::IDevice* device)
    {
        Shutdown();
        if (!device || !device->GetCapabilities().supportsRayQuery)
            return false;
        m_Device = device;

        if (!Engine::Renderer::LoadDDGIComputeKernel(
                m_Device, "Shaders/gi_reference_pathtrace.shaderpkg", m_Kernel,
                "GIReference.TestKernel"))
        {
            return false;
        }

        m_FrameStream = std::make_unique<Rendering::RenderGraph::RGWindowFrame>(
            Rendering::RenderGraph::MakeWindowRGFrame(*m_Device));
        if (!m_FrameStream || !m_FrameStream->Frame)
            return false;
        return CreateDummyTraceSceneResources();
    }

    void Shutdown()
    {
        m_FrameStream.reset();
        DestroyDummyTraceSceneResources();
        m_Kernel = {};
        m_FrameIndex = 0u;
        m_Device = nullptr;
    }

    bool Dispatch(const GIReferenceDirectDispatchDesc& desc)
    {
        namespace RG = Rendering::RenderGraph;
        using namespace Engine::Renderer::GIReferenceDetail;
        if (!m_Device || !m_FrameStream || !m_FrameStream->Frame || !m_Kernel.Meta ||
            !m_Kernel.PipelineId.IsValid())
        {
            return false;
        }

        RG::RGFrame& frame = *m_FrameStream->Frame;
        frame.BeginFrame(m_FrameIndex++);

        auto paramsUpload = frame.AllocUpload<GIReferenceParamsUboGpu>();
        if (!paramsUpload.Valid())
            return false;
        *paramsUpload.Ptr = BuildGIReferenceParamsUbo(
            desc.Camera, desc.Mode, desc.Width, desc.Height, desc.LightCount, desc.SampleBase,
            desc.SamplesPerDispatch, desc.MaxBounces, desc.RussianRouletteStartBounce,
            desc.AirPointCount, desc.SeedSalt, desc.SkyIntensityScale,
            desc.TerrainClipmap.LevelCount > 0u ? &desc.TerrainClipmap : nullptr,
            desc.WaterEnabled);

        GIReferenceDispatchBindArgs bindArgs{};
        bindArgs.ParamsBuffer = paramsUpload.Buffer;
        bindArgs.ParamsOffset = paramsUpload.Offset;
        bindArgs.TlasSlot = desc.TlasSlot;
        bindArgs.InstanceBuffer = desc.InstanceBuffer;
        bindArgs.InstanceBytes = desc.InstanceBufferBytes;
        bindArgs.MaterialBuffer = desc.MaterialBuffer;
        bindArgs.MaterialBytes = desc.MaterialBufferBytes;
        bindArgs.LightBuffer = desc.LightBuffer;
        bindArgs.LightBytes = desc.LightBufferBytes;
        bindArgs.MeshGeomBuffer = desc.MeshGeometryBuffer;
        bindArgs.MeshGeomBytes = desc.MeshGeometryBufferBytes;
        bindArgs.SkyCube = desc.SkyCube;
        bindArgs.SkyCubeView = desc.SkyCubeView;
        bindArgs.SkySampler = desc.SkySampler;
        bindArgs.MapAtlas = desc.MapAtlas;
        bindArgs.MapSampler = desc.MapSampler;
        bindArgs.MapTableBuffer = desc.MapTableBuffer;
        bindArgs.MapTableBytes = desc.MapTableBytes;
        bindArgs.SkinnedRowMapBuffer = desc.SkinnedRowMapBuffer;
        bindArgs.SkinnedRowMapBytes = desc.SkinnedRowMapBytes;
        bindArgs.SkinnedGeomRowsBuffer = desc.SkinnedGeomRowsBuffer;
        bindArgs.SkinnedGeomRowsBytes = desc.SkinnedGeomRowsBytes;
        bindArgs.AccumTarget = desc.AccumTarget;
        bindArgs.AirPointInputBuffer = desc.AirPointInputBuffer;
        bindArgs.AirPointInputBytes = desc.AirPointInputBytes;
        bindArgs.AirPointAccumBuffer = desc.AirPointAccumBuffer;
        bindArgs.AirPointAccumBytes = desc.AirPointAccumBytes;
        bindArgs.ClipmapBase = desc.ClipmapBase.IsValid() ? desc.ClipmapBase : m_DummyClipmapBase;
        bindArgs.ClipmapMinMax =
            desc.ClipmapMinMax.IsValid() ? desc.ClipmapMinMax : m_DummyClipmapMinMax;
        bindArgs.ClipmapPointSampler = desc.ClipmapPointSampler.IsValid()
                                           ? desc.ClipmapPointSampler
                                           : m_DummyPointSampler;
        bindArgs.WaterPlanesBuffer =
            desc.WaterPlanesBuffer.IsValid() ? desc.WaterPlanesBuffer : m_DummyWaterPlanes;
        bindArgs.WaterPlanesBytes = desc.WaterPlanesBuffer.IsValid()
                                        ? desc.WaterPlanesBytes
                                        : sizeof(CBTTerrain::GIWaterPlaneBufferGPU);
        const Rendering::BufferHandle countersBuf =
            desc.TerrainCountersBuffer.IsValid() ? desc.TerrainCountersBuffer : m_DummyTerrainCounters;
        bindArgs.TerrainCountersBuffer = countersBuf;
        bindArgs.TerrainCountersBytes = sizeof(GIReferenceTerrainCountersGpu);
        bindArgs.Mode = desc.Mode;
        bindArgs.Width = desc.Width;
        bindArgs.Height = desc.Height;
        bindArgs.AirPointCount = desc.AirPointCount;

        const RG::RGAccelerationStructure tlasRG =
            frame.ImportAccelerationStructure("GIReference.TestTLAS", desc.TlasSlot);
        const RG::RGTexture accumRG = frame.ImportExternalTexture(
            "GIReference.TestAccum", desc.AccumTarget, Rendering::ResourceState::UnorderedAccess,
            Rendering::TextureFormat::R32G32B32A32_FLOAT, 1u, 1u);
        const RG::RGBuffer airAccumRG = frame.ImportExternalBuffer(
            "GIReference.TestAirAccum", desc.AirPointAccumBuffer, desc.AirPointAccumBytes);
        const RG::RGBuffer countersRG = frame.ImportExternalBuffer(
            "GIReference.TestTerrainCounters", countersBuf, sizeof(GIReferenceTerrainCountersGpu));

        const DeclareArgs declareArgs{tlasRG, accumRG, airAccumRG, countersRG, desc.Mode};
        const ExecArgs execArgs{bindArgs, m_Kernel.PipelineId, m_Kernel.Set0Layout,
                                m_Kernel.Meta.get(), std::make_shared<std::atomic<bool>>(false)};

        frame.AddComputePass(
            "GIReference.TestDispatch", Rendering::PassPhase::kDefault,
            [declareArgs](RG::RGPassBuilder& b) { DeclarePass(b, declareArgs); },
            [execArgs](RG::RGContext& ctx) { ExecutePass(ctx, execArgs); });

        frame.Execute();
        m_Device->WaitForIdle();
        return execArgs.Dispatched->load(std::memory_order_acquire);
    }

  private:
    struct DeclareArgs
    {
        Rendering::RenderGraph::RGAccelerationStructure TlasRG{};
        Rendering::RenderGraph::RGTexture AccumRG{};
        Rendering::RenderGraph::RGBuffer AirAccumRG{};
        Rendering::RenderGraph::RGBuffer TerrainCountersRG{};
        Engine::Renderer::GIReferenceMode Mode = Engine::Renderer::GIReferenceMode::Full;
    };

    struct ExecArgs
    {
        Engine::Renderer::GIReferenceDetail::GIReferenceDispatchBindArgs BindArgs{};
        Rendering::ComputePipelineId PipeId{};
        Rendering::DescriptorSetLayoutDesc SetLayout{};
        const Rendering::ShaderMeta* Meta = nullptr;
        std::shared_ptr<std::atomic<bool>> Dispatched;
    };

    static void DeclarePass(Rendering::RenderGraph::RGPassBuilder& builder, const DeclareArgs& args)
    {
        namespace RG = Rendering::RenderGraph;
        builder.PreventCulling();
        builder.Read(args.TlasRG);
        if (args.TerrainCountersRG.IsValid())
            builder.Write(args.TerrainCountersRG, RG::RGBufferWrite::Storage);
        if (args.Mode == Engine::Renderer::GIReferenceMode::AirPoints)
            builder.Write(args.AirAccumRG, RG::RGBufferWrite::Storage);
        else
            builder.Write(args.AccumRG, RG::RGTextureWrite::Storage);
    }

    static void ExecutePass(Rendering::RenderGraph::RGContext& ctx, const ExecArgs& args)
    {
        Rendering::IDevice* dev = ctx.GetDevice();
        Rendering::CommandList* cmd = ctx.Cmd;
        if (!dev || !cmd || !args.Meta)
            return;
        const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(args.PipeId);
        if (!pipe.IsValid())
            return;
        if (Engine::Renderer::GIReferenceDetail::BindAndDispatchGIReferenceKernel(
                *dev, *cmd, pipe, args.SetLayout, *args.Meta, args.BindArgs,
                "GIReference.TestDispatch.Set0"))
        {
            args.Dispatched->store(true, std::memory_order_release);
        }
    }
    static Rendering::TextureHandle CreateDummyArrayTexture(Rendering::IDevice& device,
                                                            Rendering::TextureFormat fmt,
                                                            const char* name)
    {
        Rendering::TextureDesc td{};
        td.width = 1u;
        td.height = 1u;
        td.depth = 1u;
        td.mipLevels = 1u;
        td.arrayLayers = 1u;
        td.sampleCount = 1u;
        td.format = static_cast<uint32_t>(fmt);
        td.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource |
                                         Rendering::TextureUsage::TransferDst);
        td.flags = Rendering::TextureCreateFlags::ForceArrayView;
        td.debugName = name;
        return device.CreateTexture(td);
    }

    bool CreateDummyTraceSceneResources()
    {
        using namespace Rendering;
        m_DummyPointSampler = m_Device->CreateSampler(SamplerDesc::PointClamp("GIReference.Test.Point"));
        if (!m_DummyPointSampler.IsValid())
            return false;

        m_DummyClipmapBase =
            CreateDummyArrayTexture(*m_Device, TextureFormat::R32G32_UINT, "GIReference.Test.DummyBase");
        m_DummyClipmapMinMax = CreateDummyArrayTexture(*m_Device, TextureFormat::R32G32_FLOAT,
                                                       "GIReference.Test.DummyMinMax");
        if (!m_DummyClipmapBase.IsValid() || !m_DummyClipmapMinMax.IsValid())
            return false;

        const std::array<uint32_t, 2> zeroBase{0u, 0u};
        const Mathematics::Vector2 emptyMinMax(CBTTerrain::kGITerrainClipmapInvalidMinH,
                                               CBTTerrain::kGITerrainClipmapInvalidMaxH);
        BufferDesc stageDesc{};
        stageDesc.size = 16u;
        stageDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc | BufferUsage::TransferDst);
        stageDesc.memoryUsage = BufferMemoryUsage::Upload;
        stageDesc.debugName = "GIReference.Test.DummyTexStage";
        const BufferHandle stage = m_Device->CreateBuffer(stageDesc);
        if (!stage.IsValid())
            return false;
        std::array<uint8_t, 16> stageBytes{};
        std::memcpy(stageBytes.data(), zeroBase.data(), sizeof(zeroBase));
        std::memcpy(stageBytes.data() + 8u, &emptyMinMax, sizeof(emptyMinMax));
        m_Device->UpdateBuffer(stage, 0u, stageBytes.size(), stageBytes.data());

        auto cmd = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin();
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
            m_DummyClipmapBase, ResourceState::Undefined, ResourceState::CopyDest));
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
            m_DummyClipmapMinMax, ResourceState::Undefined, ResourceState::CopyDest));
        cmd->CopyBufferToTextureSubresource(stage, m_DummyClipmapBase, 0u, 0u, 1u, 1u, 0u, 8u, 1u, 0u,
                                            0u, 0u, ResourceState::CopyDest);
        cmd->CopyBufferToTextureSubresource(stage, m_DummyClipmapMinMax, 0u, 0u, 1u, 1u, 8u, 8u, 1u, 0u,
                                            0u, 0u, ResourceState::CopyDest);
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
            m_DummyClipmapBase, ResourceState::CopyDest, ResourceState::ShaderResource));
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
            m_DummyClipmapMinMax, ResourceState::CopyDest, ResourceState::ShaderResource));
        cmd->End();
        m_Device->ExecuteCommandLists({cmd.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(stage);

        BufferDesc waterDesc{};
        waterDesc.size = sizeof(CBTTerrain::GIWaterPlaneBufferGPU);
        waterDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
        waterDesc.memoryUsage = BufferMemoryUsage::Upload;
        waterDesc.debugName = "GIReference.Test.DummyWater";
        m_DummyWaterPlanes = m_Device->CreateBuffer(waterDesc);
        if (!m_DummyWaterPlanes.IsValid())
            return false;
        const CBTTerrain::GIWaterPlaneBufferGPU zeroWater{};
        m_Device->UpdateBuffer(m_DummyWaterPlanes, 0u, sizeof(zeroWater), &zeroWater);

        BufferDesc counterDesc{};
        counterDesc.size = sizeof(Engine::Renderer::GIReferenceDetail::GIReferenceTerrainCountersGpu);
        counterDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc |
                                                  BufferUsage::TransferDst);
        counterDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        counterDesc.debugName = "GIReference.Test.DummyTerrainCounters";
        m_DummyTerrainCounters = m_Device->CreateBuffer(counterDesc);
        if (!m_DummyTerrainCounters.IsValid())
            return false;
        auto zeroCmd = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        zeroCmd->Begin();
        zeroCmd->FillBuffer(m_DummyTerrainCounters, 0u, counterDesc.size, 0u);
        zeroCmd->End();
        m_Device->ExecuteCommandLists({zeroCmd.get()});
        m_Device->WaitForIdle();
        return true;
    }

    void DestroyDummyTraceSceneResources()
    {
        if (!m_Device)
            return;
        if (m_DummyTerrainCounters.IsValid())
            m_Device->DestroyBuffer(m_DummyTerrainCounters);
        if (m_DummyWaterPlanes.IsValid())
            m_Device->DestroyBuffer(m_DummyWaterPlanes);
        if (m_DummyClipmapBase.IsValid())
            m_Device->DestroyTexture(m_DummyClipmapBase);
        if (m_DummyClipmapMinMax.IsValid())
            m_Device->DestroyTexture(m_DummyClipmapMinMax);
        if (m_DummyPointSampler.IsValid())
            m_Device->DestroySampler(m_DummyPointSampler);
        m_DummyTerrainCounters = {};
        m_DummyWaterPlanes = {};
        m_DummyClipmapBase = {};
        m_DummyClipmapMinMax = {};
        m_DummyPointSampler = {};
    }

    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::DDGIComputeKernel m_Kernel{};
    std::unique_ptr<Rendering::RenderGraph::RGWindowFrame> m_FrameStream;
    uint64_t m_FrameIndex = 0u;
    Rendering::SamplerHandle m_DummyPointSampler{};
    Rendering::TextureHandle m_DummyClipmapBase{};
    Rendering::TextureHandle m_DummyClipmapMinMax{};
    Rendering::BufferHandle m_DummyWaterPlanes{};
    Rendering::BufferHandle m_DummyTerrainCounters{};
};

}  // namespace GameEngine::Tests
