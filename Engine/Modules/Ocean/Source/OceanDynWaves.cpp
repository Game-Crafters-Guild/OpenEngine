#include "Ocean/OceanDynWaves.h"
#include "Mathematics/Interpolation.h"
#include "Ocean/OceanShader/OceanShaderProgram.h"
#include "Rendering/Materials/Shader/ShaderLayoutShape.h"
#include "OceanShader/OceanShaderDirectory.h"

#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <vector>

namespace GameEngine::Ocean
{

namespace fs = std::filesystem;
using namespace ::GameEngine::Rendering;

namespace
{

} // anonymous namespace

bool OceanDynWaves::Initialize(IDevice* device)
{
    // The cascade bakes into a narrow storage format, which this backend's
    // storage-image list does not include; the texture would be refused at
    // creation and its invalid handle would poison every submit that binds
    // it. Declining here keeps the surface: the caller already degrades.
    if (device && !device->GetCapabilities().supportsNarrowStorageFormats)
        return false;
    if (m_Ready)
        return true;
    if (!device)
        return false;
    m_Device = device;

    // RG16F (height, velocity) cascade — ping-pong pair.
    if (!m_State[0].Initialize(device, kDynResolution, kDynLodCount, TextureFormat::R16G16_FLOAT,
                               kDynBaseScale, "Ocean_DynWaves_A") ||
        !m_State[1].Initialize(device, kDynResolution, kDynLodCount, TextureFormat::R16G16_FLOAT,
                               kDynBaseScale, "Ocean_DynWaves_B"))
    {
        Logger::Log::Warning("OceanDynWaves: cascade allocation failed");
        return false;
    }
    m_Resolution = m_State[0].GetResolution();
    m_LodCount = m_State[0].GetLodCount();

    m_Sampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("Ocean_DynWaves_Sampler"));
    if (!m_Sampler.IsValid())
        return false;

    const fs::path shaderDir = OceanShaderDirectory("ocean_dynwaves_sim.comp");
    if (shaderDir.empty())
    {
        Logger::Log::Error("OceanDynWaves: ocean_dynwaves_sim.comp not found");
        return false;
    }
    const fs::path includeDir = shaderDir.parent_path(); // Assets/Shaders, for "Ocean/..." includes
    const fs::path cacheRoot = fs::path(".Cache") / "Shaders";

    ShaderProgramCompileRequest req{};
    req.debugName = "ocean_dynwaves_sim";
    req.baseDirectory = shaderDir;
    req.cacheRoot = cacheRoot;
    req.includeDirs = {includeDir};
    req.stages = {{"cs", "ocean_dynwaves_sim.comp", "main", {}}};

    ShaderProgramCompileResult result{};
    std::string err;
    if (!LoadOceanShaderProgram(req, device->PreferredShaderSource(), result, &err))
    {
        Logger::Log::Error("OceanDynWaves: compile failed: {}", err);
        return false;
    }
    auto it = result.stageBytes.find("cs");
    if (it == result.stageBytes.end() || it->second.empty())
    {
        Logger::Log::Error("OceanDynWaves: no SPIR-V");
        return false;
    }
    auto shaderBytes = std::make_shared<const std::vector<uint8_t>>(std::move(it->second));

    // Layout: UBO(0), prev-state sampler(1), output-state storage image(2),
    // seabed-depth sampler(3) for shallow-water attenuation.
    m_SetDesc = {};
    m_SetDesc.transient = true;
    m_SetDesc.debugName = "OceanDynWaves_DS";
    auto& layout = m_SetDesc.layout;
    layout.debugName = "OceanDynWaves_Set0";
    auto addBinding = [&](uint32 binding, DescriptorType type) {
        DescriptorBinding b{};
        b.binding = binding;
        b.type = type;
        b.count = 1;
        b.shaderStages = kShaderStageCompute;
        layout.bindings.push_back(b);
    };
    addBinding(0, DescriptorType::UniformBuffer);
    addBinding(1, DescriptorType::CombinedImageSampler);
    addBinding(2, DescriptorType::StorageImage);
    addBinding(3, DescriptorType::CombinedImageSampler);

