#include "MetalDevice.h"

#include "MetalAccelerationStructures.h"
#include "MetalCommandList.h"
#include "MetalHdrOutput.h"
#include "MetalIndirectCount/MetalIndirectCountResources.h"
#include "MetalLayerBridge.h"
#include "MetalQueryPool.h"
#include "MetalSwapchain.h"

#include "Logger/Logger.h"
#include "Platform/Environment.h"
#include "Rendering/Core/RendererProfile.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"

#include <algorithm>
#include <utility>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>
#include <format>

namespace GameEngine
{
namespace Rendering
{

namespace
{
MTL::ResidencySet* NewAddressSet(MTL::Device* device)
{
    MTL::ResidencySetDescriptor* desc = MTL::ResidencySetDescriptor::alloc()->init();
    NS::Error* error = nullptr;
    MTL::ResidencySet* set = device->newResidencySet(desc, &error);
    desc->release();
    if (set == nullptr)
    {
        Logger::Log::Error("MetalDevice: cannot create a device address residency set: {}",
                           error != nullptr ? error->localizedDescription()->utf8String() : "unknown error");
    }
    return set;
}

// GE_FRAME_TRACE: log each frame's waits and each command buffer enqueued between frames.
bool IsFrameTraceEnabled()
{
    static const bool kEnabled = Platform::EnvironmentSwitchEnabled("GE_FRAME_TRACE", false);
    return kEnabled;
}

// The callers above TrackFrameCommandBuffer as image+offset (atos resolves it) and the nearest
// exported symbol, so the trace names the code that enqueued a buffer.
std::string DescribeEnqueueCallers()
{
    void* frames[6] = {};
    const int count = backtrace(frames, 6);
    std::string callers;
    for (int i = 1; i < count; ++i)
    {
        Dl_info info{};
        if (dladdr(frames[i], &info) == 0 || info.dli_fname == nullptr)
        {
            continue;
        }
        const char* image = std::strrchr(info.dli_fname, '/');
        callers += std::format("{}{}+{:#x}({})", callers.empty() ? "" : " < ", image != nullptr ? image + 1 : info.dli_fname,
                               reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(info.dli_fbase),
                               info.dli_sname != nullptr ? info.dli_sname : "?");
    }
    return callers;
}
} // namespace

MetalDevice::MetalDevice() = default;

MetalDevice::~MetalDevice()
{
    Shutdown();
}

bool MetalDevice::Initialize(const DeviceDesc& desc)
{
    if (m_Initialized)
    {
        return true;
    }
    m_Desc = desc;
    // The EDR decision needs the window's screen, which exists only once a
    // window target does; SetActiveWindowTarget applies this request through
    // SetHdrOutputMode on the first activation.
    m_StartupHdrRequest = MetalStartupHdrRequest(desc);

    m_Device = MTL::CreateSystemDefaultDevice();
    if (m_Device == nullptr)
    {
        Logger::Log::Error("MetalDevice: MTLCreateSystemDefaultDevice returned null");
        return false;
    }

    m_GraphicsQueue = m_Device->newCommandQueue();
    m_ComputeQueue = m_Device->newCommandQueue();
    m_TransferQueue = m_Device->newCommandQueue();
    if (m_GraphicsQueue == nullptr || m_ComputeQueue == nullptr || m_TransferQueue == nullptr)
    {
        Logger::Log::Error("MetalDevice: failed to create command queues");
        Shutdown();
        return false;
    }
    m_GraphicsQueue->setLabel(NS::String::string("GE Graphics Queue", NS::UTF8StringEncoding));
    m_ComputeQueue->setLabel(NS::String::string("GE Compute Queue", NS::UTF8StringEncoding));
    m_TransferQueue->setLabel(NS::String::string("GE Transfer Queue", NS::UTF8StringEncoding));

    // Starts at the last value of an earlier Initialize: Shutdown drained that work, so its tokens read complete.
    m_GraphicsTimeline = CreateTimelineSemaphore(m_GraphicsSubmitQueue.LastTimelineValue());
    MTL::SharedEvent* graphicsTimeline = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
        if (const MetalSemaphore* sem = m_Semaphores.Get(ToGeneric(m_GraphicsTimeline)))
        {
            graphicsTimeline = sem->event;
        }
    }
    if (graphicsTimeline == nullptr)
    {
        Logger::Log::Error("MetalDevice: failed to create the graphics timeline event");
        Shutdown();
        return false;
    }
    m_GraphicsSubmitQueue.Start(m_GraphicsQueue, graphicsTimeline);
    m_ComputeSubmitQueue.Start(m_ComputeQueue);
    m_TransferSubmitQueue.Start(m_TransferQueue);

    // Without both a set and a fence, each encoder declares the address buffers with useResources.
    if (Platform::EnvironmentSwitchEnabled("GE_METAL_RESIDENCY_SET", true))
    {
        MTL::ResidencySet* set = NewAddressSet(m_Device);
        MTL::Fence* fence = m_Device->newFence();
        if (set != nullptr && fence != nullptr)
        {
            m_BdaResidencySet = set;
            m_GpuDrivenFence = fence;
            m_GpuDrivenFence->setLabel(NS::String::string("GE BDA Compute->Draw Fence", NS::UTF8StringEncoding));
            m_AddressSetUnpublished = true;
            m_UseResidencySet = true;
            Logger::Log::Info("MetalDevice: residency-set + fence path enabled (GE_METAL_RESIDENCY_SET)");
        }
        else
        {
            if (set != nullptr) set->release();
            if (fence != nullptr) fence->release();
            Logger::Log::Warning("MetalDevice: GE_METAL_RESIDENCY_SET requested but residency sets are unavailable; using useResources path");
        }
    }

    m_IndirectCountResources = std::make_shared<MetalIndirectCountResources>(m_Device);
    if (!m_IndirectCountResources->Initialize())
    {
        m_IndirectCountResources.reset();
    }

    m_FrameSemaphore = dispatch_semaphore_create(kFramesQueuedOnGpu);

    m_QueryPool = std::make_unique<MetalQueryPool>(m_Device);
    if (!m_QueryPool->Initialize())
    {
        m_QueryPool.reset();
    }

    // Honest milestone-1 capabilities: GPU-driven features arrive in later
    // milestones; the engine gates on these flags.
    m_Capabilities = {};
    // Bindless: the engine's texture/sampler arrays map onto Tier2 argument
    // buffers (all Apple Silicon); descriptor writes are raw 8-byte slot
    // stores, so update-after-bind semantics hold trivially.
    m_Capabilities.supportsBindlessResources = true;
    m_Capabilities.maxBindlessTextures = 16384;
    m_Capabilities.maxBindlessBuffers = 16384;
    // Each command buffer binds a residency set for buffers read through GPU addresses.
    // If the set or fence is unavailable, each encoder declares those buffers instead.
    m_Capabilities.supportsBufferDeviceAddress = true;
    // Each colour attachment of a Metal pipeline carries its own blend and write mask.
    m_Capabilities.supportsIndependentBlend = true;
    // Mesh shaders need Metal 3 + an Apple-family-7 GPU (M1/A14 and later);
    // both Apple7 and Metal3 capability imply the drawMeshThreadgroups API.
    m_Capabilities.supportsMeshShaders =
        m_Device->supportsFamily(MTL::GPUFamilyApple7) || m_Device->supportsFamily(MTL::GPUFamilyMetal3);
    // Plain 64-bit integer math is available on Apple GPU family 3 and newer.
    // CBT terrain uses non-atomic ulong load/store and arithmetic for HeapID;
    // its atomics remain 32-bit and do not require Metal's 64-bit atomics.
    m_Capabilities.supportsShaderInt64 = m_Device->supportsFamily(MTL::GPUFamilyApple3);
    m_Capabilities.supportsDescriptorBuffer = false;
    // DrawIndexedIndirectCount draws exactly min(count, maxDrawCount) records
    // (an indirect command buffer run over a GPU-written execution range; see
    // MetalIndirectCountEncoder), so producers need not zero-fill the rest.
    m_Capabilities.supportsDrawIndirectCountNative = m_IndirectCountResources != nullptr;
    m_Capabilities.supportsTextureLayerCopy = true;
    // Ray query: MTLAccelerationStructure plus MSL's intersection_query.
    // supportsRaytracing is Metal's own answer for exactly that pair, so it is
    // the gate rather than a GPU-family proxy. It is an API gate, not a
    // performance one — dedicated ray-tracing hardware only arrives with Apple
    // family 9 (M3); earlier families report true here and intersect on the
    // shader cores instead, which is correct but slower.
    m_Capabilities.supportsRayQuery = m_Device->supportsRaytracing();
    // BC1 to BC7 sampling, as Metal reports it for this device rather than
    // inferred from a GPU family. TextureService publishes it to the asset
    // layer, which picks a block-compressed cook artifact and the BC7 Basis
    // transcode target only when it is true.
    m_Capabilities.supportsTextureCompressionBC = m_Device->supportsBCTextureCompression();
    // Linear filtering on 32-bit float textures is queried directly from the Metal device.
    m_Capabilities.supportsFilterableFloat32 = m_Device->supports32BitFloatFiltering();
    // SPIRV-Cross translates interpolateAtOffset and its kin to MSL pull-model interpolation
    // (MSL 2.3 and later), so the device's own answer for that feature is the gate.
    m_Capabilities.supportsInterpolationFunctions = m_Device->supportsPullModelInterpolation();
    // SPIRV-Cross writes gl_ClipDistance as an MSL [[clip_distance]] output, which every Metal device
    // the engine runs on (MSL 3.0) accepts. The desktop cook keys its programs with clip distances on.
    m_Capabilities.supportsShaderClipDistance = true;
    // SPIRV-Cross translates vertex gl_Layer to MSL [[render_target_array_index]], which requires
    // Apple GPU family 5 or later, or Mac2.
    m_Capabilities.supportsShaderOutputLayer =
        m_Device->supportsFamily(MTL::GPUFamilyApple5) || m_Device->supportsFamily(MTL::GPUFamilyMac2);
    // SPIRV-Cross writes subgroup quad swaps as quad_shuffle_xor and a ballot as simd_ballot: SIMD-group
    // functions, which the Apple6 and later and the Mac2 GPU families have.
    m_Capabilities.supportsFragmentQuadOperations =
        m_Device->supportsFamily(MTL::GPUFamilyApple6) || m_Device->supportsFamily(MTL::GPUFamilyMac2);
    // Measured on an M4 Max with the TAA upscaling resolve. An Intel Mac's discrete GPU is in no Apple family.
    m_Capabilities.prefersSharedMemoryNeighborhoods = m_Device->supportsFamily(MTL::GPUFamilyApple1);

