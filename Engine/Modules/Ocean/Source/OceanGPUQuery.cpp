#include "Ocean/OceanGPUQuery.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanShader/OceanShaderProgram.h"
#include "Rendering/Materials/Shader/ShaderLayoutShape.h"
#include "OceanQuerySector.h"
#include "OceanShader/OceanShaderDirectory.h"

#include "Logger/Logger.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>

namespace GameEngine::Ocean
{
namespace fs = std::filesystem;
using namespace ::GameEngine::Rendering;

bool OceanGPUQuery::Initialize(IDevice* device)
{
    if (m_Ready)
        return true;
    if (!device)
        return false;
    m_Device = device;
    const fs::path shaderDirectory = OceanShaderDirectory("ocean_gpu_query.comp");
    if (shaderDirectory.empty())
        return false;

    ShaderProgramCompileRequest request{};
    request.debugName = "ocean_gpu_query";
    request.baseDirectory = shaderDirectory;
    request.cacheRoot = fs::path(".Cache") / "Shaders";
    request.includeDirs = {shaderDirectory.parent_path()};
    request.stages = {{"cs", "ocean_gpu_query.comp", "main", {}}};
    ShaderProgramCompileResult result{};
    std::string error;
    if (!LoadOceanShaderProgram(request, device->PreferredShaderSource(), result, &error))
    {
        Logger::Log::Warning("OceanGPUQuery: compile failed: {}", error);
        return false;
    }
    auto stage = result.stageBytes.find("cs");
    if (stage == result.stageBytes.end() || stage->second.empty())
        return false;
    auto shaderBytes = std::make_shared<const std::vector<uint8_t>>(std::move(stage->second));

    m_Layout.debugName = "OceanGPUQuery_Set0";
    auto binding = [&](uint32 index, DescriptorType type) {
        DescriptorBinding desc{};
        desc.binding = index;
        desc.type = type;
        desc.count = 1u;
        desc.shaderStages = kShaderStageCompute;
        m_Layout.bindings.push_back(desc);
    };
    binding(0u, DescriptorType::UniformBuffer);
    binding(1u, DescriptorType::CombinedImageSampler);
    binding(2u, DescriptorType::CombinedImageSampler);
    binding(3u, DescriptorType::StorageBuffer);

    ComputePipelineDesc pipeline{};
    pipeline.ComputeShader = shaderBytes;
    Rendering::ApplyMetaImageShapeToLayout(result.meta, m_Layout);
    pipeline.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(m_Layout));
    pipeline.DebugName = "OceanGPUQuery";
    m_Pipeline = device->InternComputePipeline(pipeline);
    if (!m_Pipeline.IsValid())
        return false;

    // The dispatch writes results straight into the slot as a storage UAV, and
    // the CPU reads them back — Readback asks VMA for a host-cached type, which
    // is what the CPU-side copy wants.
    BufferDesc output{};
    output.size = sizeof(ResultGPU) * kMaxOceanGPUQueryPointsPerDispatch;
    output.usage = static_cast<uint32>(BufferUsage::Storage) |
                   static_cast<uint32>(BufferUsage::TransferDst);
    output.memoryUsage = BufferMemoryUsage::Readback;
    output.flags = BufferCreateFlags::PersistentlyMapped;
    output.debugName = "Ocean_GPUQuery_Readback";
    const uint32 ringCount = std::max(device->GetFramesInFlight(), 1u) + 2u;
    if (!m_Readback.Init(device, output, ringCount))
        return false;
    m_Ready = true;
    return true;
}

OceanGPUQueryToken OceanGPUQuery::Enqueue(const Mathematics::WorldPosition* points, uint32 count,
                                          float32 minimumSpatialLength)
{
    if (!points || count == 0u || count > kMaxOceanGPUQueryPointsPerDispatch)
        return 0u;
    OceanGPUQueryToken token = m_NextToken.fetch_add(1u, std::memory_order_relaxed);
    if (token == 0u)
        token = m_NextToken.fetch_add(1u, std::memory_order_relaxed);
    Request request{};
    request.Token = token;
    request.MinimumSpatialLength = std::max(minimumSpatialLength, 0.0f);
    request.Points.assign(points, points + count);
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Pending.push_back(std::move(request));
    m_Awaited.try_emplace(token);
    return token;
}

bool OceanGPUQuery::HasPending() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return !m_Pending.empty();
}