    ComputePipelineDesc cd{};
    cd.ComputeShader = shaderBytes;
    Rendering::ApplyMetaImageShapeToLayout(result.meta, layout);
    cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
    cd.DebugName = "OceanDynWaves";
    m_Pipe = m_Device->InternComputePipeline(cd);
    if (!m_Pipe.IsValid())
        return false;

    m_Ready = true;
    Logger::Log::Info("OceanDynWaves: ready ({}x{} x{} LODs)", m_Resolution, m_Resolution, m_LodCount);
    return true;
}

TextureHandle OceanDynWaves::GetTexture() const
{
    return m_State[m_WriteIndex].GetTexture();
}

const OceanCascadeLayoutGPU& OceanDynWaves::GetLayout() const
{
    return m_State[m_WriteIndex].GetLayout();
}

OceanCascadeLayoutGPU OceanDynWaves::LayoutInAnchor(const OceanAnchor& anchor) const
{
    return m_State[m_WriteIndex].LayoutInAnchor(anchor);
}

RenderGraph::RGTexture OceanDynWaves::ImportWriteRG(RenderGraph::RGFrame& frame) const
{
    return m_State[m_WriteIndex].ImportRG(frame);
}

RenderGraph::RGTexture OceanDynWaves::ImportPrevRG(RenderGraph::RGFrame& frame) const
{
    return m_State[m_WriteIndex ^ 1u].ImportRG(frame);
}

RenderGraph::RGTexture OceanDynWaves::ImportWriteRG(RenderGraph::RGFrame& frame,
                                                    uint32 writeIndex) const
{
    return m_State[writeIndex & 1u].ImportRG(frame);
}

RenderGraph::RGTexture OceanDynWaves::ImportPrevRG(RenderGraph::RGFrame& frame,
                                                   uint32 writeIndex) const
{
    return m_State[(writeIndex & 1u) ^ 1u].ImportRG(frame);
}

void OceanDynWaves::BeginFrame(const OceanSnapEye& eye)
{
    // Flip first so the write target is fixed for the whole frame (binding +
    // dispatch agree); the previous write becomes this frame's wave-equation read.
    m_WriteIndex ^= 1u;
    m_State[m_WriteIndex].SnapToCamera(eye);
}

uint32 OceanDynWaves::BeginSubstep(const OceanSnapEye& eye)
{
    BeginFrame(eye);
    return m_WriteIndex;
}

void OceanDynWaves::ConfigureSimulation(float32 frequency, uint32 maximumSubsteps,
                                        float32 damping, float32 courantNumber,
                                        float32 gravity, float32 shallowAttenuation,
                                        float32 horizontalDisplacement,
                                        float32 displacementClamp, uint32 minimumCascade,
                                        uint32 maximumCascade)
{
    m_UseFixedStep = true;
    m_SimulationFrequency = std::max(frequency, 1.0f);
    m_MaximumSubsteps = std::clamp(maximumSubsteps, 1u, 16u);
    m_Params.Damping = std::max(damping, 0.0f);
    m_Params.CourantNumber = std::clamp(courantNumber, 0.01f, 1.0f);
    m_Params.Gravity = std::max(gravity, 0.01f);
    m_Params.ShallowAttenuation = Math::Clamp01(shallowAttenuation);
    m_Params.HorizontalDisplacement = std::max(horizontalDisplacement, 0.0f);
    m_Params.DisplacementClamp = std::max(displacementClamp, 0.01f);
    m_Params.MinimumCascade = std::min(minimumCascade, kMaxOceanLodCascades - 1u);
    m_Params.MaximumCascade = std::clamp(maximumCascade, m_Params.MinimumCascade,
                                         kMaxOceanLodCascades - 1u);
}

void OceanDynWaves::ClearSimulationConfiguration()
{
    m_UseFixedStep = false;
    m_TimeAccumulator = 0.0f;
    m_Params.CourantNumber = 0.7f;
    m_Params.Gravity = 9.81f;
    m_Params.ShallowAttenuation = 1.0f;
    m_Params.HorizontalDisplacement = 0.0f;
    m_Params.DisplacementClamp = 4.0f;
    m_Params.MinimumCascade = 0u;
    m_Params.MaximumCascade = kMaxOceanLodCascades - 1u;
}