    // The Metal backend consumes SPIR-V via SPIRV-Cross, which accepts up to
    // SPIR-V 1.6, so material shaders can use the full 1.6 target here too.
    ShaderCompileService::SetMaxSupportedSpirv(ShaderCompileService::SpirvTarget::Spirv_1_6);
    m_Capabilities.maxPerStageSamplers = 16;
    // Metal's per-stage buffer argument table.
    m_Capabilities.maxPerStageStorageBuffers = 31;

    // Per-stage sampled-image / resource limits. Callers (e.g. the UI texture
    // registry) size their bindless sampled-image arrays against these. The
    // engine realizes every descriptor-set image array as consecutive 8-byte
    // entries inside a Tier2 argument buffer bound with setFragmentBuffer, with
    // residency declared via useResources -- NOT as direct [[texture(n)]]
    // fragment arguments. So the relevant ceiling is the argument buffer's
    // bindless capacity, not the ~128 direct-argument-per-stage limit. On Tier2
    // that capacity matches maxBindlessTextures; reporting the conservative
    // direct-argument count here is what starved the UI array. Tier1 lacks the
    // unbounded argument-buffer addressing, so fall back to the safe direct
    // limit there.
    static constexpr uint32_t kDirectFragmentSampledImageLimit = 96;
    static constexpr uint32_t kNonImageFragmentBindingHeadroom = 16;
    const bool tier2ArgumentBuffers =
        m_Device->argumentBuffersSupport() >= MTL::ArgumentBuffersTier2;
    if (tier2ArgumentBuffers)
    {
        m_Capabilities.maxPerStageSampledImages = m_Capabilities.maxBindlessTextures;
        m_Capabilities.maxPerStageResources =
            m_Capabilities.maxBindlessTextures + kNonImageFragmentBindingHeadroom;
    }
    else
    {
        m_Capabilities.maxPerStageSampledImages = kDirectFragmentSampledImageLimit;
        m_Capabilities.maxPerStageResources = kDirectFragmentSampledImageLimit;
    }
    // Max threads in a threadgroup's primary dimension (1024 on Apple GPUs),
    // queried rather than hardcoded.
    m_Capabilities.maxComputeWorkGroupSize =
        static_cast<uint32_t>(m_Device->maxThreadsPerThreadgroup().width);
    // Threadgroup memory of one compute threadgroup, in bytes (32 KiB on Apple GPUs). The depth
    // pyramid builds in two dispatches only when its finalize pass fits in this size.
    m_Capabilities.maxComputeSharedMemorySize = static_cast<uint32_t>(m_Device->maxThreadgroupMemoryLength());
    // Metal has no query for texture sizes. Apple's feature set tables give them by GPU family: 16384 a side on
    // Apple3 and later and on Mac2, 8192 on Apple1 and Apple2; 2048 array layers and 2048 a 3D side on every family.
    const bool wide2DTextures =
        m_Device->supportsFamily(MTL::GPUFamilyApple3) || m_Device->supportsFamily(MTL::GPUFamilyMac2);
    m_Capabilities.maxTextureDimension2D = wide2DTextures ? 16384u : 8192u;
    m_Capabilities.maxTextureArrayLayers = 2048u;
    m_Capabilities.maxRenderTargetArrayLayers = 2048u;
    m_Capabilities.maxTextureDimension3D = 2048u;
    m_Capabilities.maxMSAASamples = 1;
    for (uint32_t samples : {2u, 4u, 8u})
    {
        if (m_Device->supportsTextureSampleCount(samples))
        {
            m_Capabilities.maxMSAASamples = samples;
        }
    }
    // MTLSamplerDescriptor.maxAnisotropy accepts 1 to 16 on every Metal GPU.
    m_Capabilities.maxSamplerAnisotropy = 16.0f;
    m_Capabilities.dedicatedVideoMemory = m_Device->recommendedMaxWorkingSetSize();

    // Queried, not assumed true: Apple silicon is unified, but an Intel Mac
    // with a discrete AMD GPU running Metal is not.
    {
        DeviceMemoryTopology topology{};
        topology.isUnifiedMemory = m_Device->hasUnifiedMemory();
        topology.deviceLocalHeapBytesTotal = m_Device->recommendedMaxWorkingSetSize();
        // On unified memory every byte the GPU can address is also CPU-writable,
        // so the whole working set is the host-visible window. On a discrete Mac
        // the answer is a real zero rather than an unknown: Metal exposes no
        // CPU-writable VRAM aperture at all — shared storage is host memory and
        // managed storage is a mirrored pair the driver blits, so there are
        // genuinely no device-local host-visible bytes to budget.
        topology.largestHostVisibleDeviceLocalHeapBytes =
            topology.isUnifiedMemory ? topology.deviceLocalHeapBytesTotal : 0;
        m_Capabilities.memoryTopology = topology;
    }

    m_Capabilities.minStorageBufferOffsetAlignment = 16;
    m_Capabilities.preferredDepthAndStencilFormat = TextureFormat::D32_SFLOAT_S8_UINT;

    // GE_FORCE_COMPAT=1: clamp to the WebGPU-class subset here too. Metal is the
    // default macOS device, so without this hook the override would be a
    // Windows/Vulkan-only test path.
    ApplyForceCompatOverride(m_Capabilities);