bool OceanGPUQuery::PrepareNext(const OceanParamsGPU& ocean,
                                const OceanCascadeLayoutGPU& combinedLayout,
                                const OceanAnchor& combinedAnchor,
                                bool combinedAvailable)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Pending.empty())
        return false;
    m_Active = std::move(m_Pending.front());
    m_Pending.pop_front();
    m_Active.PolledFrames = m_PolledFrames;
    m_Params = {};
    m_Params.PointCount = static_cast<uint32>(m_Active.Points.size());
    m_Params.FFTCascadeCount = ocean.FFTCascadeCount;
    m_Params.CombinedAvailable = combinedAvailable ? 1u : 0u;
    m_Params.SeaLevel = ocean.SeaLevel;
    m_Params.Weight = ocean.Weight;
    m_Params.MaxHorizontal = ocean.MaxHorizontalDisplacement;
    m_Params.MaxVertical = ocean.MaxVerticalDisplacement;
    m_Params.MinimumSpatialLength = m_Active.MinimumSpatialLength;
    // A point's result does not depend on the other points of its request: its pattern offset comes from its
    // own sector, and the combined layout is read in the sector of the layout's own origin, near every point
    // that the layout covers. With no combined layout the reference is the first point's sector. A sector
    // step is exact in 32 bits up to 2^24 sectors from the reference.
    const bool readsCombined = combinedAvailable && combinedLayout.LodCount > 0u;
    const Mathematics::Vector4& layoutOrigin = combinedLayout.CascadeOriginScale[0];
    const OceanQuerySectorPoint reference =
        readsCombined ? SplitOceanQueryPoint(OceanAnchorPointToWorld(
                            combinedAnchor, Mathematics::Vector3(layoutOrigin[0], 0.0f, layoutOrigin[1])))
                      : SplitOceanQueryPoint(m_Active.Points[0]);
    m_Params.PatternOffsetX = OceanFFTPatternOffset(reference.SectorOriginX);
    m_Params.PatternOffsetZ = OceanFFTPatternOffset(reference.SectorOriginZ);
    // The combined layout moves from its anchor into the reference sector's frame by the exact sector step.
    const OceanAnchor referenceFrame{
        static_cast<int32>(reference.SectorOriginX / Mathematics::kWorldSectorSize),
        static_cast<int32>(reference.SectorOriginZ / Mathematics::kWorldSectorSize)};
    m_Params.CombinedCascade = combinedLayout;
    for (uint32 lod = 0u; lod < std::min(combinedLayout.LodCount, kMaxOceanLodCascades); ++lod)
    {
        Mathematics::Vector4& layer = m_Params.CombinedCascade.CascadeOriginScale[lod];
        const Mathematics::Vector3 origin =
            OceanPointInAnchor(Mathematics::Vector3(layer[0], 0.0f, layer[1]), combinedAnchor, referenceFrame);
        layer[0] = origin.x;
        layer[1] = origin.z;
    }
    for (uint32 i = 0u; i < m_Params.PointCount; ++i)
    {
        const OceanQuerySectorPoint point = SplitOceanQueryPoint(m_Active.Points[i]);
        m_Params.Points[i][0] = point.LocalX;
        m_Params.Points[i][1] = point.LocalZ;
        m_Params.Points[i][2] =
            static_cast<float32>((point.SectorOriginX - reference.SectorOriginX) / Mathematics::kWorldSectorSize);
        m_Params.Points[i][3] =
            static_cast<float32>((point.SectorOriginZ - reference.SectorOriginZ) / Mathematics::kWorldSectorSize);
    }
    return true;
}

void OceanGPUQuery::SetFrameInputs(TextureHandle fft, SamplerHandle fftSampler,
                                   TextureHandle combined, SamplerHandle combinedSampler)
{
    m_FFT = fft;
    m_FFTSampler = fftSampler;
    m_Combined = combined;
    m_CombinedSampler = combinedSampler;
}