void OceanDynWaves::SetShallowWaterInputs(TextureHandle seabedDepth,
                                          SamplerHandle seabedSampler, bool available)
{
    m_SeabedDepth = seabedDepth;
    m_SeabedSampler = seabedSampler;
    m_Params.SeabedDepthAvailable =
        available && seabedDepth.IsValid() && seabedSampler.IsValid() ? 1u : 0u;
}

void OceanDynWaves::SetFrameInputs(const OceanWaveImpulseGPU* impulses, uint32 count,
                                   float waveSpeed, float damping, float deltaTime,
                                   uint32 bodyPushes, const OceanAnchor& anchor)
{
    for (uint32 i = 0u; i < m_PendingImpulseCount; ++i)
    {
        Mathematics::Vector4& center = m_Params.Impulses[i].CenterRadiusAmp;
        const Mathematics::Vector3 moved =
            OceanPointInAnchor(Mathematics::Vector3(center[0], 0.0f, center[1]), m_ImpulseAnchor, anchor);
        center[0] = moved.x;
        center[1] = moved.z;
    }
    m_ImpulseAnchor = anchor;

    const uint32 n = std::min(count, kMaxOceanWaveImpulses);
    if (n > 0)
        m_SimulatedSecondsSinceImpulse = 0.0f;
    else if (deltaTime > 0.0f && m_SimulatedSecondsSinceImpulse < kQuiescentSeconds)
        m_SimulatedSecondsSinceImpulse =
            std::min(kQuiescentSeconds, m_SimulatedSecondsSinceImpulse + deltaTime);
    if (impulses && n > 0)
    {
        // The list of a frame that ran no fixed step waits for the next step: its pushes of bodies stay, and the
        // rest stays until a newer frame has some of its own. When the list is full, the oldest pushes go.
        const bool waiting = m_UseFixedStep && m_PendingSubsteps == 0u;
        const uint32 waitingPushes = waiting ? m_PendingBodyPushes : 0u;
        const uint32 waitingOthers = waiting ? m_PendingImpulseCount - m_PendingBodyPushes : 0u;
        const uint32 newPushes = std::min(bodyPushes, n);
        const uint32 newOthers = n - newPushes;
        const uint32 others = newOthers > 0u ? newOthers : waitingOthers;
        const uint32 pushes = std::min(waitingPushes + newPushes, kMaxOceanWaveImpulses - others);
        const uint32 dropped = waitingPushes + newPushes - pushes;
        const uint32 droppedWaiting = std::min(dropped, waitingPushes);
        const uint32 droppedNew = dropped - droppedWaiting;
        const auto bytes = [](uint32 impulseCount) { return impulseCount * sizeof(OceanWaveImpulseGPU); };
        std::memmove(m_Params.Impulses + others, m_Params.Impulses + waitingOthers + droppedWaiting,
                     bytes(waitingPushes - droppedWaiting));
        std::memcpy(m_Params.Impulses, impulses, bytes(newOthers));
        std::memcpy(m_Params.Impulses + others + (waitingPushes - droppedWaiting), impulses + newOthers + droppedNew,
                    bytes(newPushes - droppedNew));
        m_PendingBodyPushes = pushes;
        m_PendingImpulseCount = others + pushes;
    }
    m_Params.WaveSpeed = waveSpeed;
    if (!m_UseFixedStep)
        m_Params.Damping = damping;

    if (m_UseFixedStep)
    {
        if (IsQuiescent() && n == 0u)
            m_TimeAccumulator = 0.0f;
        else
            m_TimeAccumulator += std::max(deltaTime, 0.0f);
        const float32 fixedDelta = 1.0f / m_SimulationFrequency;
        const uint32 available = static_cast<uint32>(
            std::floor((m_TimeAccumulator + 1e-6f) / fixedDelta));
        m_PendingSubsteps = std::min(available, m_MaximumSubsteps);
        m_SubstepDelta = fixedDelta;
        m_TimeAccumulator = std::max(
            0.0f, m_TimeAccumulator - static_cast<float32>(m_PendingSubsteps) * fixedDelta);
        // Avoid an unbounded catch-up tail after a hitch or debugger pause.
        m_TimeAccumulator = std::min(m_TimeAccumulator,
                                     fixedDelta * static_cast<float32>(m_MaximumSubsteps));
    }
    else
    {
        m_PendingSubsteps = (deltaTime > 0.0f || n > 0u) ? 1u : 0u;
        m_SubstepDelta = std::max(deltaTime, 0.0f);
    }
}