    m_Initialized = true;
    Logger::Log::Info("MetalDevice: initialized on '{}'", m_Device->name()->utf8String());
    return true;
}

void MetalDevice::Shutdown()
{
    if (m_Device == nullptr)
    {
        return;
    }
    WaitForIdle();
    const StageLibraryCounts stageCounts = GetStageLibraryCounts();
    if (stageCounts.Shipped + stageCounts.Compiled > 0)
    {
        Logger::Log::Info("MetalDevice: {} shader stages from shipped libraries, {} compiled at run time, "
                          "{} vertex functions reused",
                          stageCounts.Shipped, stageCounts.Compiled, stageCounts.ReusedVertices);
    }

    // Let subsystems drop their per-device caches while the objects those handles
    // name are still alive, before the backend tears down Metal objects.
    InvokePerDeviceCacheCleanups();
    m_VertexFunctions.Clear();

    m_GraphicsSubmitQueue.Stop();
    m_ComputeSubmitQueue.Stop();
    m_TransferSubmitQueue.Stop();

    m_QueryPool.reset();
    // A completion handler owns the pool until it returns its arena.
    m_IndirectCountResources.reset();
    // Ahead of the resource pools below: its destructor releases Metal
    // acceleration structures and returns scratch/staging buffers.
    m_AccelerationStructures.reset();

    if (m_FramePool != nullptr)
    {
        m_FramePool->release();
        m_FramePool = nullptr;
    }

    {
        std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);

        m_WindowTargets.ForEach([this](Handle, std::unique_ptr<MetalSwapchain>& swapchain) {
            if (swapchain)
            {
                swapchain->Shutdown(*this);
            }
        });
        m_WindowTargets.Clear();
        m_ActiveWindowTarget = WindowTargetHandle{};

        for (auto& slot : m_DeferredReleases)
        {
            for (NS::Object* object : slot)
            {
                object->release();
            }
            slot.Clear();
        }

        m_Buffers.ForEach([](Handle, MetalBuffer& buffer) {
            if (buffer.buffer != nullptr)
            {
                buffer.buffer->release();
                buffer.buffer = nullptr;
            }
        });
        m_Buffers.Clear();
        m_DeviceAddressBuffers.clear();
        for (std::vector<MTL::Buffer*>& retired : m_RetiredAddressBuffers)
        {
            retired.clear();
        }
        m_IndirectArgumentBuffers.clear();

        m_Textures.ForEach([](Handle, MetalTexture& texture) {
            for (const MetalAttachmentView& kept : texture.attachmentViews)
            {
                kept.view->release();
            }
            texture.attachmentViews.clear();
            if (!texture.isSwapchainSlot && texture.texture != nullptr)
            {
                texture.texture->release();
            }
            texture.texture = nullptr;
        });
        m_Textures.Clear();

        m_Samplers.ForEach([](Handle, MetalSampler& sampler) {
            if (sampler.sampler != nullptr)
            {
                sampler.sampler->release();
                sampler.sampler = nullptr;
            }
        });
        m_Samplers.Clear();

        m_TextureViews.ForEach([](Handle, MetalTextureView& view) {
            if (view.view != nullptr)
            {
                view.view->release();
                view.view = nullptr;
            }
        });
        m_TextureViews.Clear();

        m_Semaphores.ForEach([](Handle, MetalSemaphore& sem) {
            if (sem.event != nullptr)
            {
                sem.event->release();
                sem.event = nullptr;
            }
        });
        m_Semaphores.Clear();
        m_UploadSemaphore = SemaphoreHandle{};
        m_GraphicsTimeline = SemaphoreHandle{};

        m_DescriptorSets.ForEach([](::GenerationalVector::Handle, MetalDescriptorSet& set) {
            if (set.ownsArgumentBuffer)
            {
                set.argumentBuffer->release();
            }
            set.argumentBuffer = nullptr;
        });
        m_DescriptorSets.Clear();
        for (auto& slot : m_TransientDescriptorSets)
        {
            slot.clear();
        }
        for (MetalTransientDescriptorArena& arena : m_TransientDescriptorArenas)
        {
            arena.Release();
        }

        if (m_FillBufferPipeline != nullptr)
        {
            m_FillBufferPipeline->release();
            m_FillBufferPipeline = nullptr;
        }
        for (auto& [format, pipeline] : m_MipBlitPipelines)
        {
            if (pipeline != nullptr)
            {
                pipeline->release();
            }
        }
        m_MipBlitPipelines.Clear();
        if (m_MipBlitSampler != nullptr)
        {
            m_MipBlitSampler->release();
            m_MipBlitSampler = nullptr;
        }
        if (m_MipBlitLibrary != nullptr)
        {
            m_MipBlitLibrary->release();
            m_MipBlitLibrary = nullptr;
        }
        if (m_DebugAlwaysDepthState != nullptr)
        {
            m_DebugAlwaysDepthState->release();
            m_DebugAlwaysDepthState = nullptr;
        }
        for (MTL::DepthStencilState*& state : m_ReadOnlyDepthStates)
        {
            if (state != nullptr)
            {
                state->release();
                state = nullptr;
            }
        }

        m_Pipelines.ForEach([](Handle, MetalPipeline& pipeline) {
            if (pipeline.renderPipeline != nullptr)
            {
                pipeline.renderPipeline->release();
            }
            if (pipeline.computePipeline != nullptr)
            {
                pipeline.computePipeline->release();
            }
            if (pipeline.depthStencilState != nullptr)
            {
                pipeline.depthStencilState->release();
            }
            pipeline.renderPipeline = nullptr;
            pipeline.computePipeline = nullptr;
            pipeline.depthStencilState = nullptr;
        });
        m_Pipelines.Clear();
    }

    if (m_BdaResidencySet != nullptr)
    {
        m_BdaResidencySet->release();
        m_BdaResidencySet = nullptr;
        m_UseResidencySet = false;
        m_AddressSetUnpublished = false;
    }
    if (m_GpuDrivenFence != nullptr)
    {
        m_GpuDrivenFence->release();
        m_GpuDrivenFence = nullptr;
    }

    if (m_GraphicsQueue != nullptr)
    {
        m_GraphicsQueue->release();
        m_GraphicsQueue = nullptr;
    }
    if (m_ComputeQueue != nullptr)
    {
        m_ComputeQueue->release();
        m_ComputeQueue = nullptr;
    }
    if (m_TransferQueue != nullptr)
    {
        m_TransferQueue->release();
        m_TransferQueue = nullptr;
    }
    m_Device->release();
    m_Device = nullptr;
    m_Initialized = false;
}

std::string MetalDevice::GetHardwareDescription() const
{
    if (m_Device == nullptr)
    {
        return {};
    }
    return std::string(m_Device->name()->utf8String()) + "  Metal 3";
}

void MetalDevice::PrintCapabilityReport() const
{
    const RenderingDeviceCapabilities& c = m_Capabilities;
    Logger::Log::Info("Metal capabilities | {}", GetHardwareDescription());
    Logger::Log::Info("  bindless={} maxBindlessTex={} maxBindlessBuf={} BDA={} residencySet={}",
                      c.supportsBindlessResources, c.maxBindlessTextures, c.maxBindlessBuffers,
                      c.supportsBufferDeviceAddress, m_UseResidencySet);
    Logger::Log::Info("  maxMSAA={} maxComputeWorkGroup={} maxPerStageSamplers={} timestamps={}",
                      c.maxMSAASamples, c.maxComputeWorkGroupSize, c.maxPerStageSamplers,
                      m_QueryPool != nullptr && m_QueryPool->IsValid());
    Logger::Log::Info("  meshShaders={} rayTracing={} descriptorBuffer={} occlusionQueries=available",
                      c.supportsMeshShaders, c.supportsRayTracing, c.supportsDescriptorBuffer);
}

// ---------------------------------------------------------------------------
// Internal accessors
// ---------------------------------------------------------------------------

MTL::CommandQueue* MetalDevice::GetQueue(QueueType queue) const
{
    switch (queue)
    {
    case QueueType::Compute:  return m_ComputeQueue;
    case QueueType::Transfer: return m_TransferQueue;
    case QueueType::Graphics:
    default:                  return m_GraphicsQueue;
    }
}

bool MetalDevice::SetHdrOutputMode(HdrOutputMode mode, const HdrStaticMetadata* metadata,
                                   HdrSwapchainBitDepth bitDepth)
{
    MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);

    MetalEdrHeadroom headroom{};
    if (swapchain != nullptr)
    {
        MetalLayerBridge::GetWindowEdrHeadroom(swapchain->GetWindow(), headroom.current, headroom.potential);
    }
    // GE_METAL_FORCE_EDR=1 lets the EDR path run on SDR displays for
    // verification (output simply clips at headroom 1.0).
    static const bool kForceEdr = Platform::EnvironmentSwitchEnabled("GE_METAL_FORCE_EDR", false);
    headroom.forced = kForceEdr;

    m_HdrState = ResolveMetalHdrOutputState(m_HdrState, mode, metadata, bitDepth, headroom);
    const HdrOutputMode resolved = m_HdrState.activeMode;

    if (swapchain != nullptr)
    {
        // The slot texture format changes; drain in-flight work first.
        WaitForIdle();
        swapchain->SetScRGBOutput(*this, resolved == HdrOutputMode::ScRGB);
        m_HdrState.display.swapchainFormat = GetSwapchainTextureFormat();
        m_HdrState.display.swapchainBitDepth = m_HdrState.swapchainBitDepth;
    }
    Logger::Log::Info("MetalDevice: HDR output requested={} resolved={} headroom current={:.2f} potential={:.2f}",
                      HdrOutputModeToString(mode), HdrOutputModeToString(resolved), headroom.current,
                      headroom.potential);
    return true;
}

void MetalDevice::SetVsync(bool vsync)
{
    m_Desc.vsync = vsync;
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    m_WindowTargets.ForEach([vsync](Handle, std::unique_ptr<MetalSwapchain>& swapchain) {
        if (swapchain)
        {
            swapchain->SetDisplaySync(vsync);
        }
    });
}

bool MetalDevice::IsPresentDisplayPaced() const
{
    const MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);
    return swapchain != nullptr && swapchain->IsDisplaySynced();
}

bool MetalDevice::PrepareAddressSetChange()
{
    if (!m_UseResidencySet || m_AddressSetUnpublished)
    {
        return true;
    }
    MTL::ResidencySet* next = NewAddressSet(m_Device);
    if (next == nullptr)
    {
        return false;
    }
    m_BdaResidencySet->release();
    m_BdaResidencySet = next;
    m_AddressSetUnpublished = true;
    return true;
}