void OceanGPUQuery::RecordDispatch(IDevice* device, CommandList* commandList,
                                   const RenderGraph::RGFrame& frame,
                                   BufferHandle paramsBuffer, uint64 paramsOffset)
{
    if (!m_Ready || !device || !commandList || !paramsBuffer.IsValid() ||
        !m_FFT.IsValid() || !m_FFTSampler.IsValid() || m_Active.Token == 0u)
        return;
    const PipelineHandle pipeline = device->GetOrCreateComputePipeline(m_Pipeline);
    if (!pipeline)
        return;
    const uint32 pointCount = static_cast<uint32>(m_Active.Points.size());
    ReadbackMeta metadata{};
    metadata.Token = m_Active.Token;
    for (const Mathematics::WorldPosition& point : m_Active.Points)
        metadata.Points.PushBack(point);
    metadata.PolledFrames = m_Active.PolledFrames;
    const BufferHandle output = m_Readback.BeginWrite(frame, metadata);
    if (!output.IsValid())
        return;

    commandList->SetPipeline(pipeline);
    DescriptorSetDesc setDesc{};
    setDesc.layout = m_Layout;
    setDesc.transient = true;
    setDesc.debugName = "OceanGPUQuery_DS";
    const DescriptorSetHandle set = device->CreateDescriptorSet(setDesc);
    device->UpdateBufferBinding(set, 0u, paramsBuffer, paramsOffset,
                                sizeof(OceanGPUQueryParamsGPU));
    device->UpdateCombinedImageSamplerBinding(set, 1u, m_FFT, m_FFTSampler);
    device->UpdateCombinedImageSamplerBinding(
        set, 2u, m_Combined.IsValid() ? m_Combined : m_FFT,
        m_CombinedSampler.IsValid() ? m_CombinedSampler : m_FFTSampler);
    device->UpdateStorageBufferBinding(set, 3u, output, 0u,
                                       sizeof(ResultGPU) * kMaxOceanGPUQueryPointsPerDispatch);
    commandList->BindDescriptorSet(0u, set, pipeline);
    commandList->Dispatch((pointCount + 63u) / 64u, 1u, 1u);

    // No-op unless the backend keeps the mappable slot in a second allocation
    // (RGReadbackRing::RecordResolve).
    m_Readback.RecordResolve(commandList, output);

    m_Active = {};
}

void OceanGPUQuery::PollCompleted(IDevice* device)
{
    if (!m_Ready || !device)
        return;
    CountPoll();
    ReadbackMeta metadata{};
    const auto* mapped = static_cast<const ResultGPU*>(
        m_Readback.MapNewestReady(device, &metadata));
    if (!mapped || metadata.Token == 0u || metadata.Points.Empty())
        return;
    std::vector<OceanSurfaceSample> samples(metadata.Points.Size());
    for (size_t i = 0u; i < samples.size(); ++i)
    {
        OceanSurfaceSample& sample = samples[i];
        sample.Valid = true;
        sample.Source = OceanQuerySource::GPUQuery;
        // The shader returns X and Z relative to the point's own sector.
        sample.PositionWS = ComposeOceanQueryPosition(SplitOceanQueryPoint(metadata.Points[i]), mapped[i].Position.x,
                                                      mapped[i].Position.y, mapped[i].Position.z);
        sample.NormalWS = Mathematics::Vector3(mapped[i].Normal.x, mapped[i].Normal.y, mapped[i].Normal.z);
        sample.DisplacementWS =
            Mathematics::Vector3(mapped[i].Displacement.x, mapped[i].Displacement.y, mapped[i].Displacement.z);
        sample.Height = mapped[i].Position.y;
    }
    m_Readback.Unmap(device);
    StoreResult(metadata.Token, metadata.PolledFrames, std::move(samples));
}

void OceanGPUQuery::MarkProviderUpdate()
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_UpdatedSincePoll = true;
}

void OceanGPUQuery::CountPoll()
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_UpdatedSincePoll)
        return;
    m_UpdatedSincePoll = false;
    ++m_PolledFrames;
}

void OceanGPUQuery::StoreResult(OceanGPUQueryToken token, uint64 polledFramesAtDispatch,
                                std::vector<OceanSurfaceSample> samples)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    // A poll of another window can return a dispatch before the next update. That return counts one frame, the fewest
    // that a prediction uses, so 0 stays the mark of no return.
    const uint64 returnFrames = std::max(m_PolledFrames - polledFramesAtDispatch, uint64{1u});
    if (m_FewestReturnFrames == 0u || returnFrames < m_FewestReturnFrames)
        m_FewestReturnFrames = returnFrames;
    const auto awaited = m_Awaited.find(token);
    if (awaited == m_Awaited.end())
        return;
    awaited->second.Samples = std::move(samples);
    awaited->second.Returned = true;
}

bool OceanGPUQuery::TryTake(OceanGPUQueryToken token, std::vector<OceanSurfaceSample>& out)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const auto awaited = m_Awaited.find(token);
    if (awaited == m_Awaited.end() || !awaited->second.Returned)
        return false;
    out = std::move(awaited->second.Samples);
    m_Awaited.erase(awaited);
    return true;
}

void OceanGPUQuery::Cancel(OceanGPUQueryToken token)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Awaited.erase(token) == 0u)
        return;
    const auto waiting = std::find_if(m_Pending.begin(), m_Pending.end(),
                                      [token](const Request& request) { return request.Token == token; });
    if (waiting != m_Pending.end())
        m_Pending.erase(waiting);
}

uint64 OceanGPUQuery::PredictRoundTripFrames() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Pending.size() + std::max(m_FewestReturnFrames, uint64{1u}) + 1u;
}

} // namespace GameEngine::Ocean