void OceanDynWaves::FillParams(OceanDynWavesParamsGPU& out)
{
    m_Params.Resolution = m_Resolution;
    m_Params.LodCount = m_LodCount;
    // The write target's layout drives the dispatch. The previous target keeps the
    // layout it was written with, moved into the write target's anchor, so the shader
    // can reproject history by world XZ instead of by same-UV.
    m_Params.Cascade = m_State[m_WriteIndex].GetLayout();
    m_Params.PrevCascade = m_State[m_WriteIndex ^ 1u].LayoutInAnchor(m_State[m_WriteIndex].GetAnchor());
    out = m_Params;
}

void OceanDynWaves::FillParams(OceanDynWavesParamsGPU& out, uint32 writeIndex,
                               uint32 substepIndex) const
{
    out = m_Params;
    out.Resolution = m_Resolution;
    out.LodCount = m_LodCount;
    out.DeltaTime = m_SubstepDelta;
    out.ImpulseCount = substepIndex == 0u ? m_PendingImpulseCount : 0u;
    out.Cascade = m_State[writeIndex & 1u].GetLayout();
    out.PrevCascade = m_State[(writeIndex & 1u) ^ 1u].LayoutInAnchor(m_State[writeIndex & 1u].GetAnchor());
}

void OceanDynWaves::FinishSubsteps()
{
    m_PendingSubsteps = 0u;
    m_PendingImpulseCount = 0u;
    m_PendingBodyPushes = 0u;
    m_Params.ImpulseCount = 0u;
}

void OceanDynWaves::RecordDispatch(IDevice* device, CommandList* cl,
                                   BufferHandle paramsBuffer, uint64 paramsOffset)
{
    RecordDispatch(device, cl, paramsBuffer, paramsOffset, m_WriteIndex);
}

void OceanDynWaves::RecordDispatch(IDevice* device, CommandList* cl,
                                   BufferHandle paramsBuffer, uint64 paramsOffset,
                                   uint32 writeIndex)
{
    if (!m_Ready || !cl || !device || !paramsBuffer.IsValid())
        return;

    writeIndex &= 1u;
    const uint32 readIndex = writeIndex ^ 1u;
    const TextureHandle prevState = m_State[readIndex].GetTexture();
    const TextureHandle nextState = m_State[writeIndex].GetTexture();
    const uint32 layers = m_LodCount;

    PipelineHandle pipe = device->GetOrCreateComputePipeline(m_Pipe);
    if (!pipe)
        return;

    // Sync is graph-derived: the pass declares Read(prev) + Write(next), the
    // first declared reader (the query pass / surface span) restores
    // ShaderReadOnly, and MarkOutput covers reader-less frames. On the first
    // dispatch both arrays were created in ShaderResource (initialState) and the
    // read target samples zeroed (calm-water) contents — no clear needed.
    cl->SetPipeline(pipe);

    DescriptorSetHandle ds = device->CreateDescriptorSet(m_SetDesc);

    device->UpdateBufferBinding(ds, 0, paramsBuffer, paramsOffset, sizeof(OceanDynWavesParamsGPU));
    device->UpdateCombinedImageSamplerBinding(ds, 1, prevState, m_Sampler);
    device->UpdateStorageImageBinding(ds, 2, nextState);
    const TextureHandle seabed = m_SeabedDepth.IsValid() ? m_SeabedDepth : prevState;
    const SamplerHandle seabedSampler = m_SeabedSampler.IsValid() ? m_SeabedSampler : m_Sampler;
    device->UpdateCombinedImageSamplerBinding(ds, 3, seabed, seabedSampler);

    cl->BindDescriptorSet(0, ds, pipe);

    const uint32 g8 = (m_Resolution + 7u) / 8u;
    cl->Dispatch(g8, g8, layers);
}

} // namespace GameEngine::Ocean