void MetalDevice::BindAddressSet(MTL::CommandBuffer* buffer)
{
    if (!m_UseResidencySet)
    {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    if (m_DeviceAddressBuffers.empty())
    {
        return;
    }
    if (m_AddressSetUnpublished)
    {
        for (MTL::Buffer* allocation : m_DeviceAddressBuffers)
        {
            m_BdaResidencySet->addAllocation(allocation);
        }
        m_BdaResidencySet->commit();
        m_AddressSetUnpublished = false;
    }
    // A submit can wait in MetalSubmitQueue while a later submit replaces the registry.
    // Metal retains this set and its allocations until the command buffer completes.
    buffer->useResidencySet(m_BdaResidencySet);
}

void MetalDevice::TrackFrameCommandBuffer(MTL::CommandBuffer* buffer)
{
    if (buffer == nullptr)
    {
        return;
    }
    BindAddressSet(buffer);
    const uint32_t slot = m_FrameIndex.load(std::memory_order_relaxed);
    const bool onGraphicsQueue = buffer->commandQueue() == m_GraphicsQueue;
    m_SlotInFlightCbs[slot].fetch_add(1, std::memory_order_acq_rel);
    if (onGraphicsQueue)
    {
        m_GraphicsCbsInFlight.fetch_add(1, std::memory_order_acq_rel);
    }
    if (!m_FrameActive.load(std::memory_order_relaxed) && IsFrameTraceEnabled())
    {
        Logger::Log::Debug("[FrameTrace] metal between-frames command buffer slot={} queue={} label='{}' from {}", slot,
                           onGraphicsQueue ? "graphics" : "other",
                           buffer->label() != nullptr ? buffer->label()->utf8String() : "unnamed",
                           DescribeEnqueueCallers());
    }
    buffer->addCompletedHandler([this, slot, onGraphicsQueue](MTL::CommandBuffer*) {
        RetireTrackedCommandBuffer(slot, onGraphicsQueue);
    });
}

IDevice::GpuSyncToken MetalDevice::LastGraphicsSubmissionToken() const
{
    // The GPU signals each graphics submit's value at the end of its last buffer, in commit order.
    // Zero (no graphics submit yet) yields an invalid token, which reads as GpuSyncStatus::Unknown.
    return GpuSyncToken{m_GraphicsTimeline, m_GraphicsSubmitQueue.LastTimelineValue()};
}

void MetalDevice::RetireTrackedCommandBuffer(uint32_t slot, bool onGraphicsQueue)
{
    if (onGraphicsQueue)
    {
        m_GraphicsCbsInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
    if (m_SlotInFlightCbs[slot].fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
        std::lock_guard<std::mutex> lock(m_SlotCbMutex);
        m_SlotCbCv.notify_all();
    }
}

bool MetalDevice::IsPreviousFrameGraphicsComplete() const
{
    // Non-blocking. A completion handler runs after the GPU finishes its buffer and the CPU can see its writes; the
    // acquire pairs with its decrement. A buffer that the submit queue holds behind a semaphore wait counts from its
    // enqueue, so zero means the newest graphics submit and its readback copy are complete, or nothing was submitted.
    return m_GraphicsCbsInFlight.load(std::memory_order_acquire) == 0;
}

void MetalDevice::WaitForSlotCommandBuffers(uint32_t slot)
{
    if (m_SlotInFlightCbs[slot].load(std::memory_order_acquire) == 0)
    {
        return;
    }
    std::unique_lock<std::mutex> lock(m_SlotCbMutex);
    int waitedSeconds = 0;
    while (!m_SlotCbCv.wait_for(lock, std::chrono::seconds(1), [this, slot]() {
        return m_SlotInFlightCbs[slot].load(std::memory_order_acquire) == 0;
    }))
    {
        if (++waitedSeconds == 3)
        {
            Logger::Log::Warning("MetalDevice: still waiting on {} command buffer(s) from frame slot {}",
                                 m_SlotInFlightCbs[slot].load(), slot);
        }
    }
}

MetalSubmitQueue* MetalDevice::GetSubmitQueue(QueueType queue)
{
    switch (queue)
    {
    case QueueType::Compute:  return &m_ComputeSubmitQueue;
    case QueueType::Transfer: return &m_TransferSubmitQueue;
    case QueueType::Graphics:
    default:                  return &m_GraphicsSubmitQueue;
    }
}

MetalBuffer* MetalDevice::GetMetalBuffer(BufferHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    ++m_ResourceLookupCount;
    return m_Buffers.Get(ToGeneric(handle));
}

MetalTextureView* MetalDevice::GetMetalTextureView(TextureViewHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    ++m_ResourceLookupCount;
    return m_TextureViews.Get(ToGeneric(handle));
}

MetalDescriptorSet* MetalDevice::GetMetalDescriptorSet(DescriptorSetHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    ++m_ResourceLookupCount;
    return m_DescriptorSets.Get(ToGenerationalHandle<::GenerationalVector::Handle>(handle));
}

MetalDescriptorSet* MetalDevice::GetMetalDescriptorSetAndResidentsVersion(DescriptorSetHandle handle,
                                                                          uint64_t& residentsVersion)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    ++m_ResourceLookupCount;
    MetalDescriptorSet* set = m_DescriptorSets.Get(ToGenerationalHandle<::GenerationalVector::Handle>(handle));
    if (set == nullptr)
    {
        residentsVersion = 0;
        return nullptr;
    }
    // Rebuilt under the writers' lock. Without it, a write during the walk is missed, and the end of the walk clears
    // the mark that the write set: no later bind then declares the written resource.
    if (set->residentsDirty)
    {
        set->RebuildCompactResidents();
    }
    residentsVersion = set->residentsVersion;
    return set;
}

MetalTexture* MetalDevice::GetMetalTexture(TextureHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    ++m_ResourceLookupCount;
    return m_Textures.Get(ToGeneric(handle));
}

MetalPipeline* MetalDevice::GetMetalPipeline(PipelineHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    ++m_ResourceLookupCount;
    return m_Pipelines.Get(ToGeneric(handle));
}

const MetalPipeline* MetalDevice::GetMetalPipeline(PipelineHandle handle) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    ++m_ResourceLookupCount;
    return m_Pipelines.Get(ToGeneric(handle));
}

uint64_t MetalDevice::DebugGetResourceLookupCount() const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return m_ResourceLookupCount;
}

void MetalDevice::DeferRelease(NS::Object* object)
{
    if (object == nullptr)
    {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    m_DeferredReleases[m_FrameIndex.load(std::memory_order_relaxed)].PushBack(object);
}

void MetalDevice::ScrubResidency(MTL::Resource* resource)
{
    if (resource == nullptr)
    {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    m_DescriptorSets.ForEach([this, resource](::GenerationalVector::Handle, MetalDescriptorSet& set) {
        for (size_t slot = 0; slot < set.residentResources.Size(); ++slot)
        {
            if (set.residentResources[slot] == resource)
            {
                set.residentResources[slot] = nullptr;
                set.residentFlags[slot] = MetalResidentFlags::None;
                MarkResidentsChangedLocked(set);
            }
        }
    });
}

void MetalDevice::MarkResidentsChangedLocked(MetalDescriptorSet& set)
{
    set.residentsDirty = true;
    set.residentsVersion = ++m_ResidentsVersionClock;
}

void MetalDevice::DrainDeferredReleases(uint32_t slot)
{
    {
        std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
        // The slot gets the drain list's storage back, so a frame that retires no more objects than earlier ones
        // allocates nothing.
        std::swap(m_DrainingReleases, m_DeferredReleases[slot]);
        std::vector<MTL::Buffer*>& retired = m_RetiredAddressBuffers[slot];
        if (!retired.empty())
        {
            std::sort(retired.begin(), retired.end());
            std::erase_if(m_DeviceAddressBuffers, [&retired](MTL::Buffer* buffer) {
                return std::binary_search(retired.begin(), retired.end(), buffer);
            });
            retired.clear();
            // If Metal refuses a new set, the old set safely retains a superset until the next change.
            PrepareAddressSetChange();
        }
    }
    for (NS::Object* object : m_DrainingReleases)
    {
        object->release();
    }
    // The next drain hands this list to its slot, which must start empty.
    m_DrainingReleases.Clear();
}

// ---------------------------------------------------------------------------
// Synchronization
// ---------------------------------------------------------------------------

uint64_t MetalDevice::GetBufferDeviceAddress(BufferHandle handle)
{
    MetalBuffer* buf = GetMetalBuffer(handle);
    return (buf != nullptr && buf->buffer != nullptr) ? buf->buffer->gpuAddress() : 0;
}

SemaphoreHandle MetalDevice::CreateTimelineSemaphore(uint64_t initialValue)
{
    if (m_Device == nullptr)
    {
        return SemaphoreHandle{};
    }
    MTL::SharedEvent* event = m_Device->newSharedEvent();
    if (event == nullptr)
    {
        return SemaphoreHandle{};
    }
    event->setSignaledValue(initialValue);
    MetalSemaphore wrapper{};
    wrapper.event = event;
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return FromGeneric<SemaphoreTag>(m_Semaphores.Create(std::move(wrapper)));
}

void MetalDevice::DestroySemaphore(SemaphoreHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalSemaphore* sem = m_Semaphores.Get(ToGeneric(handle));
    if (sem == nullptr)
    {
        return;
    }
    DeferRelease(sem->event);
    sem->event = nullptr;
    m_Semaphores.Destroy(ToGeneric(handle));
}

bool MetalDevice::GetTimelineSemaphoreValue(SemaphoreHandle handle, uint64_t& outValue) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const MetalSemaphore* sem = m_Semaphores.Get(ToGeneric(handle));
    if (sem == nullptr || sem->event == nullptr)
    {
        return false;
    }
    outValue = sem->event->signaledValue();
    return true;
}

bool MetalDevice::WaitTimelineSemaphoreValue(SemaphoreHandle handle, uint64_t value, uint64_t timeoutNs)
{
    MTL::SharedEvent* event = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
        MetalSemaphore* sem = m_Semaphores.Get(ToGeneric(handle));
        if (sem == nullptr || sem->event == nullptr)
        {
            return false;
        }
        // Retained: a Shutdown during the wait releases the semaphore's own reference.
        event = sem->event->retain();
    }
    const uint64_t timeoutMs = timeoutNs == ~0ull ? ~0ull : timeoutNs / 1'000'000ull;
    const bool reached = event->waitUntilSignaledValue(value, timeoutMs);
    event->release();
    return reached;
}

bool MetalDevice::QueueSubmit(QueueType queue,
                              const std::vector<CommandList*>& cmdLists,
                              const std::vector<std::pair<SemaphoreHandle, uint64_t>>& waitSemaphores,
                              const std::vector<std::pair<SemaphoreHandle, uint64_t>>& signalSemaphores)
{
    MetalSubmitQueue* submitQueue = GetSubmitQueue(queue);
    if (submitQueue == nullptr)
    {
        return false;
    }

    // Queue-level event waits stall every later command buffer on the queue
    // and deadlock on wait-before-signal submission order, so the submit queue
    // holds the buffers on the CPU until their semaphore waits are met.
    MetalSubmitQueue::Submit submit;
    {
        std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
        for (const auto& [handle, value] : waitSemaphores)
        {
            MetalSemaphore* sem = m_Semaphores.Get(ToGeneric(handle));
            if (sem != nullptr && sem->event != nullptr)
            {
                sem->event->retain();
                submit.Waits.PushBack({sem->event, value});
            }
        }
        for (const auto& [handle, value] : signalSemaphores)
        {
            MetalSemaphore* sem = m_Semaphores.Get(ToGeneric(handle));
            if (sem != nullptr && sem->event != nullptr)
            {
                sem->event->retain();
                submit.Signals.PushBack({sem->event, value});
            }
        }
    }
    InlineVector<uint64_t, 4> compactionBatches;
    for (CommandList* list : cmdLists)
    {
        if (list == nullptr)
        {
            continue;
        }
        auto* metalList = static_cast<MetalCommandList*>(list);
        const uint64_t compactionBatch = metalList->GetCompactionRecordBatch();
        MTL::CommandBuffer* cb = metalList->Detach();
        if (cb != nullptr)
        {
            if (compactionBatch != 0u)
            {
                compactionBatches.PushBack(compactionBatch);
            }
            TrackFrameCommandBuffer(cb);
            submit.Buffers.PushBack(cb);
        }
    }
    const uint64_t timelineValue = submitQueue->Enqueue(std::move(submit));
    if (!compactionBatches.Empty() && queue == QueueType::Graphics && timelineValue != 0u
        && m_AccelerationStructures != nullptr)
    {
        const GpuSyncToken token{m_GraphicsTimeline, timelineValue};
        for (uint64_t batchId : compactionBatches)
        {
            m_AccelerationStructures->OnCompactionSubmitted(batchId, token);
        }
    }
    return true;
}

IDevice::GpuSyncToken MetalDevice::SubmitTextureUploads(const TextureUploadRequest* requests, uint32_t count)
{
    if (m_Device == nullptr || requests == nullptr || count == 0 || m_TransferQueue == nullptr)
    {
        return {};
    }
    if (!m_UploadSemaphore.IsValid())
    {
        m_UploadSemaphore = CreateTimelineSemaphore(0);
        if (!m_UploadSemaphore.IsValid())
        {
            return {};
        }
    }

    size_t totalBytes = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        totalBytes += requests[i].RowPitchBytes * requests[i].Height;
    }
    MTL::Buffer* staging = m_Device->newBuffer(totalBytes, MTL::ResourceStorageModeShared);
    if (staging == nullptr)
    {
        return {};
    }

    uint8_t* dst = static_cast<uint8_t*>(staging->contents());
    size_t offset = 0;
    // The command buffer and its encoder are autoreleased. This pool releases those references when the
    // upload is submitted, also outside a frame.
    const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
    MTL::CommandBuffer* cb = m_TransferQueue->commandBuffer();
    MTL::BlitCommandEncoder* blit = cb != nullptr ? cb->blitCommandEncoder() : nullptr;
    if (blit == nullptr)
    {
        staging->release();
        return {};
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        const TextureUploadRequest& req = requests[i];
        const size_t bytes = req.RowPitchBytes * req.Height;
        std::memcpy(dst + offset, req.Pixels, bytes);

        MetalTexture* tex = GetMetalTexture(req.Texture);
        if (tex != nullptr && tex->texture != nullptr)
        {
            blit->copyFromBuffer(staging, offset, req.RowPitchBytes, 0,
                                 MTL::Size(req.Width, req.Height, 1), tex->texture, req.ArrayLayer,
                                 req.MipLevel, MTL::Origin(0, 0, 0));
        }
        offset += bytes;
    }
    blit->endEncoding();

    const uint64_t value = ++m_UploadCounter;
    {
        std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
        MetalSemaphore* sem = m_Semaphores.Get(ToGeneric(m_UploadSemaphore));
        if (sem != nullptr && sem->event != nullptr)
        {
            cb->encodeSignalEvent(sem->event, value);
        }
    }
    TrackFrameCommandBuffer(cb);
    cb->retain();
    {
        MetalSubmitQueue::Submit submit;
        submit.Buffers.PushBack(cb);
        m_TransferSubmitQueue.Enqueue(std::move(submit));
    }
    staging->release(); // command buffer retains it until completion

    GpuSyncToken token{};
    token.sem = m_UploadSemaphore;
    token.value = value;
    return token;
}

// ---------------------------------------------------------------------------
// Internal compute helpers
// ---------------------------------------------------------------------------

MTL::ComputePipelineState* MetalDevice::GetFillBufferPipeline()
{
    if (m_FillBufferPipeline != nullptr)
    {
        return m_FillBufferPipeline;
    }
    static const char* kFillSource = R"(
#include <metal_stdlib>
using namespace metal;
struct FillParams { uint value; uint count; };
kernel void fill_main(device uint* dst [[buffer(0)]],
                      constant FillParams& params [[buffer(1)]],
                      uint tid [[thread_position_in_grid]])
{
    if (tid < params.count) { dst[tid] = params.value; }
}
)";
    NS::Error* error = nullptr;
    MTL::Library* library =
        m_Device->newLibrary(NS::String::string(kFillSource, NS::UTF8StringEncoding), nullptr, &error);
    if (library == nullptr)
    {
        Logger::Log::Error("MetalDevice: fill kernel compile failed: {}",
                           error != nullptr ? error->localizedDescription()->utf8String() : "unknown");
        return nullptr;
    }
    MTL::Function* fn = library->newFunction(NS::String::string("fill_main", NS::UTF8StringEncoding));
    library->release();
    if (fn == nullptr)
    {
        return nullptr;
    }
    error = nullptr;
    m_FillBufferPipeline = m_Device->newComputePipelineState(fn, &error);
    fn->release();
    if (m_FillBufferPipeline == nullptr)
    {
        Logger::Log::Error("MetalDevice: fill pipeline creation failed: {}",
                           error != nullptr ? error->localizedDescription()->utf8String() : "unknown");
    }
    return m_FillBufferPipeline;
}

MTL::RenderPipelineState* MetalDevice::GetMipBlitPipeline(MTL::PixelFormat format)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    if (MTL::RenderPipelineState** cached = m_MipBlitPipelines.Find(static_cast<uint32_t>(format)))
    {
        return *cached;
    }

    if (m_MipBlitLibrary == nullptr)
    {
        static const char* kBlitSource = R"(
#include <metal_stdlib>
using namespace metal;
struct BlitVOut { float4 pos [[position]]; float2 uv; };
vertex BlitVOut ge_mip_blit_vs(uint vid [[vertex_id]])
{
    float2 uv = float2((vid << 1) & 2, vid & 2);
    BlitVOut out;
    out.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    out.uv = uv;
    return out;
}
fragment float4 ge_mip_blit_fs(BlitVOut in [[stage_in]],
                               texture2d<float> src [[texture(0)]],
                               sampler smp [[sampler(0)]])
{
    return src.sample(smp, in.uv, level(0.0));
}
)";
        NS::Error* error = nullptr;
        m_MipBlitLibrary =
            m_Device->newLibrary(NS::String::string(kBlitSource, NS::UTF8StringEncoding), nullptr, &error);
        if (m_MipBlitLibrary == nullptr)
        {
            Logger::Log::Error("MetalDevice: mip blit shader compile failed: {}",
                               error != nullptr ? error->localizedDescription()->utf8String() : "unknown");
            return nullptr;
        }
    }

    MTL::Function* vs = m_MipBlitLibrary->newFunction(NS::String::string("ge_mip_blit_vs", NS::UTF8StringEncoding));
    MTL::Function* fs = m_MipBlitLibrary->newFunction(NS::String::string("ge_mip_blit_fs", NS::UTF8StringEncoding));
    MTL::RenderPipelineState* pipeline = nullptr;
    if (vs != nullptr && fs != nullptr)
    {
        MTL::RenderPipelineDescriptor* desc = MTL::RenderPipelineDescriptor::alloc()->init();
        desc->setVertexFunction(vs);
        desc->setFragmentFunction(fs);
        desc->colorAttachments()->object(0)->setPixelFormat(format);
        desc->setLabel(NS::String::string("GE MipBlit", NS::UTF8StringEncoding));
        NS::Error* error = nullptr;
        pipeline = m_Device->newRenderPipelineState(desc, &error);
        desc->release();
        if (pipeline == nullptr)
        {
            Logger::Log::Error("MetalDevice: mip blit pipeline creation failed for format {}: {}",
                               static_cast<uint32_t>(format),
                               error != nullptr ? error->localizedDescription()->utf8String() : "unknown");
        }
    }
    if (vs != nullptr)
    {
        vs->release();
    }
    if (fs != nullptr)
    {
        fs->release();
    }
    // Cache only on success — a transient creation failure must not poison the
    // slot and make every later call for this format silently return null.
    if (pipeline != nullptr)
        m_MipBlitPipelines.InsertOrAssign(static_cast<uint32_t>(format), pipeline);
    return pipeline;
}

MTL::SamplerState* MetalDevice::GetMipBlitSampler()
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    if (m_MipBlitSampler != nullptr)
    {
        return m_MipBlitSampler;
    }
    MTL::SamplerDescriptor* desc = MTL::SamplerDescriptor::alloc()->init();
    desc->setMinFilter(MTL::SamplerMinMagFilterLinear);
    desc->setMagFilter(MTL::SamplerMinMagFilterLinear);
    desc->setMipFilter(MTL::SamplerMipFilterNotMipmapped);
    desc->setSAddressMode(MTL::SamplerAddressModeClampToEdge);
    desc->setTAddressMode(MTL::SamplerAddressModeClampToEdge);
    desc->setLabel(NS::String::string("GE MipBlit Sampler", NS::UTF8StringEncoding));
    m_MipBlitSampler = m_Device->newSamplerState(desc);
    desc->release();
    return m_MipBlitSampler;
}

void MetalDevice::DeclareDeviceAddressResidency(MTL::RenderCommandEncoder* encoder,
                                                FastHashMap<MTL::Resource*, MTL::ResourceUsage>& residentCache)
{
    // The command buffer binds the address set at submission. The fence orders compute before draw.
    if (m_UseResidencySet)
    {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    if (encoder == nullptr || m_DeviceAddressBuffers.empty())
    {
        return;
    }
    // Read-only: graphics stages never write through device-address pointers
    // in this engine (draw-stream/visibility writes happen in compute).
    // Declaring Write here makes the hazard tracker serialize every render
    // encoder against every other encoder touching these buffers.
    encoder->useResources(reinterpret_cast<const MTL::Resource* const*>(m_DeviceAddressBuffers.data()),
                          m_DeviceAddressBuffers.size(), MTL::ResourceUsageRead,
                          MTL::RenderStageVertex | MTL::RenderStageFragment);
    for (MTL::Buffer* buffer : m_DeviceAddressBuffers)
    {
        residentCache[buffer] = MTL::ResourceUsageRead;
    }
}

void MetalDevice::DeclareDeviceAddressResidency(MTL::ComputeCommandEncoder* encoder,
                                                FastHashMap<MTL::Resource*, MTL::ResourceUsage>& residentCache)
{
    if (m_UseResidencySet)
    {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    if (encoder == nullptr || m_DeviceAddressBuffers.empty())
    {
        return;
    }
    encoder->useResources(reinterpret_cast<const MTL::Resource* const*>(m_DeviceAddressBuffers.data()),
                          m_DeviceAddressBuffers.size(), MTL::ResourceUsageRead | MTL::ResourceUsageWrite);
    for (MTL::Buffer* buffer : m_DeviceAddressBuffers)
    {
        residentCache[buffer] = MTL::ResourceUsageRead | MTL::ResourceUsageWrite;
    }
}

void MetalDevice::DeclareIndirectArgumentReads(MTL::ComputeCommandEncoder* encoder)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    if (encoder == nullptr || m_IndirectArgumentBuffers.empty())
    {
        return;
    }
    encoder->useResources(reinterpret_cast<const MTL::Resource* const*>(m_IndirectArgumentBuffers.data()),
                          m_IndirectArgumentBuffers.size(), MTL::ResourceUsageRead);
}

IAccelerationStructureBackend* MetalDevice::GetAccelerationStructureBackend()
{
    if (!m_Capabilities.supportsRayQuery)
    {
        return nullptr;
    }
    if (m_AccelerationStructures == nullptr)
    {
        m_AccelerationStructures = std::make_unique<MetalAccelerationStructures>(*this);
    }
    return m_AccelerationStructures.get();
}

MTL::Buffer* MetalDevice::FindBufferByGpuAddress(uint64_t address, uint64_t& outOffset)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MTL::Buffer* found = nullptr;
    m_Buffers.ForEach([&](Handle, MetalBuffer& buffer) {
        if (found != nullptr || buffer.buffer == nullptr)
        {
            return;
        }
        const uint64_t base = buffer.buffer->gpuAddress();
        if (address >= base && address < base + buffer.buffer->length())
        {
            found = buffer.buffer;
            outOffset = address - base;
        }
    });
    return found;
}

void MetalDevice::ArmGpuCaptureIfRequested()
{
    static bool s_Requested = Platform::EnvironmentSwitchEnabled("GE_METAL_GPU_CAPTURE", false);
    static bool s_Done = false;
    // Capture the 120th frame: the scene view is fully up by then.
    static int s_FrameCountdown = 120;
    if (!s_Requested || s_Done || m_GpuCaptureActive)
    {
        return;
    }
    if (--s_FrameCountdown > 0)
    {
        return;
    }
    s_Done = true;

    MTL::CaptureManager* manager = MTL::CaptureManager::sharedCaptureManager();
    MTL::CaptureDescriptor* descriptor = MTL::CaptureDescriptor::alloc()->init();
    descriptor->setCaptureObject(m_Device);
    descriptor->setDestination(MTL::CaptureDestinationGPUTraceDocument);
    NS::String* path = NS::String::string("/tmp/ge_metal_frame.gputrace", NS::UTF8StringEncoding);
    descriptor->setOutputURL(NS::URL::fileURLWithPath(path));
    NS::Error* error = nullptr;
    if (manager->startCapture(descriptor, &error))
    {
        m_GpuCaptureActive = true;
        m_GpuCaptureFramesLeft = 1;
        Logger::Log::Warning("MetalDevice: GPU capture started -> /tmp/ge_metal_frame.gputrace");
    }
    else
    {
        Logger::Log::Error("MetalDevice: GPU capture failed to start: {} (set METAL_CAPTURE_ENABLED=1)",
                           error != nullptr ? error->localizedDescription()->utf8String() : "unknown");
    }
    descriptor->release();
}

void MetalDevice::EndGpuCaptureIfActive()
{
    if (!m_GpuCaptureActive)
    {
        return;
    }
    if (--m_GpuCaptureFramesLeft > 0)
    {
        return;
    }
    MTL::CaptureManager::sharedCaptureManager()->stopCapture();
    m_GpuCaptureActive = false;
    Logger::Log::Warning("MetalDevice: GPU capture finished -> /tmp/ge_metal_frame.gputrace");
}

MTL::DepthStencilState* MetalDevice::GetReadOnlyDepthState(MTL::CompareFunction compare)
{
    const size_t index = static_cast<size_t>(compare) & 7;
    if (m_ReadOnlyDepthStates[index] == nullptr && m_Device != nullptr)
    {
        MTL::DepthStencilDescriptor* dsd = MTL::DepthStencilDescriptor::alloc()->init();
        dsd->setDepthCompareFunction(compare);
        dsd->setDepthWriteEnabled(false);
        m_ReadOnlyDepthStates[index] = m_Device->newDepthStencilState(dsd);
        dsd->release();
    }
    return m_ReadOnlyDepthStates[index];
}

MTL::DepthStencilState* MetalDevice::GetDebugAlwaysDepthState()
{
    if (m_DebugAlwaysDepthState == nullptr && m_Device != nullptr)
    {
        MTL::DepthStencilDescriptor* dsd = MTL::DepthStencilDescriptor::alloc()->init();
        dsd->setDepthCompareFunction(MTL::CompareFunctionAlways);
        dsd->setDepthWriteEnabled(true);
        m_DebugAlwaysDepthState = m_Device->newDepthStencilState(dsd);
        dsd->release();
    }
    return m_DebugAlwaysDepthState;
}

// ---------------------------------------------------------------------------
// Push constant introspection
// ---------------------------------------------------------------------------

uint32_t MetalDevice::GetPipelinePushConstantRangeCount(PipelineHandle pipeline) const
{
    const MetalPipeline* mp = GetMetalPipeline(pipeline);
    return mp != nullptr ? static_cast<uint32_t>(mp->pushRanges.size()) : 0u;
}

bool MetalDevice::GetPipelinePushConstantRangeInfo(PipelineHandle pipeline, uint32_t id,
                                                   PushConstantRangeInfo& outInfo) const
{
    const MetalPipeline* mp = GetMetalPipeline(pipeline);
    if (mp == nullptr || id >= mp->pushRanges.size())
    {
        return false;
    }
    const MetalPipeline::PushRange& range = mp->pushRanges[id];
    outInfo.id = id;
    outInfo.name = range.name.c_str();
    outInfo.offset = range.offset;
    outInfo.size = range.size;
    outInfo.stagesMask = range.stagesMask;
    return true;
}

bool MetalDevice::FindPipelinePushConstantRangeId(PipelineHandle pipeline, const char* name, uint32_t& outId) const
{
    const MetalPipeline* mp = GetMetalPipeline(pipeline);
    if (mp == nullptr || name == nullptr)
    {
        return false;
    }
    for (uint32_t i = 0; i < mp->pushRanges.size(); ++i)
    {
        if (mp->pushRanges[i].name == name)
        {
            outId = i;
            return true;
        }
    }
    return false;
}

bool MetalDevice::GetPipelinePushConstantInfo(PipelineHandle pipeline, PipelinePushConstantInfo& outInfo) const
{
    const MetalPipeline* mp = GetMetalPipeline(pipeline);
    if (mp == nullptr)
    {
        return false;
    }
    outInfo.size = mp->pushConstantSize;
    outInfo.stagesMask = mp->pushConstantStagesMask;
    return true;
}

// ---------------------------------------------------------------------------
// Command lists & submission
// ---------------------------------------------------------------------------

std::unique_ptr<CommandList> MetalDevice::CreateCommandList(QueueType queue)
{
    return std::make_unique<MetalCommandList>(*this, queue);
}

void MetalDevice::ExecuteCommandLists(const std::vector<CommandList*>& commandLists)
{
    for (CommandList* list : commandLists)
    {
        if (list == nullptr)
        {
            continue;
        }
        auto* metalList = static_cast<MetalCommandList*>(list);
        const uint64_t compactionBatch = metalList->GetCompactionRecordBatch();
        MTL::CommandBuffer* cb = metalList->Detach();
        if (cb == nullptr)
        {
            continue;
        }
        TrackFrameCommandBuffer(cb);
        MetalSubmitQueue::Submit submit;
        submit.Buffers.PushBack(cb);
        const uint64_t timelineValue = GetSubmitQueue(metalList->GetQueueType())->Enqueue(std::move(submit));
        if (compactionBatch != 0u && metalList->GetQueueType() == QueueType::Graphics && timelineValue != 0u
            && m_AccelerationStructures != nullptr)
        {
            m_AccelerationStructures->OnCompactionSubmitted(compactionBatch,
                                                            GpuSyncToken{m_GraphicsTimeline, timelineValue});
        }
    }
}

IQueryPool* MetalDevice::GetQueryPool()
{
    return m_QueryPool.get();
}

void MetalDevice::WaitForIdle()
{
    ++m_IdleDrainCount;
    // Drain the submit queues first so every held command buffer reaches
    // its queue before the marker buffers measure "idle".
    m_GraphicsSubmitQueue.Flush();
    m_ComputeSubmitQueue.Flush();
    m_TransferSubmitQueue.Flush();
    // The marker buffers are autoreleased. This pool releases them when the wait ends, also outside a frame.
    const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
    for (MTL::CommandQueue* queue : {m_GraphicsQueue, m_ComputeQueue, m_TransferQueue})
    {
        if (queue == nullptr)
        {
            continue;
        }
        MTL::CommandBuffer* cb = queue->commandBuffer();
        if (cb != nullptr)
        {
            cb->commit();
            cb->waitUntilCompleted();
        }
    }
}

// ---------------------------------------------------------------------------
// Frame loop
// ---------------------------------------------------------------------------

bool MetalDevice::BeginFrame()
{
    if (!m_Initialized)
    {
        return false;
    }
    m_FrameSyncIssued = false;
    m_FrameActive.store(true, std::memory_order_relaxed);

    // The previous frame's end recycled this slot after its GPU work completed, so the
    // slot's counter samples resolve without a stall.
    if (m_QueryPool != nullptr)
    {
        m_QueryPool->BeginFrame(m_FrameIndex);
    }

    ArmGpuCaptureIfRequested();

    if (m_FramePool != nullptr)
    {
        m_FramePool->release();
    }
    m_FramePool = NS::AutoreleasePool::alloc()->init();

    MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);
    double acquireMs = 0.0;
    if (swapchain != nullptr && m_Desc.enableSwapchain)
    {
        uint32_t imageIndex = 0;
        const auto acquireStart = std::chrono::steady_clock::now();
        if (!swapchain->Acquire(*this, imageIndex))
        {
            // Occluded window: the frame still proceeds (offscreen work is
            // legal); Present degrades to FinalizeFrame.
            Logger::Log::Warning("MetalDevice::BeginFrame: drawable acquire failed");
        }
        acquireMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acquireStart).count();
    }
    // The main thread's wait for the drawable (GetLastFrameSyncTimings). The previous frame's end
    // published its wait for this frame's slot.
    std::lock_guard<std::mutex> lock(m_FrameTimingMutex);
    m_LastFrameSync.acquireMs = acquireMs;
    if (IsFrameTraceEnabled())
    {
        Logger::Log::Debug("[FrameTrace] metal slot={} slotWaitMs={:.3f} slotCbsAtWait={} acquireMs={:.3f}",
                           m_FrameIndex.load(std::memory_order_relaxed), m_SlotWaitMs, m_SlotCbsAtWait, acquireMs);
    }
    return true;
}

void MetalDevice::SignalFrameCompletion()
{
    if (m_FrameSyncIssued)
    {
        return;
    }
    m_FrameSyncIssued = true;
    m_FrameActive.store(false, std::memory_order_relaxed);

    EndGpuCaptureIfActive();
    ReportSkippedIndirectDraws();

    // The next slot is recycled before the index moves to it. Work enqueued between this frame
    // and the next then holds that slot until it completes, and the next BeginFrame does not wait.
    const uint32_t next = (m_FrameIndex.load(std::memory_order_relaxed) + 1) % kFramesInFlight;
    RecycleFrameSlot(next);
    m_FrameIndex.store(next, std::memory_order_relaxed);
}

void MetalDevice::AddSkippedIndirectDraws(uint64_t draws, uint64_t recordSlots)
{
    m_SkippedIndirectDraws.fetch_add(draws, std::memory_order_relaxed);
    m_SkippedIndirectRecordSlots.fetch_add(recordSlots, std::memory_order_relaxed);
}

void MetalDevice::ReportSkippedIndirectDraws()
{
    const uint64_t draws = m_SkippedIndirectDraws.load(std::memory_order_relaxed);
    if (draws == m_ReportedSkippedIndirectDraws)
    {
        return;
    }
    const uint64_t recordSlots = m_SkippedIndirectRecordSlots.load(std::memory_order_relaxed);
    Logger::Log::Warning("MetalDevice: {} indirect-count draws were skipped in whole or in part last frame, {} record "
                         "slots: Metal refused the memory for their translation, or the indirect-count "
                         "resources are unavailable",
                         draws - m_ReportedSkippedIndirectDraws, recordSlots - m_ReportedSkippedIndirectRecordSlots);
    m_ReportedSkippedIndirectDraws = draws;
    m_ReportedSkippedIndirectRecordSlots = recordSlots;
}

void MetalDevice::RecycleFrameSlot(uint32_t slot)
{
    const auto waitStart = std::chrono::steady_clock::now();
    dispatch_semaphore_wait(m_FrameSemaphore, DISPATCH_TIME_FOREVER);
    m_SlotCbsAtWait = m_SlotInFlightCbs[slot].load(std::memory_order_acquire);
    WaitForSlotCommandBuffers(slot);
    m_SlotWaitMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count();
    {
        // Published at once, so a reader before the next BeginFrame sees the wait of the frame that ended.
        std::lock_guard<std::mutex> lock(m_FrameTimingMutex);
        m_LastFrameSync.beginFrameWaitMs = m_SlotWaitMs;
    }

    DrainDeferredReleases(slot);
    // No GPU work uses the slot's transient sets now. One lock covers the list and the arena.
    {
        std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
        std::vector<DescriptorSetHandle>& transientSets = m_TransientDescriptorSets[slot];
        for (DescriptorSetHandle handle : transientSets)
        {
            DestroyDescriptorSet(handle);
        }
        transientSets.clear();
        m_TransientDescriptorArenas[slot].Reset();
    }
    // A frame ended, so the set cache ages one frame.
    AgeCachedDescriptorSets();
}

void MetalDevice::RecordFrameGpuTiming(MTL::CommandBuffer* buffer)
{
    if (buffer == nullptr)
        return;
    // GPUEndTime is the host-clock time (seconds) the GPU finished this buffer.
    // The delta between consecutive frame-terminal buffers is the GPU frame
    // period — analogous to the Vulkan backend's per-frame end-timestamp delta.
    const double endTime = buffer->GPUEndTime();
    if (endTime <= 0.0)
        return;
    std::lock_guard<std::mutex> lock(m_FrameTimingMutex);
    if (m_LastFrameGpuEndTime > 0.0 && endTime > m_LastFrameGpuEndTime)
        m_LastFrameSync.frameGpuPeriodMs = (endTime - m_LastFrameGpuEndTime) * 1000.0;
    m_LastFrameGpuEndTime = endTime;
}

bool MetalDevice::GetLastFrameSyncTimings(FrameSyncTimings& out) const
{
    std::lock_guard<std::mutex> lock(m_FrameTimingMutex);
    if (m_LastFrameSync.frameGpuPeriodMs <= 0.0)
        return false; // need at least two frames to compute a delta
    out = m_LastFrameSync;
    return true;
}

void MetalDevice::Present()
{
    if (!m_Initialized)
    {
        return;
    }
    MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);
    if (swapchain == nullptr || !swapchain->HasCurrentDrawable())
    {
        FinalizeFrame();
        return;
    }

    MTL::CommandBuffer* cb = m_GraphicsQueue->commandBuffer();
    if (cb == nullptr)
    {
        FinalizeFrame();
        return;
    }
    // Process-lifetime constant label — retained once instead of allocating a
    // fresh NS::String every frame.
    static NS::String* const kPresentLabel =
        NS::String::string("GE Present", NS::UTF8StringEncoding)->retain();
    cb->setLabel(kPresentLabel);
    swapchain->Present(cb);
    dispatch_semaphore_t semaphore = m_FrameSemaphore;
    cb->addCompletedHandler([this, semaphore](MTL::CommandBuffer* completed) {
        RecordFrameGpuTiming(completed);
        dispatch_semaphore_signal(semaphore);
    });
    TrackFrameCommandBuffer(cb);
    // Through the submit queue so the present cannot overtake frame work
    // still waiting on semaphores in the FIFO.
    cb->retain();
    MetalSubmitQueue::Submit submit;
    submit.Buffers.PushBack(cb);
    submit.AdvancesTimeline = false;
    m_GraphicsSubmitQueue.Enqueue(std::move(submit));

    SignalFrameCompletion();

    if (m_FramePool != nullptr)
    {
        m_FramePool->release();
        m_FramePool = nullptr;
    }
}

void MetalDevice::FinalizeFrame()
{
    if (!m_Initialized || m_FrameSyncIssued)
    {
        return;
    }
    MTL::CommandBuffer* cb = m_GraphicsQueue != nullptr ? m_GraphicsQueue->commandBuffer() : nullptr;
    if (cb != nullptr)
    {
        static NS::String* const kFinalizeLabel =
            NS::String::string("GE FinalizeFrame", NS::UTF8StringEncoding)->retain();
        cb->setLabel(kFinalizeLabel);
        dispatch_semaphore_t semaphore = m_FrameSemaphore;
        cb->addCompletedHandler([this, semaphore](MTL::CommandBuffer* completed) {
            RecordFrameGpuTiming(completed);
            dispatch_semaphore_signal(semaphore);
        });
        TrackFrameCommandBuffer(cb);
        cb->retain();
        MetalSubmitQueue::Submit submit;
        submit.Buffers.PushBack(cb);
        submit.AdvancesTimeline = false;
        m_GraphicsSubmitQueue.Enqueue(std::move(submit));
    }
    else
    {
        dispatch_semaphore_signal(m_FrameSemaphore);
    }

    SignalFrameCompletion();

    if (m_FramePool != nullptr)
    {
        m_FramePool->release();
        m_FramePool = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Window targets / swapchain
// ---------------------------------------------------------------------------

MetalSwapchain* MetalDevice::GetSwapchain(WindowTargetHandle target)
{
    if (!target.IsValid())
    {
        return nullptr;
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    std::unique_ptr<MetalSwapchain>* swapchain = m_WindowTargets.Get(ToGeneric(target));
    return swapchain != nullptr ? swapchain->get() : nullptr;
}

const MetalSwapchain* MetalDevice::GetSwapchain(WindowTargetHandle target) const
{
    return const_cast<MetalDevice*>(this)->GetSwapchain(target);
}

WindowTargetHandle MetalDevice::CreateWindowTarget(void* windowHandle, uint32_t width, uint32_t height)
{
    if (!m_Initialized || windowHandle == nullptr)
    {
        return WindowTargetHandle{};
    }
    auto swapchain = std::make_unique<MetalSwapchain>();
    if (!swapchain->Initialize(*this, windowHandle, width, height, m_Desc.vsync))
    {
        return WindowTargetHandle{};
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return FromGeneric<WindowTargetTag>(m_WindowTargets.Create(std::move(swapchain)));
}

bool MetalDevice::DestroyWindowTarget(WindowTargetHandle target)
{
    WaitForIdle();
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    std::unique_ptr<MetalSwapchain>* swapchain = m_WindowTargets.Get(ToGeneric(target));
    if (swapchain == nullptr)
    {
        return false;
    }
    if (*swapchain)
    {
        (*swapchain)->Shutdown(*this);
    }
    m_WindowTargets.Destroy(ToGeneric(target));
    if (m_ActiveWindowTarget == target)
    {
        m_ActiveWindowTarget = WindowTargetHandle{};
    }
    return true;
}

bool MetalDevice::SetActiveWindowTarget(WindowTargetHandle target)
{
    if (target.IsValid() && GetSwapchain(target) == nullptr)
    {
        return false;
    }
    m_ActiveWindowTarget = target;
    if (target.IsValid() && m_StartupHdrRequest.has_value())
    {
        const MetalHdrOutputRequest request = *m_StartupHdrRequest;
        m_StartupHdrRequest.reset();
        SetHdrOutputMode(request.mode, &request.metadata, request.bitDepth);
    }
    return true;
}

bool MetalDevice::RecreateWindowTargetSwapchain(WindowTargetHandle target, uint32_t width, uint32_t height)
{
    MetalSwapchain* swapchain = GetSwapchain(target);
    return swapchain != nullptr && swapchain->Resize(*this, width, height);
}

bool MetalDevice::GetWindowTargetSize(WindowTargetHandle target, uint32_t& outWidth, uint32_t& outHeight) const
{
    const MetalSwapchain* swapchain = GetSwapchain(target);
    if (swapchain == nullptr)
    {
        outWidth = 0;
        outHeight = 0;
        return false;
    }
    outWidth = swapchain->GetWidth();
    outHeight = swapchain->GetHeight();
    return true;
}

bool MetalDevice::GetSwapchainSize(uint32_t& outWidth, uint32_t& outHeight) const
{
    return GetWindowTargetSize(m_ActiveWindowTarget, outWidth, outHeight);
}

bool MetalDevice::AcquireNextImage(uint32_t& imageIndex)
{
    MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);
    return swapchain != nullptr && swapchain->Acquire(*this, imageIndex);
}

bool MetalDevice::PresentImage(uint32_t /*imageIndex*/)
{
    Present();
    return true;
}

uint32_t MetalDevice::GetSwapchainImageCount() const
{
    return GetSwapchain(m_ActiveWindowTarget) != nullptr ? MetalSwapchain::kImageCount : 0u;
}

TextureHandle MetalDevice::GetSwapchainImage(uint32_t index) const
{
    const MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);
    return swapchain != nullptr ? swapchain->GetSlotTexture(index) : TextureHandle{};
}

TextureHandle MetalDevice::GetCurrentSwapchainImageHandle()
{
    MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);
    if (swapchain == nullptr)
    {
        return TextureHandle{};
    }
    if (!swapchain->HasCurrentDrawable())
    {
        uint32_t imageIndex = 0;
        if (!swapchain->Acquire(*this, imageIndex))
        {
            return TextureHandle{};
        }
    }
    return swapchain->GetSlotTexture(swapchain->GetCurrentSlot());
}

TextureFormat MetalDevice::GetSwapchainTextureFormat() const
{
    const MetalSwapchain* swapchain = GetSwapchain(m_ActiveWindowTarget);
    return swapchain != nullptr ? swapchain->GetFormat() : TextureFormat::BGRA8_UNORM;
}

} // namespace Rendering
} // namespace GameEngine
