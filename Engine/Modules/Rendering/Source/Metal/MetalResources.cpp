// Resource creation/destruction for MetalDevice: buffers, textures, samplers
// and concrete pipeline objects.

#include "MetalAccelerationStructures.h"
#include "Core/TextureCreateGates.h"
#include "MetalDevice.h"
#include "MetalMappings.h"
#include "MetalShaderTranslator.h"

#include "Rendering/Core/DeviceFormatting.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/SpecializationConstants.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderCache/ShaderStageRecord.h"
#include "Logger/Logger.h"
#include "Platform/Environment.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstring>
#include <functional>

namespace GameEngine
{
namespace Rendering
{

namespace
{
// GE_METAL_DUMP_PIPELINE_TIMING=1: per-pipeline stage costs (translate /
// newLibrary / PSO) for attributing first-frame creation hitches.
bool DumpPipelineTiming()
{
    static const bool kEnabled = Platform::EnvironmentSwitchEnabled("GE_METAL_DUMP_PIPELINE_TIMING", false);
    return kEnabled;
}

NS::String* MakeNSString(const std::string& s)
{
    return NS::String::string(s.c_str(), NS::UTF8StringEncoding);
}

// Debug aids: failed MSL compiles always dump the generated source;
// GE_METAL_DUMP_MSL=1 dumps every translation for offline inspection.
void DumpMslTo(const char* prefix, const std::string& msl, const std::string& debugName)
{
    std::string safeName = debugName.empty() ? "unnamed" : debugName;
    for (char& c : safeName)
    {
        if (c == '/' || c == ' ' || c == ':')
        {
            c = '_';
        }
    }
    const std::string path = std::string("/tmp/") + prefix + safeName + ".metal";
    if (FILE* f = std::fopen(path.c_str(), "w"))
    {
        std::fwrite(msl.data(), 1, msl.size(), f);
        std::fclose(f);
    }
}

void DumpFailedMsl(const std::string& msl, const std::string& debugName)
{
    DumpMslTo("ge_msl_fail_", msl, debugName);
    Logger::Log::Error("MetalDevice: failing MSL written to /tmp/ge_msl_fail_*.metal");
}

bool ShouldDumpAllMsl()
{
    static const bool kDump = Platform::EnvironmentSwitchEnabled("GE_METAL_DUMP_MSL", false);
    return kDump;
}

// Functions that declare [[function_constant(n)]] (SPIRV-Cross output for
// spec constants) can only build pipelines from a *specialized* MTLFunction;
// passing an empty constant-values object specializes with the defaults we
// baked at translation time. Plain functions take the same path harmlessly.
MTL::Function* NewSpecializedFunction(MTL::Library* library, const char* entry)
{
    MTL::FunctionConstantValues* constants = MTL::FunctionConstantValues::alloc()->init();
    NS::Error* error = nullptr;
    MTL::Function* fn = library->newFunction(NS::String::string(entry, NS::UTF8StringEncoding), constants, &error);
    constants->release();
    if (fn == nullptr && error != nullptr)
    {
        Logger::Log::Error("MetalDevice: function specialization failed for '{}': {}", entry,
                           error->localizedDescription()->utf8String());
    }
    return fn;
}

// A pass binds a combined depth-stencil target as its stencil attachment too,
// so the pipeline names the same format there. A stencil format in the key wins.
MTL::PixelFormat StencilPixelFormat(const PipelineFormatKey& fk)
{
    if (static_cast<uint32_t>(fk.StencilFormat) != 0)
        return MetalMappings::ToMTLPixelFormat(fk.StencilFormat);
    const MTL::PixelFormat depth = MetalMappings::ToMTLPixelFormat(fk.DepthFormat);
    return MetalMappings::IsCombinedDepthStencil(depth) ? depth : MTL::PixelFormatInvalid;
}
} // namespace

// ---------------------------------------------------------------------------
// Buffers
// ---------------------------------------------------------------------------

BufferHandle MetalDevice::CreateBuffer(const BufferDesc& desc)
{
    if (m_Device == nullptr || desc.size == 0)
    {
        return INVALID_BUFFER_HANDLE;
    }
    // Apple silicon has unified memory: shared storage serves upload, readback and device-local use, so
    // desc.memoryUsage is not read. Shared storage is device-local and host-writable, so it satisfies
    // UploadDeviceLocalPreferred and the caller keeps its mapping.
    MTL::Buffer* buffer = m_Device->newBuffer(desc.size, MTL::ResourceStorageModeShared);
    if (buffer == nullptr)
    {
        Logger::Log::Error("MetalDevice::CreateBuffer: allocation failed ({} bytes)", desc.size);
        return INVALID_BUFFER_HANDLE;
    }

    MetalBuffer wrapper{};
    wrapper.buffer = buffer;
    wrapper.size = desc.size;
    wrapper.usage = static_cast<BufferUsage>(desc.usage);
    if (desc.debugName != nullptr)
    {
        // The label string is autoreleased. This pool releases it also outside a frame.
        const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
        wrapper.debugName = desc.debugName;
        buffer->setLabel(MakeNSString(wrapper.debugName));
    }

    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    if ((wrapper.usage & BufferUsage::ShaderDeviceAddress) != BufferUsage::None)
    {
        if (!PrepareAddressSetChange())
        {
            buffer->release();
            return INVALID_BUFFER_HANDLE;
        }
        m_DeviceAddressBuffers.push_back(buffer);
    }
    if ((wrapper.usage & BufferUsage::Indirect) != BufferUsage::None)
    {
        m_IndirectArgumentBuffers.push_back(buffer);
    }
    return FromGeneric<BufferTag>(m_Buffers.Create(std::move(wrapper)));
}

void MetalDevice::DestroyBuffer(BufferHandle handle)
{
    EvictCachedDescriptorSetsUsing(handle);
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalBuffer* buf = m_Buffers.Get(ToGeneric(handle));
    if (buf == nullptr)
    {
        return;
    }
    if ((buf->usage & BufferUsage::Indirect) != BufferUsage::None)
    {
        m_IndirectArgumentBuffers.erase(
            std::remove(m_IndirectArgumentBuffers.begin(), m_IndirectArgumentBuffers.end(), buf->buffer),
            m_IndirectArgumentBuffers.end());
    }
    if ((buf->usage & BufferUsage::ShaderDeviceAddress) != BufferUsage::None)
    {
        // Commands of this frame can hold the address and not be submitted yet, so the buffer stays in the address
        // set until its release.
        m_RetiredAddressBuffers[m_FrameIndex.load(std::memory_order_relaxed)].push_back(buf->buffer);
    }
    ScrubResidency(buf->buffer);
    DeferRelease(buf->buffer);
    buf->buffer = nullptr;
    m_Buffers.Destroy(ToGeneric(handle));
}

void* MetalDevice::MapBuffer(BufferHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalBuffer* buf = m_Buffers.Get(ToGeneric(handle));
    return (buf != nullptr && buf->buffer != nullptr) ? buf->buffer->contents() : nullptr;
}

void MetalDevice::UnmapBuffer(BufferHandle /*handle*/)
{
    // Shared storage buffers are persistently CPU-visible; nothing to do.
}

void MetalDevice::UpdateBuffer(BufferHandle handle, size_t offset, size_t size, const void* data)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalBuffer* buf = m_Buffers.Get(ToGeneric(handle));
    if (buf == nullptr || buf->buffer == nullptr || data == nullptr)
    {
        return;
    }
    // Reject writes that would run past the allocation — loudly, matching the
    // Vulkan backend, so a caller bug surfaces as a diagnostic instead
    // of a silently stale buffer. (Overflow-safe form: offset + size can wrap.)
    if (size > buf->size || offset > buf->size - size)
    {
        Logger::Log::Error(
            "MetalDevice::UpdateBuffer: write of {} bytes at offset {} exceeds buffer '{}' ({} bytes); rejected",
            size, offset, buf->debugName, buf->size);
        return;
    }
    std::memcpy(static_cast<uint8_t*>(buf->buffer->contents()) + offset, data, size);
}

void MetalDevice::UpdateBufferRanges(BufferHandle handle, std::span<const BufferUpdateRange> ranges)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalBuffer* buf = m_Buffers.Get(ToGeneric(handle));
    if (buf == nullptr || buf->buffer == nullptr)
    {
        return;
    }
    // The batch is all or nothing: every non-empty range is checked before any
    // is written, so one bad range cannot leave a valid prefix landed.
    for (const BufferUpdateRange& range : ranges)
    {
        if (range.size == 0)
        {
            continue;
        }
        if (range.data == nullptr || range.size > buf->size || range.offset > buf->size - range.size)
        {
            Logger::Log::Error(
                "MetalDevice::UpdateBufferRanges: invalid write of {} bytes at offset {} to '{}' ({} bytes); batch "
                "rejected",
                range.size, range.offset, buf->debugName, buf->size);
            return;
        }
    }
    // Shared storage is coherent: the copy is the whole upload.
    uint8_t* contents = static_cast<uint8_t*>(buf->buffer->contents());
    for (const BufferUpdateRange& range : ranges)
    {
        if (range.size != 0)
        {
            std::memcpy(contents + range.offset, range.data, range.size);
        }
    }
}

IDevice::BufferMemoryResidency MetalDevice::GetBufferMemoryResidency(BufferHandle handle) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const MetalBuffer* buf = m_Buffers.Get(ToGeneric(handle));
    const std::optional<DeviceMemoryTopology>& topology = m_Capabilities.memoryTopology;
    // CreateBuffer makes every buffer shared storage, which is what this answer
    // describes; anything else is reported as unknown.
    if (buf == nullptr || buf->buffer == nullptr || buf->buffer->storageMode() != MTL::StorageModeShared ||
        !topology.has_value())
    {
        return {};
    }
    // Shared storage is CPU-visible and coherent. On unified memory it is the
    // GPU's own memory: heap 0, the device's working set, the same bytes the
    // topology declares device-local. On a discrete GPU it is host system
    // memory, which is heap 1.
    BufferMemoryResidency residency{};
    residency.reported = true;
    residency.hostVisible = true;
    residency.hostCoherent = true;
    residency.deviceLocal = topology->isUnifiedMemory;
    if (residency.deviceLocal)
    {
        residency.heapIndex = 0;
        residency.heapSizeBytes = topology->deviceLocalHeapBytesTotal;
    }
    else
    {
        residency.heapIndex = 1;
        residency.heapSizeBytes = NS::ProcessInfo::processInfo()->physicalMemory();
    }
    return residency;
}

// ---------------------------------------------------------------------------
// Textures
// ---------------------------------------------------------------------------

TextureHandle MetalDevice::CreateTexture(const TextureDesc& desc)
{
    if (m_Device == nullptr)
    {
        return INVALID_TEXTURE_HANDLE;
    }
    const TextureFormat format = static_cast<TextureFormat>(desc.format);
    const MTL::PixelFormat pixelFormat = MetalMappings::ToMTLPixelFormat(format);
    if (pixelFormat == MTL::PixelFormatInvalid)
    {
        Logger::Log::Error("MetalDevice::CreateTexture: format {} ({}) has no Metal pixel format",
                           ToString(format), desc.format);
        return INVALID_TEXTURE_HANDLE;
    }
    if (TextureFormatSupportGateRefuses(*this, desc) || TextureSizeGateRefuses(*this, desc))
    {
        return INVALID_TEXTURE_HANDLE;
    }

    MTL::TextureDescriptor* td = MTL::TextureDescriptor::alloc()->init();
    const bool isCube = (desc.flags & TextureCreateFlags::CubeCompatible) != TextureCreateFlags::None;
    if (IsVolumeTexture(desc))
    {
        td->setTextureType(MTL::TextureType3D);
    }
    else if (isCube)
    {
        td->setTextureType(desc.arrayLayers > 6 ? MTL::TextureTypeCubeArray : MTL::TextureTypeCube);
    }
    else if (desc.sampleCount > 1)
    {
        td->setTextureType(MTL::TextureType2DMultisample);
    }
    else if (desc.arrayLayers > 1 ||
             (desc.flags & TextureCreateFlags::ForceArrayView) != TextureCreateFlags::None)
    {
        // ForceArrayView keeps a one-layer array texture array-typed: shaders bind it as texture2d_array, and
        // Metal drops array-typed writes to a plain TextureType2D with no error. Vulkan sets the flag on its view.
        td->setTextureType(MTL::TextureType2DArray);
    }
    else
    {
        td->setTextureType(MTL::TextureType2D);
    }
    td->setPixelFormat(pixelFormat);
    td->setWidth(desc.width);
    td->setHeight(desc.height);
    td->setDepth(desc.depth);
    td->setMipmapLevelCount(desc.mipLevels);
    td->setSampleCount(desc.sampleCount);
    if (isCube)
    {
        td->setArrayLength(std::max(1u, desc.arrayLayers / 6u));
    }
    else
    {
        td->setArrayLength(IsVolumeTexture(desc) ? 1 : desc.arrayLayers);
    }

    const TextureUsage usage = static_cast<TextureUsage>(desc.usage);
    MTL::TextureUsage mtlUsage = 0;
    if ((usage & TextureUsage::ShaderResource) != TextureUsage::None)
    {
        mtlUsage |= MTL::TextureUsageShaderRead;
    }
    if ((usage & (TextureUsage::RenderTarget | TextureUsage::DepthStencil)) != TextureUsage::None)
    {
        mtlUsage |= MTL::TextureUsageRenderTarget;
    }
    if ((usage & TextureUsage::UnorderedAccess) != TextureUsage::None)
    {
        mtlUsage |= MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite;
    }
    td->setUsage(mtlUsage);

    // Private storage for every texture: shared storage loses lossless compression and GPU-optimal layouts on
    // Apple silicon (about 6x frame cost at native resolution). CPU transfers use staging buffers and blits.
    td->setStorageMode(MTL::StorageModePrivate);

    MTL::Texture* texture = m_Device->newTexture(td);
    td->release();
    if (texture == nullptr)
    {
        Logger::Log::Error("MetalDevice::CreateTexture: creation failed ({}x{})", desc.width, desc.height);
        return INVALID_TEXTURE_HANDLE;
    }

    MetalTexture wrapper{};
    wrapper.texture = texture;
    wrapper.format = format;
    wrapper.width = desc.width;
    wrapper.height = desc.height;
    wrapper.depth = desc.depth;
    wrapper.mipLevels = desc.mipLevels;
    wrapper.arrayLayers = desc.arrayLayers;
    wrapper.sampleCount = desc.sampleCount;
    wrapper.usage = usage;
    if (desc.debugName != nullptr)
    {
        // See CreateBuffer.
        const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
        wrapper.debugName = desc.debugName;
        texture->setLabel(MakeNSString(wrapper.debugName));
    }

    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return FromGeneric<TextureTag>(m_Textures.Create(std::move(wrapper)));
}

void MetalDevice::DestroyTexture(TextureHandle handle)
{
    EvictCachedDescriptorSetsUsing(handle);
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalTexture* tex = m_Textures.Get(ToGeneric(handle));
    if (tex == nullptr)
    {
        return;
    }
    for (const MetalAttachmentView& kept : tex->attachmentViews)
    {
        DeferRelease(kept.view);
    }
    tex->attachmentViews.clear();
    if (!tex->isSwapchainSlot && tex->texture != nullptr)
    {
        ScrubResidency(tex->texture);
        DeferRelease(tex->texture);
    }
    tex->texture = nullptr;
    m_Textures.Destroy(ToGeneric(handle));
}

MTL::Texture* MetalDevice::GetOrCreateAttachmentView(TextureHandle handle, MTL::PixelFormat format, MTL::TextureType type,
                                                     NS::Range levels, NS::Range layers)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalTexture* tex = m_Textures.Get(ToGeneric(handle));
    if (tex == nullptr || tex->texture == nullptr)
    {
        return nullptr;
    }
    for (const MetalAttachmentView& kept : tex->attachmentViews)
    {
        if (kept.format == format && kept.type == type && kept.baseMip == levels.location &&
            kept.levelCount == levels.length && kept.baseLayer == layers.location && kept.layerCount == layers.length)
        {
            return kept.view;
        }
    }
    MTL::Texture* view = tex->texture->newTextureView(format, type, levels, layers);
    if (view == nullptr)
    {
        return nullptr;
    }
    ++m_AttachmentViewCreateCount;
    if (tex->isSwapchainSlot)
    {
        DeferRelease(view);
        return view;
    }
    tex->attachmentViews.push_back({view, format, type, levels.location, levels.length, layers.location, layers.length});
    return view;
}

uint64_t MetalDevice::DebugGetAttachmentViewCreateCount() const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return m_AttachmentViewCreateCount;
}

size_t MetalDevice::DebugGetBufferRegistryCount() const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return m_Buffers.Size();
}

size_t MetalDevice::DebugGetImageRegistryCount() const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return m_Textures.Size();
}

size_t MetalDevice::DebugGetAllocationCount() const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return m_Buffers.Size() + m_Textures.Size();
}

// Like the Vulkan/VMA path (which sums vmaGetAllocationInfo().size), these report
// the REAL device footprint via MTL::Resource::allocatedSize() rather than the
// logical request size — so alignment/padding and the full mip chain are
// included. Swapchain slots alias the drawable (no owned allocation) and are
// excluded.
size_t MetalDevice::DebugGetBufferBytes() const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    size_t total = 0;
    m_Buffers.ForEach([&](auto, const MetalBuffer& b) {
        if (b.buffer != nullptr)
            total += static_cast<size_t>(b.buffer->allocatedSize());
    });
    return total;
}

// The one rule for which textures the total, the list and the per-handle read count.
static bool CountsAsTexture(const MetalTexture& texture)
{
    return !texture.isSwapchainSlot && texture.texture != nullptr;
}

size_t MetalDevice::DebugGetTextureBytes() const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    size_t total = 0;
    m_Textures.ForEach([&](auto, const MetalTexture& texture) {
        if (CountsAsTexture(texture))
            total += static_cast<size_t>(texture.texture->allocatedSize());
    });
    return total;
}

size_t MetalDevice::DebugGetAllocatedBytes() const
{
    return DebugGetBufferBytes() + DebugGetTextureBytes();
}

void MetalDevice::DebugEnumerateResources(
    const std::function<void(const DebugResourceInfo&)>& fn) const
{
    if (!fn)
        return;
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    m_Buffers.ForEach([&](auto, const MetalBuffer& b) {
        if (b.buffer == nullptr)
            return;
        DebugResourceInfo info;
        info.Type = DebugResourceInfo::Kind::Buffer;
        info.Name = b.debugName.empty() ? "(unnamed buffer)" : b.debugName;
        info.Bytes = static_cast<uint64_t>(b.buffer->allocatedSize());
        fn(info);
    });
    m_Textures.ForEach([&](Handle handle, const MetalTexture& texture) {
        DebugResourceInfo info;
        if (DescribeCountedTexture(FromGeneric<TextureTag>(handle), texture, info))
            fn(info);
    });
}

bool MetalDevice::DebugDescribeTexture(TextureHandle texture, DebugResourceInfo& out) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const MetalTexture* tex = m_Textures.Get(ToGeneric(texture));
    return tex != nullptr && DescribeCountedTexture(texture, *tex, out);
}

// The list's row for one texture. False for a texture that DebugGetTextureBytes does not count.
bool MetalDevice::DescribeCountedTexture(TextureHandle handle, const MetalTexture& texture, DebugResourceInfo& out)
{
    if (!CountsAsTexture(texture))
        return false;
    out.Type = DebugResourceInfo::Kind::Texture;
    out.Texture = handle;
    out.Name = texture.debugName.empty() ? "(unnamed texture)" : texture.debugName;
    out.Bytes = static_cast<uint64_t>(texture.texture->allocatedSize());
    out.Width = texture.width;
    out.Height = texture.height;
    out.Format = texture.format;
    out.MipLevels = texture.mipLevels;
    out.ArrayLayers = texture.arrayLayers;
    out.SampleCount = texture.sampleCount;
    out.Usage = texture.usage;
    return true;
}

bool MetalDevice::IsTextureAlive(TextureHandle texture) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return m_Textures.IsValid(ToGeneric(texture));
}

bool MetalDevice::IsTextureHandleLive(TextureHandle texture) const
{
    return IsTextureAlive(texture);
}

bool MetalDevice::IsPipelineAlive(PipelineHandle pipeline) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return m_Pipelines.IsValid(ToGeneric(pipeline));
}

bool MetalDevice::IsTextureFormatSupported(TextureFormat format, uint32_t usageFlags) const
{
    const MTL::PixelFormat mtlFormat = MetalMappings::ToMTLPixelFormat(format);
    if (mtlFormat == MTL::PixelFormatInvalid)
    {
        return false;
    }

    const bool isCompressed = IsBlockCompressedFormat(format);
    if (isCompressed && !m_Capabilities.supportsTextureCompressionBC)
    {
        return false;
    }

    // Both 24-bit depth formats map to 32-bit float depth, which has a different texel size.
    // Refuse them; callers use preferredDepthAndStencilFormat.
    if (format == TextureFormat::D24_UNORM_S8_UINT || format == TextureFormat::X8_D24_UNORM_PACK32)
    {
        return false;
    }

    if (usageFlags == 0)
    {
        return true;
    }

    const TextureUsage usage = static_cast<TextureUsage>(usageFlags);
    const bool isDepthStencil = IsDepthFormat(format) || format == TextureFormat::S8_UINT;
    const bool isSrgb = format == TextureFormat::RGBA8_SRGB || format == TextureFormat::BGRA8_SRGB ||
                        format == TextureFormat::BC1_SRGB || format == TextureFormat::BC7_SRGB;

    if ((usage & TextureUsage::DepthStencil) != TextureUsage::None && !isDepthStencil)
    {
        return false;
    }
    if ((usage & TextureUsage::RenderTarget) != TextureUsage::None && (isDepthStencil || isCompressed))
    {
        return false;
    }
    if ((usage & TextureUsage::UnorderedAccess) != TextureUsage::None &&
        (isDepthStencil || isCompressed || isSrgb))
    {
        return false;
    }
    if ((usage & TextureUsage::ShaderResource) != TextureUsage::None && format == TextureFormat::S8_UINT)
    {
        return false;
    }

    return true;
}

TextureViewHandle MetalDevice::CreateTextureView(TextureHandle texture, const TextureViewDesc& desc)
{
    MetalTexture* tex = GetMetalTexture(texture);
    if (tex == nullptr || tex->texture == nullptr)
    {
        return INVALID_TEXTURE_VIEW_HANDLE;
    }
    const TextureFormat format =
        desc.formatOverride != 0 ? static_cast<TextureFormat>(desc.formatOverride) : tex->format;
    MTL::PixelFormat pixelFormat = MetalMappings::ToMTLPixelFormat(format);
    if (pixelFormat == MTL::PixelFormatInvalid)
    {
        return INVALID_TEXTURE_VIEW_HANDLE;
    }
    // Depth/stencil aspect selection: Metal exposes the stencil plane of
    // combined formats through the X32_Stencil8 view formats.
    if (desc.aspect == TextureAspect::Stencil && tex->texture->pixelFormat() == MTL::PixelFormatDepth32Float_Stencil8)
    {
        pixelFormat = MTL::PixelFormatX32_Stencil8;
    }

    MTL::TextureType viewType = tex->texture->textureType();
    switch (desc.viewType)
    {
    case TextureViewType::View2D:        viewType = MTL::TextureType2D; break;
    case TextureViewType::View2DArray:   viewType = MTL::TextureType2DArray; break;
    case TextureViewType::ViewCube:      viewType = MTL::TextureTypeCube; break;
    case TextureViewType::ViewCubeArray: viewType = MTL::TextureTypeCubeArray; break;
    case TextureViewType::View3D:        viewType = MTL::TextureType3D; break;
    }
    if (tex->sampleCount > 1)
    {
        viewType = MTL::TextureType2DMultisample;
    }

    const uint32_t levelCount = desc.levelCount != 0 ? desc.levelCount : tex->mipLevels - desc.baseMip;
    const uint32_t layerCount = desc.layerCount != 0 ? desc.layerCount : tex->arrayLayers - desc.baseLayer;

    MTL::Texture* view = nullptr;
    const bool hasSwizzle = desc.r != TextureSwizzle::Identity || desc.g != TextureSwizzle::Identity ||
                            desc.b != TextureSwizzle::Identity || desc.a != TextureSwizzle::Identity;
    if (hasSwizzle)
    {
        auto toMtlSwizzle = [](TextureSwizzle s, MTL::TextureSwizzle identity) {
            switch (s)
            {
            case TextureSwizzle::Zero: return MTL::TextureSwizzleZero;
            case TextureSwizzle::One:  return MTL::TextureSwizzleOne;
            case TextureSwizzle::R:    return MTL::TextureSwizzleRed;
            case TextureSwizzle::G:    return MTL::TextureSwizzleGreen;
            case TextureSwizzle::B:    return MTL::TextureSwizzleBlue;
            case TextureSwizzle::A:    return MTL::TextureSwizzleAlpha;
            case TextureSwizzle::Identity:
            default:                   return identity;
            }
        };
        const MTL::TextureSwizzleChannels channels = MTL::TextureSwizzleChannels(
            toMtlSwizzle(desc.r, MTL::TextureSwizzleRed), toMtlSwizzle(desc.g, MTL::TextureSwizzleGreen),
            toMtlSwizzle(desc.b, MTL::TextureSwizzleBlue), toMtlSwizzle(desc.a, MTL::TextureSwizzleAlpha));
        view = tex->texture->newTextureView(pixelFormat, viewType, NS::Range(desc.baseMip, levelCount),
                                            NS::Range(desc.baseLayer, layerCount), channels);
    }
    else
    {
        view = tex->texture->newTextureView(pixelFormat, viewType, NS::Range(desc.baseMip, levelCount),
                                            NS::Range(desc.baseLayer, layerCount));
    }
    if (view == nullptr)
    {
        Logger::Log::Error("MetalDevice::CreateTextureView: view creation failed for '{}'", tex->debugName);
        return INVALID_TEXTURE_VIEW_HANDLE;
    }

    MetalTextureView wrapper{};
    wrapper.view = view;
    wrapper.format = format;
    if (desc.debugName != nullptr)
    {
        // See CreateBuffer.
        const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
        wrapper.debugName = desc.debugName;
        view->setLabel(MakeNSString(wrapper.debugName));
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return FromGeneric<TextureViewTag>(m_TextureViews.Create(std::move(wrapper)));
}

void MetalDevice::DestroyTextureView(TextureViewHandle handle)
{
    EvictCachedDescriptorSetsUsing(handle);
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalTextureView* view = m_TextureViews.Get(ToGeneric(handle));
    if (view == nullptr)
    {
        return;
    }
    ScrubResidency(view->view);
    DeferRelease(view->view);
    view->view = nullptr;
    m_TextureViews.Destroy(ToGeneric(handle));
}

TextureFormat MetalDevice::GetTextureFormat(TextureHandle texture) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const MetalTexture* tex = m_Textures.Get(ToGeneric(texture));
    return tex != nullptr ? tex->format : TextureFormat::Unknown;
}

uint32_t MetalDevice::GetTextureSampleCount(TextureHandle texture) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const MetalTexture* tex = m_Textures.Get(ToGeneric(texture));
    return tex != nullptr ? tex->sampleCount : 1u;
}

uint32_t MetalDevice::GetTextureArrayLayers(TextureHandle texture) const
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const MetalTexture* tex = m_Textures.Get(ToGeneric(texture));
    return tex != nullptr ? tex->arrayLayers : 1u;
}

// Without this override the base IDevice stub returns 0x0, so the render graph
// imports the swapchain backbuffer with extent 0x0 — the editor then creates its
// FinalLinear composite at 1x1 (the >0?value:1u fallback), which both blacks the
// window and yields 1x1 screenshots. MetalTexture stores live dims (refreshed for
// swapchain slots at acquire), so a plain lookup covers normal + swapchain textures.
void MetalDevice::GetTextureSize(TextureHandle texture, uint32_t& outWidth, uint32_t& outHeight) const
{
    outWidth = 0;
    outHeight = 0;
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const MetalTexture* tex = m_Textures.Get(ToGeneric(texture));
    if (tex != nullptr)
    {
        outWidth = tex->width;
        outHeight = tex->height;
    }
}

// ---------------------------------------------------------------------------
// Samplers
// ---------------------------------------------------------------------------

SamplerHandle MetalDevice::CreateSampler(const SamplerDesc& desc)
{
    if (m_Device == nullptr)
    {
        return INVALID_SAMPLER_HANDLE;
    }
    MTL::SamplerDescriptor* sd = MTL::SamplerDescriptor::alloc()->init();
    sd->setMinFilter(MetalMappings::ToMTLMinMagFilter(desc.minFilter));
    sd->setMagFilter(MetalMappings::ToMTLMinMagFilter(desc.magFilter));
    sd->setMipFilter(MetalMappings::ToMTLMipFilter(desc.mipFilter));
    sd->setSAddressMode(MetalMappings::ToMTLAddressMode(desc.addressModeU));
    sd->setTAddressMode(MetalMappings::ToMTLAddressMode(desc.addressModeV));
    sd->setRAddressMode(MetalMappings::ToMTLAddressMode(desc.addressModeW));
    sd->setLodMinClamp(desc.minLod);
    sd->setLodMaxClamp(desc.maxLod);
    sd->setMaxAnisotropy(static_cast<NS::UInteger>(std::max(1.0f, desc.maxAnisotropy)));
    // Required for writing the sampler's gpuResourceID into argument buffers.
    sd->setSupportArgumentBuffers(true);
    sd->setBorderColor(desc.borderColor == 1 ? MTL::SamplerBorderColorOpaqueWhite
                                             : MTL::SamplerBorderColorOpaqueBlack);
    if (desc.compareEnable)
    {
        sd->setCompareFunction(MetalMappings::ToMTLCompareFunction(desc.compareOp));
    }
    if (desc.debugName != nullptr)
    {
        // See CreateBuffer.
        const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
        sd->setLabel(MakeNSString(desc.debugName));
    }

    MTL::SamplerState* sampler = m_Device->newSamplerState(sd);
    sd->release();
    if (sampler == nullptr)
    {
        Logger::Log::Error("MetalDevice::CreateSampler: creation failed");
        return INVALID_SAMPLER_HANDLE;
    }

    MetalSampler wrapper{};
    wrapper.sampler = sampler;
    if (desc.debugName != nullptr)
    {
        wrapper.debugName = desc.debugName;
    }
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    return FromGeneric<SamplerTag>(m_Samplers.Create(std::move(wrapper)));
}

void MetalDevice::DestroySampler(SamplerHandle handle)
{
    EvictCachedDescriptorSetsUsing(handle);
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalSampler* sampler = m_Samplers.Get(ToGeneric(handle));
    if (sampler == nullptr)
    {
        return;
    }
    DeferRelease(sampler->sampler);
    sampler->sampler = nullptr;
    m_Samplers.Destroy(ToGeneric(handle));
}

// ---------------------------------------------------------------------------
// Pipelines
// ---------------------------------------------------------------------------

MetalDevice::StageLibraryCounts MetalDevice::GetStageLibraryCounts() const
{
    return {m_ShippedStageCount.load(std::memory_order_relaxed), m_CompiledStageCount.load(std::memory_order_relaxed),
            m_ReusedVertexCount.load(std::memory_order_relaxed)};
}

MTL::Function* MetalDevice::NewStageFunction(const std::vector<uint8_t>& source, MetalShaderStage stage,
                                             const char* rawEntry,
                                             const std::vector<const DescriptorSetLayoutDesc*>& setLayouts,
                                             const SpecializationConstants* specialization,
                                             const std::string& debugName, StageBuildTiming& timing,
                                             MetalShaderTranslation& outTranslation)
{
    auto msSince = [](std::chrono::steady_clock::time_point start) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    std::string msl;
    std::string entry = rawEntry;
    if (IsSpirvModule(source))
    {
        const PrecompiledShaderFiles files = GetPrecompiledShaderFiles();
        if (!files.MetalLibraries.empty())
        {
            const auto lookupStart = std::chrono::steady_clock::now();
            MTL::Function* shipped = m_ShippedLibraries.NewFunction(
                m_Device, files.MetalLibraries, ComputeMetalLibraryOptionsHash(MetalFastMathEnabled()),
                ComputeTranslationHash(source, stage, setLayouts, specialization), outTranslation);
            timing.LibraryMs += msSince(lookupStart);
            if (shipped != nullptr)
            {
                m_ShippedStageCount.fetch_add(1, std::memory_order_relaxed);
                ++timing.ShippedStages;
                return shipped;
            }
        }
        const auto translateStart = std::chrono::steady_clock::now();
        outTranslation = TranslateSpirvToMsl(source, stage, setLayouts, specialization);
        timing.TranslateMs += msSince(translateStart);
        if (!outTranslation.Success)
        {
            Logger::Log::Error("MetalDevice: SPIR-V->MSL translation failed for '{}': {}", debugName,
                               outTranslation.Error);
            DumpMslTo("ge_msl_translate_fail_", outTranslation.Error, debugName);
            return nullptr;
        }
        msl = std::move(outTranslation.Msl);
        entry = outTranslation.EntryPoint;
        if (ShouldDumpAllMsl())
        {
            static constexpr const char* kDumpPrefixes[] = {"ge_msl_vs_", "ge_msl_fs_", "ge_msl_cs_", "ge_msl_ms_",
                                                            "ge_msl_os_"};
            DumpMslTo(kDumpPrefixes[static_cast<size_t>(stage)], msl, debugName);
        }
    }
    else
    {
        msl.assign(reinterpret_cast<const char*>(source.data()), source.size());
    }
    if (stage == MetalShaderStage::Vertex)
    {
        if (MTL::Function* cached = m_VertexFunctions.Acquire(msl, entry))
        {
            m_ReusedVertexCount.fetch_add(1, std::memory_order_relaxed);
            return cached;
        }
    }

    NS::Error* error = nullptr;
    MTL::CompileOptions* compileOptions = MakeMetalCompileOptions();
    const auto libraryStart = std::chrono::steady_clock::now();
    MTL::Library* library = m_Device->newLibrary(MakeNSString(msl), compileOptions, &error);
    timing.LibraryMs += msSince(libraryStart);
    compileOptions->release();
    m_CompiledStageCount.fetch_add(1, std::memory_order_relaxed);
    if (library == nullptr)
    {
        Logger::Log::Error("MetalDevice: MSL compile failed for '{}': {}", debugName,
                           error != nullptr ? error->localizedDescription()->utf8String() : "unknown error");
        DumpFailedMsl(msl, debugName);
        return nullptr;
    }
    MTL::Function* fn = NewSpecializedFunction(library, entry.c_str());
    library->release();
    if (fn == nullptr)
    {
        Logger::Log::Error("MetalDevice: entry point '{}' not found in MSL source for '{}'", entry, debugName);
    }
    else if (stage == MetalShaderStage::Vertex)
    {
        m_VertexFunctions.Remember(std::move(msl), std::move(entry), fn);
    }
    return fn;
}

PipelineHandle MetalDevice::CreateConcreteGraphicsPipeline(const GraphicsPipelineDesc& gd, const PipelineFormatKey& fk)
{
    // Pipeline builds run on job workers, which have no autorelease pool of their
    // own: without this one the autoreleased MSL source string (MakeNSString) and
    // compile errors of every worker-side build stay alive until the thread exits.
    const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
    const bool isMesh = (gd.Kind == GraphicsPipelineKind::MeshFragment);
    if (m_Device == nullptr)
    {
        return INVALID_PIPELINE_HANDLE;
    }
    if (isMesh ? (!gd.MeshShader || gd.MeshShader->empty())
               : (!gd.VertexShader || gd.VertexShader->empty()))
    {
        return INVALID_PIPELINE_HANDLE;
    }

    const std::vector<DescriptorSetLayoutDesc> layoutValues = CopyDescriptorSetLayouts(gd.DescriptorSetLayouts);
    std::vector<const DescriptorSetLayoutDesc*> setLayouts;
    setLayouts.reserve(layoutValues.size());
    for (const DescriptorSetLayoutDesc& layout : layoutValues)
    {
        setLayouts.push_back(&layout);
    }
    const SpecializationConstants* specialization =
        gd.Specialization.has_value() ? &gd.Specialization.value() : nullptr;

    const auto creationStart = std::chrono::steady_clock::now();
    StageBuildTiming timing;
    std::vector<MetalWrittenBinding> writtenStorage;
    // Mesh stage's workgroup size (threads per mesh threadgroup), captured during
    // translation for DrawMeshTasks. Defaults to 1 for hand-written MSL.
    uint32_t meshThreadsX = 1, meshThreadsY = 1, meshThreadsZ = 1;
    auto msSince = [](std::chrono::steady_clock::time_point start) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };

    // Each stage is either SPIR-V (a shipped library, or translated through SPIRV-Cross; entry
    // "main0") or raw MSL text (bring-up/test path, entry "<stage>_main").
    auto compileStage = [&](const std::vector<uint8_t>& source, MetalShaderStage stage,
                            const char* rawEntry) -> MTL::Function* {
        MetalShaderTranslation translation;
        MTL::Function* fn =
            NewStageFunction(source, stage, rawEntry, setLayouts, specialization, gd.DebugName, timing, translation);
#ifndef NDEBUG
        if (fn != nullptr && IsSpirvModule(source))
        {
            AppendWrittenStorageBindings(source, writtenStorage);
        }
#endif
        if (stage == MetalShaderStage::Mesh)
        {
            meshThreadsX = std::max(1u, translation.LocalSizeX);
            meshThreadsY = std::max(1u, translation.LocalSizeY);
            meshThreadsZ = std::max(1u, translation.LocalSizeZ);
        }
        return fn;
    };

    MTL::RenderPipelineState* pso = nullptr;
    if (isMesh)
    {
        // Mesh pipeline: object (optional amplification) + mesh + fragment, built
        // through MTL::MeshRenderPipelineDescriptor instead of the vertex path.
        MTL::Function* meshFn = compileStage(*gd.MeshShader, MetalShaderStage::Mesh, "mesh_main");
        if (meshFn == nullptr)
        {
            return INVALID_PIPELINE_HANDLE;
        }
        MTL::Function* objectFn = nullptr;
        if (gd.AmplificationShader && !gd.AmplificationShader->empty())
        {
            objectFn = compileStage(*gd.AmplificationShader, MetalShaderStage::Object, "object_main");
            if (objectFn == nullptr)
            {
                meshFn->release();
                return INVALID_PIPELINE_HANDLE;
            }
        }
        MTL::Function* meshFragmentFn = nullptr;
        if (gd.PixelShader && !gd.PixelShader->empty())
        {
            meshFragmentFn = compileStage(*gd.PixelShader, MetalShaderStage::Fragment, "fragment_main");
            if (meshFragmentFn == nullptr)
            {
                meshFn->release();
                if (objectFn != nullptr) objectFn->release();
                return INVALID_PIPELINE_HANDLE;
            }
        }

        MTL::MeshRenderPipelineDescriptor* md = MTL::MeshRenderPipelineDescriptor::alloc()->init();
        if (objectFn != nullptr) md->setObjectFunction(objectFn);
        md->setMeshFunction(meshFn);
        if (meshFragmentFn != nullptr) md->setFragmentFunction(meshFragmentFn);
        // Required for mesh pipelines: the max threads a mesh (and object)
        // threadgroup may launch. Derived from the shader's workgroup size; a
        // mesh-only pipeline keeps a single-thread object stage.
        md->setMaxTotalThreadsPerMeshThreadgroup(
            std::max(1u, meshThreadsX * meshThreadsY * meshThreadsZ));
        if (!gd.DebugName.empty()) md->setLabel(MakeNSString(gd.DebugName));
        md->setRasterSampleCount(std::max<uint8_t>(1, fk.RasterizationSamples));
        for (uint8_t i = 0; i < fk.ColorCount && i < PipelineFormatKey::kMaxColors; ++i)
        {
            MTL::RenderPipelineColorAttachmentDescriptor* att = md->colorAttachments()->object(i);
            att->setPixelFormat(MetalMappings::ToMTLPixelFormat(fk.ColorFormats[i]));
            if (i < gd.ColorBlend.attachments.size())
            {
                const ColorBlendAttachmentState& blend = gd.ColorBlend.attachments[i];
                att->setBlendingEnabled(blend.blendEnable);
                att->setSourceRGBBlendFactor(MetalMappings::ToMTLBlendFactor(blend.srcColorBlendFactor));
                att->setDestinationRGBBlendFactor(MetalMappings::ToMTLBlendFactor(blend.dstColorBlendFactor));
                att->setRgbBlendOperation(MetalMappings::ToMTLBlendOperation(blend.colorBlendOp));
                att->setSourceAlphaBlendFactor(MetalMappings::ToMTLBlendFactor(blend.srcAlphaBlendFactor));
                att->setDestinationAlphaBlendFactor(MetalMappings::ToMTLBlendFactor(blend.dstAlphaBlendFactor));
                att->setAlphaBlendOperation(MetalMappings::ToMTLBlendOperation(blend.alphaBlendOp));
                att->setWriteMask(MetalMappings::ToMTLColorWriteMask(blend.colorWriteMask));
            }
        }
        if (static_cast<uint32_t>(fk.DepthFormat) != 0)
            md->setDepthAttachmentPixelFormat(MetalMappings::ToMTLPixelFormat(fk.DepthFormat));
        md->setStencilAttachmentPixelFormat(StencilPixelFormat(fk));

        NS::Error* meshError = nullptr;
        pso = m_Device->newRenderPipelineState(md, MTL::PipelineOptionNone, nullptr, &meshError);
        md->release();
        meshFn->release();
        if (objectFn != nullptr) objectFn->release();
        if (meshFragmentFn != nullptr) meshFragmentFn->release();
        if (pso == nullptr)
        {
            Logger::Log::Error("MetalDevice: mesh pipeline creation failed for '{}': {}", gd.DebugName,
                               meshError != nullptr ? meshError->localizedDescription()->utf8String() : "unknown error");
            return INVALID_PIPELINE_HANDLE;
        }
    }
    else
    {
    MTL::Function* vertexFn = compileStage(*gd.VertexShader, MetalShaderStage::Vertex, "vertex_main");
    if (vertexFn == nullptr)
    {
        return INVALID_PIPELINE_HANDLE;
    }
    MTL::Function* fragmentFn = nullptr;
    if (gd.PixelShader && !gd.PixelShader->empty())
    {
        fragmentFn = compileStage(*gd.PixelShader, MetalShaderStage::Fragment, "fragment_main");
        if (fragmentFn == nullptr)
        {
            vertexFn->release();
            return INVALID_PIPELINE_HANDLE;
        }
    }
    NS::Error* error = nullptr;

    MTL::RenderPipelineDescriptor* pd = MTL::RenderPipelineDescriptor::alloc()->init();
    pd->setVertexFunction(vertexFn);
    if (fragmentFn != nullptr)
    {
        pd->setFragmentFunction(fragmentFn);
    }
    if (!gd.DebugName.empty())
    {
        pd->setLabel(MakeNSString(gd.DebugName));
    }
    pd->setRasterSampleCount(std::max<uint8_t>(1, fk.RasterizationSamples));
    pd->setAlphaToCoverageEnabled(gd.ColorBlend.alphaToCoverageEnable);
    // Metal requires an explicit input primitive topology class for layered rendering
    // (vertex shaders that write [[render_target_array_index]]).
    pd->setInputPrimitiveTopology(MetalMappings::ToMTLPrimitiveTopologyClass(gd.Topology));
    // DrawIndexedIndirectCount runs indirect command buffer commands that
    // inherit this pipeline from the render encoder; Metal requires the
    // pipeline to opt in, and any graphics pipeline may issue such a draw.
    pd->setSupportIndirectCommandBuffers(true);

    for (uint8_t i = 0; i < fk.ColorCount && i < PipelineFormatKey::kMaxColors; ++i)
    {
        MTL::RenderPipelineColorAttachmentDescriptor* att = pd->colorAttachments()->object(i);
        att->setPixelFormat(MetalMappings::ToMTLPixelFormat(fk.ColorFormats[i]));
        if (i < gd.ColorBlend.attachments.size())
        {
            const ColorBlendAttachmentState& blend = gd.ColorBlend.attachments[i];
            att->setBlendingEnabled(blend.blendEnable);
            att->setSourceRGBBlendFactor(MetalMappings::ToMTLBlendFactor(blend.srcColorBlendFactor));
            att->setDestinationRGBBlendFactor(MetalMappings::ToMTLBlendFactor(blend.dstColorBlendFactor));
            att->setRgbBlendOperation(MetalMappings::ToMTLBlendOperation(blend.colorBlendOp));
            att->setSourceAlphaBlendFactor(MetalMappings::ToMTLBlendFactor(blend.srcAlphaBlendFactor));
            att->setDestinationAlphaBlendFactor(MetalMappings::ToMTLBlendFactor(blend.dstAlphaBlendFactor));
            att->setAlphaBlendOperation(MetalMappings::ToMTLBlendOperation(blend.alphaBlendOp));
            att->setWriteMask(MetalMappings::ToMTLColorWriteMask(blend.colorWriteMask));
        }
    }
    if (static_cast<uint32_t>(fk.DepthFormat) != 0)
    {
        pd->setDepthAttachmentPixelFormat(MetalMappings::ToMTLPixelFormat(fk.DepthFormat));
    }
    pd->setStencilAttachmentPixelFormat(StencilPixelFormat(fk));

    if (!gd.VertexAttributes.empty())
    {
        // Vertex buffers live at the top of Metal's buffer table (29 - slot)
        // so the low indices stay free for descriptor-set argument buffers.
        MTL::VertexDescriptor* vd = MTL::VertexDescriptor::alloc()->init();
        for (const VertexInputAttribute& attr : gd.VertexAttributes)
        {
            MTL::VertexAttributeDescriptor* a = vd->attributes()->object(attr.location);
            a->setFormat(MetalMappings::ToMTLVertexFormat(attr.format));
            a->setOffset(attr.offset);
            a->setBufferIndex(MetalVertexBufferIndex(attr.binding));
        }
        for (const VertexInputBinding& binding : gd.VertexBindings)
        {
            // A layout for a buffer no attribute reads aborts pipeline creation in Metal's
            // vertex descriptor; Vulkan accepts such a binding, and the shared depth variants
            // keep the bindings of streams their shaders do not read (Joints1 / Weights1).
            const bool read = std::any_of(gd.VertexAttributes.begin(), gd.VertexAttributes.end(),
                                          [&binding](const VertexInputAttribute& attr)
                                          { return attr.binding == binding.binding; });
            if (!read)
            {
                continue;
            }
            MTL::VertexBufferLayoutDescriptor* layout = vd->layouts()->object(MetalVertexBufferIndex(binding.binding));
            layout->setStride(binding.stride);
            layout->setStepFunction(binding.inputRate == 0 ? MTL::VertexStepFunctionPerVertex
                                                           : MTL::VertexStepFunctionPerInstance);
        }
        pd->setVertexDescriptor(vd);
        vd->release();
    }

    error = nullptr;
    const auto psoStart = std::chrono::steady_clock::now();
    pso = m_Device->newRenderPipelineState(pd, &error);
    if (DumpPipelineTiming())
    {
        Logger::Log::Warning(
            "MetalPipelineTiming: '{}' total={:.1f}ms translate={:.1f}ms library={:.1f}ms pso={:.1f}ms shipped={}",
            gd.DebugName, msSince(creationStart), timing.TranslateMs, timing.LibraryMs, msSince(psoStart),
            timing.ShippedStages);
    }
    pd->release();
    vertexFn->release();
    if (fragmentFn != nullptr)
    {
        fragmentFn->release();
    }
    if (pso == nullptr)
    {
        Logger::Log::Error("MetalDevice: render pipeline creation failed for '{}': {}", gd.DebugName,
                           error != nullptr ? error->localizedDescription()->utf8String() : "unknown error");
        return INVALID_PIPELINE_HANDLE;
    }
    } // end vertex-fragment path

    MetalPipeline wrapper{};
    wrapper.renderPipeline = pso;
    wrapper.type = PipelineType::Graphics;
    wrapper.isMeshPipeline = isMesh;
    if (isMesh)
    {
        wrapper.localSizeX = meshThreadsX;
        wrapper.localSizeY = meshThreadsY;
        wrapper.localSizeZ = meshThreadsZ;
    }
    wrapper.formatKey = fk;
    wrapper.setLayouts.reserve(layoutValues.size());
    wrapper.writtenStorage = std::move(writtenStorage);
    wrapper.primitiveType = MetalMappings::ToMTLPrimitiveType(gd.Topology);
    wrapper.cullMode = MetalMappings::ToMTLCullMode(gd.Rasterization.cullMode);
    wrapper.winding = MetalMappings::ToMTLWinding(gd.Rasterization.frontFace);
    wrapper.fillMode = MetalMappings::ToMTLFillMode(gd.Rasterization.polygonMode);
    wrapper.depthBiasEnable = gd.Rasterization.depthBiasEnable;
    wrapper.depthBiasConstant = gd.Rasterization.depthBiasConstantFactor;
    wrapper.depthBiasSlope = gd.Rasterization.depthBiasSlopeFactor;
    wrapper.depthBiasClamp = gd.Rasterization.depthBiasClamp;
    wrapper.depthClipMode = gd.Rasterization.depthClampEnable ? MTL::DepthClipModeClamp
                                                              : MTL::DepthClipModeClip;
    wrapper.debugName = gd.DebugName;

    // Always build a depth-stencil state, even when both test and write are off.
    // A null state would leave the render encoder on whatever DSS the previous
    // draw in the pass bound (e.g. the depth-testing grid that shares the gizmo
    // overlay pass), so a depth-disabled draw like the transform gizmo would
    // inherit that test and get occluded by scene geometry. (Vulkan never hits
    // this because depthTestEnable lives in the PSO itself.) depthTestEnable=false
    // maps to CompareFunctionAlways — no effective test — and the read-only-depth
    // bind path also reads wrapper.depthCompare, so it must be Always too.
    wrapper.depthCompare = gd.DepthStencil.depthTestEnable
                               ? MetalMappings::ToMTLCompareFunction(gd.DepthStencil.depthCompareOp)
                               : MTL::CompareFunctionAlways;
    {
        MTL::DepthStencilDescriptor* dsd = MTL::DepthStencilDescriptor::alloc()->init();
        dsd->setDepthCompareFunction(wrapper.depthCompare);
        dsd->setDepthWriteEnabled(gd.DepthStencil.depthWriteEnable);
        wrapper.depthStencilState = m_Device->newDepthStencilState(dsd);
        dsd->release();
    }
    if (ShouldDumpAllMsl())
    {
        Logger::Log::Warning(
            "MetalPipelineDSS '{}': test={} write={} compare={} biasEnable={} biasConst={} biasSlope={}",
            gd.DebugName, gd.DepthStencil.depthTestEnable, gd.DepthStencil.depthWriteEnable,
            static_cast<int>(gd.DepthStencil.depthCompareOp), gd.Rasterization.depthBiasEnable,
            gd.Rasterization.depthBiasConstantFactor, gd.Rasterization.depthBiasSlopeFactor);
    }

    wrapper.pushConstantSize = gd.PushConstants.Size;
    wrapper.pushConstantStagesMask = gd.PushConstants.StageMask;
    for (const NamedPushConstantRange& range : gd.NamedPushConstantRanges)
    {
        wrapper.pushRanges.push_back({range.Name, range.Offset, range.Size, range.StageMask});
    }

    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    for (const DescriptorSetLayoutDesc& layout : layoutValues)
    {
        wrapper.setLayouts.push_back(&ArgumentBufferLayoutForLocked(layout));
    }
    return FromGeneric<PipelineTag>(m_Pipelines.Create(std::move(wrapper)));
}

PipelineHandle MetalDevice::CreateConcreteComputePipeline(const ComputePipelineDesc& cd)
{
    // See CreateConcreteGraphicsPipeline.
    const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
    if (m_Device == nullptr || !cd.ComputeShader || cd.ComputeShader->empty())
    {
        return INVALID_PIPELINE_HANDLE;
    }

    const auto creationStart = std::chrono::steady_clock::now();
    uint32_t localSizeX = 0;
    uint32_t localSizeY = 0;
    uint32_t localSizeZ = 0;
    std::vector<MetalWrittenBinding> writtenStorage;
    const std::vector<DescriptorSetLayoutDesc> layoutValues = CopyDescriptorSetLayouts(cd.DescriptorSetLayouts);
    std::vector<const DescriptorSetLayoutDesc*> setLayouts;
    setLayouts.reserve(layoutValues.size());
    for (const DescriptorSetLayoutDesc& layout : layoutValues)
    {
        setLayouts.push_back(&layout);
    }
    const SpecializationConstants* specialization =
        cd.Specialization.has_value() ? &cd.Specialization.value() : nullptr;
    StageBuildTiming timing;
    MetalShaderTranslation translation;
    MTL::Function* fn = NewStageFunction(*cd.ComputeShader, MetalShaderStage::Compute, "compute_main", setLayouts,
                                         specialization, cd.DebugName, timing, translation);
    if (fn == nullptr)
    {
        return INVALID_PIPELINE_HANDLE;
    }
#ifndef NDEBUG
    if (IsSpirvModule(*cd.ComputeShader))
    {
        AppendWrittenStorageBindings(*cd.ComputeShader, writtenStorage);
    }
#endif
    localSizeX = translation.LocalSizeX;
    localSizeY = translation.LocalSizeY;
    localSizeZ = translation.LocalSizeZ;

    NS::Error* error = nullptr;
    const auto psoStart = std::chrono::steady_clock::now();
    MTL::ComputePipelineState* pso = m_Device->newComputePipelineState(fn, &error);
    fn->release();
    if (DumpPipelineTiming())
    {
        const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
        const auto now = std::chrono::steady_clock::now();
        Logger::Log::Warning("MetalPipelineTiming: compute '{}' total={:.1f}ms translate={:.1f}ms library={:.1f}ms "
                             "pso={:.1f}ms shipped={}",
                             cd.DebugName, ms(creationStart, now), timing.TranslateMs, timing.LibraryMs,
                             ms(psoStart, now), timing.ShippedStages);
    }
    if (pso == nullptr)
    {
        Logger::Log::Error("MetalDevice: compute pipeline creation failed for '{}': {}", cd.DebugName,
                           error != nullptr ? error->localizedDescription()->utf8String() : "unknown error");
        return INVALID_PIPELINE_HANDLE;
    }

    MetalPipeline wrapper{};
    wrapper.computePipeline = pso;
    wrapper.type = PipelineType::Compute;
    wrapper.setLayouts.reserve(layoutValues.size());
    wrapper.writtenStorage = std::move(writtenStorage);
    wrapper.usesDeviceAddresses = !IsSpirvModule(*cd.ComputeShader) || SpirvUsesDeviceAddresses(*cd.ComputeShader);
    wrapper.localSizeX = localSizeX;
    wrapper.localSizeY = localSizeY;
    wrapper.localSizeZ = localSizeZ;
    wrapper.debugName = cd.DebugName;
    wrapper.pushConstantSize = cd.PushConstants.Size;
    wrapper.pushConstantStagesMask = cd.PushConstants.StageMask;
    for (const NamedPushConstantRange& range : cd.NamedPushConstantRanges)
    {
        wrapper.pushRanges.push_back({range.Name, range.Offset, range.Size, range.StageMask});
    }

    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    for (const DescriptorSetLayoutDesc& layout : layoutValues)
    {
        wrapper.setLayouts.push_back(&ArgumentBufferLayoutForLocked(layout));
    }
    return FromGeneric<PipelineTag>(m_Pipelines.Create(std::move(wrapper)));
}

void MetalDevice::DestroyPipeline(PipelineHandle handle)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalPipeline* pipeline = m_Pipelines.Get(ToGeneric(handle));
    if (pipeline == nullptr)
    {
        return;
    }
    DeferRelease(pipeline->renderPipeline);
    DeferRelease(pipeline->computePipeline);
    DeferRelease(pipeline->depthStencilState);
    pipeline->renderPipeline = nullptr;
    pipeline->computePipeline = nullptr;
    pipeline->depthStencilState = nullptr;
    m_Pipelines.Destroy(ToGeneric(handle));
}

// ---------------------------------------------------------------------------
// Descriptor sets — Metal 3 argument buffers (Tier2 raw 8-byte slot encoding)
// ---------------------------------------------------------------------------

namespace
{
// Bytes of the entries of a table with `slotCount` resource slots: one per slot, then the sizes'
// address at SizeConstantsSlot, which is slotCount (MetalShaderTranslator reserves that id for
// SPIRV-Cross's kBufferSizeBufferBinding). The 4-byte sizes, one per slot, follow the entries.
size_t ArgumentTableEntryBytes(uint32_t slotCount)
{
    return (static_cast<size_t>(slotCount) + 1) * sizeof(uint64_t);
}

size_t ArgumentTableBytes(uint32_t slotCount)
{
    return ArgumentTableEntryBytes(slotCount) + std::max<size_t>(1, slotCount) * sizeof(uint32_t);
}

// Points `set` at its zeroed table at `data` (GPU address `gpuAddress`) and
// stores the sizes' address in the size-constants entry.
void AttachArgumentTable(MetalDescriptorSet& set, uint8_t* data, uint64_t gpuAddress)
{
    const size_t entryBytes = ArgumentTableEntryBytes(set.layout->TotalSlotCount);
    set.entries = reinterpret_cast<uint64_t*>(data);
    set.sizeConstants = reinterpret_cast<uint32_t*>(data + entryBytes);
    set.entries[set.layout->SizeConstantsSlot] = gpuAddress + entryBytes;
}

// The flags that a buffer of `usage` adds to its resident. Only a storage binding adds flags.
MetalResidentFlags StorageResidentFlags(DescriptorType type, BufferUsage usage)
{
    MetalResidentFlags flags = MetalResidentFlags::None;
    if (type != DescriptorType::StorageBuffer)
    {
        return flags;
    }
    if ((usage & BufferUsage::Indirect) != BufferUsage::None)
    {
        flags |= MetalResidentFlags::IndirectArguments;
    }
    if ((usage & BufferUsage::ShaderDeviceAddress) != BufferUsage::None)
    {
        flags |= MetalResidentFlags::DeviceAddressStorage;
    }
    return flags;
}
} // namespace

const MetalArgumentBufferLayout& MetalDevice::ArgumentBufferLayoutForLocked(const DescriptorSetLayoutDesc& desc)
{
    std::unique_ptr<const MetalArgumentBufferLayout>& layout =
        m_ArgumentBufferLayouts.GetOrInsert(HashDescriptorSetLayoutDesc(desc));
    if (layout == nullptr)
    {
        layout = std::make_unique<const MetalArgumentBufferLayout>(ComputeMetalArgumentBufferLayout(desc));
    }
    return *layout;
}

DescriptorSetHandle MetalDevice::CreateDescriptorSet(const DescriptorSetDesc& desc)
{
    if (m_Device == nullptr)
    {
        return DescriptorSetHandle{};
    }
    // The slot count comes from the desc alone. Thus the table size and the buffer of a persistent
    // set are made before the lock.
    const uint32_t slotCount = MetalArgumentSlotCount(desc.layout);
    const size_t tableBytes = ArgumentTableBytes(slotCount);
    MTL::Buffer* persistentBuffer = nullptr;
    if (!desc.transient)
    {
        persistentBuffer = m_Device->newBuffer(tableBytes, MTL::ResourceStorageModeShared);
        if (persistentBuffer == nullptr)
        {
            return DescriptorSetHandle{};
        }
        if (desc.debugName != nullptr)
        {
            // See CreateBuffer.
            const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
            persistentBuffer->setLabel(NS::String::string(desc.debugName, NS::UTF8StringEncoding));
        }
        std::memset(persistentBuffer->contents(), 0, tableBytes);
    }

    // The only lock of a create. A transient set reads the frame slot once under it: the slot
    // indexes both the arena and the set list, and RecycleFrameSlot recycles both under this lock.
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    // A destroyed set of the same slot count gives its storage, so the fills below do not allocate.
    MetalDescriptorSet set{};
    std::vector<MetalDescriptorSet>& released = m_ReleasedDescriptorSets.GetOrInsert(slotCount);
    if (!released.empty())
    {
        set = std::move(released.back());
        released.pop_back();
        // Released storage is empty, so a slot or a name that this set does not write stays empty.
        assert(set.residentResources.Empty() && set.residentFlags.Empty() && set.extraResidentReads.empty() &&
               set.debugName.empty());
    }
    set.transient = desc.transient;
    MarkResidentsChangedLocked(set);
    set.residentResources.Resize(slotCount, nullptr);
    set.residentFlags.Resize(slotCount, MetalResidentFlags::None);
    if (desc.debugName != nullptr)
    {
        set.debugName = desc.debugName;
    }
    set.layout = &ArgumentBufferLayoutForLocked(desc.layout);
    // A hash collision with another desc gives a layout of another size, and the residents would be too short.
    assert(set.layout->TotalSlotCount == slotCount);
    if (ShouldDumpAllMsl() && desc.debugName != nullptr)
    {
        std::string mapping;
        for (const MetalArgumentSlot& slot : set.layout->Slots)
        {
            mapping += " b" + std::to_string(slot.Binding) + "(t" + std::to_string(slot.Type == DescriptorType::UniformBuffer ? 0 : static_cast<int>(slot.Type)) +
                       ",buf=" + std::to_string(slot.BufferId) + ",tex=" + std::to_string(slot.TextureId) +
                       ",smp=" + std::to_string(slot.SamplerId) + ",n=" + std::to_string(slot.Count) + ")";
        }
        Logger::Log::Warning("MetalSetLayout '{}': total={}{}", desc.debugName, set.layout->TotalSlotCount, mapping);
    }
    if (!desc.transient)
    {
        set.argumentBuffer = persistentBuffer;
        set.ownsArgumentBuffer = true;
        AttachArgumentTable(set, static_cast<uint8_t*>(persistentBuffer->contents()), persistentBuffer->gpuAddress());
        return ToStrongHandle<DescriptorSetTag>(m_DescriptorSets.Create(std::move(set)));
    }

    const uint32_t frameSlot = m_FrameIndex.load(std::memory_order_relaxed);
    const MetalTransientDescriptorArena::Allocation table =
        m_TransientDescriptorArenas[frameSlot].Allocate(*m_Device, tableBytes);
    if (table.Buffer == nullptr)
    {
        return DescriptorSetHandle{};
    }
    set.argumentBuffer = table.Buffer;
    set.argumentOffset = table.Offset;
    AttachArgumentTable(set, table.Data, table.GpuAddress);
    const DescriptorSetHandle handle = ToStrongHandle<DescriptorSetTag>(m_DescriptorSets.Create(std::move(set)));
    m_TransientDescriptorSets[frameSlot].push_back(handle);
    return handle;
}

void MetalDevice::UpdateDescriptorSet(DescriptorSetHandle descriptorSet, const DescriptorSetUpdate& update)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    MetalDescriptorSet* set = m_DescriptorSets.Get(ToGenerationalHandle<::GenerationalVector::Handle>(descriptorSet));
    if (set == nullptr || set->entries == nullptr)
    {
        return;
    }
    const MetalArgumentSlot* slot = set->layout->FindBinding(update.binding);
    if (slot == nullptr)
    {
        Logger::Log::Error("MetalDevice::UpdateDescriptorSet: binding {} not in layout", update.binding);
        return;
    }
    uint64_t* entries = set->entries;
    MarkResidentsChangedLocked(*set);

    const MetalResidentFlags slotFlags = slot->Writable ? MetalResidentFlags::Writable : MetalResidentFlags::None;
    uint32_t* sizeConstants = set->sizeConstants;
    const size_t bufferCount = update.buffers.size();
    for (size_t i = 0; i < bufferCount && slot->BufferId != MetalArgumentSlot::kUnused; ++i)
    {
        MetalBuffer* buf = m_Buffers.Get(ToGeneric(update.buffers[i]));
        if (buf == nullptr || buf->buffer == nullptr)
        {
            continue;
        }
        const size_t offset = i < update.bufferOffsets.size() ? update.bufferOffsets[i] : 0;
        const size_t range = i < update.bufferRanges.size() && update.bufferRanges[i] > 0
                                 ? update.bufferRanges[i]
                                 : buf->size - offset;
        const uint32_t slotId = slot->BufferId + update.arrayElement + static_cast<uint32_t>(i);
        entries[slotId] = buf->buffer->gpuAddress() + offset;
        if (slotId < set->layout->TotalSlotCount)
        {
            sizeConstants[slotId] = static_cast<uint32_t>(range);
        }
        set->SetResident(slotId, buf->buffer, slotFlags | StorageResidentFlags(update.type, buf->usage));
    }

    const bool useViews = !update.textureViews.empty();
    const size_t textureCount = useViews ? update.textureViews.size() : update.textures.size();
    for (size_t i = 0; i < textureCount && slot->TextureId != MetalArgumentSlot::kUnused; ++i)
    {
        MTL::Texture* texture = nullptr;
        if (useViews)
        {
            MetalTextureView* view = m_TextureViews.Get(ToGeneric(update.textureViews[i]));
            texture = view != nullptr ? view->view : nullptr;
        }
        else
        {
            MetalTexture* tex = m_Textures.Get(ToGeneric(update.textures[i]));
            texture = tex != nullptr ? tex->texture : nullptr;
        }
        if (texture == nullptr)
        {
            continue;
        }
        const uint32_t slotId = slot->TextureId + update.arrayElement + static_cast<uint32_t>(i);
        entries[slotId] = texture->gpuResourceID()._impl;
        set->SetResident(slotId, texture, slotFlags);
    }

    if (slot->AccelerationStructureId != MetalArgumentSlot::kUnused &&
        !update.accelerationStructures.empty())
    {
        if (m_AccelerationStructures == nullptr)
        {
            Logger::Log::Error(
                "MetalDevice::UpdateDescriptorSet: acceleration-structure write at binding {} on a device "
                "with no AS backend",
                update.binding);
            return;
        }
        for (size_t i = 0; i < update.accelerationStructures.size(); ++i)
        {
            // GetTlasDeviceAddress is the slot's MTLResourceID on this backend
            // (MetalAccelerationStructures.h documents the deliberate naming
            // mismatch) — exactly the 8 bytes an argument-buffer
            // raytracing::acceleration_structure member reads.
            const uint64_t resourceId =
                m_AccelerationStructures->GetTlasDeviceAddress(update.accelerationStructures[i]);
            if (resourceId == 0)
            {
                const ::GenerationalVector::Handle tlasHandle =
                    ToGenerationalHandle<::GenerationalVector::Handle>(update.accelerationStructures[i]);
                Logger::Log::Error(
                    "MetalDevice::UpdateDescriptorSet: TLAS slot {} (gen {}) has no acceleration structure yet "
                    "(binding {})",
                    tlasHandle.Index(), tlasHandle.Generation(), update.binding);
                continue;
            }
            const uint32_t slotId =
                slot->AccelerationStructureId + update.arrayElement + static_cast<uint32_t>(i);
            entries[slotId] = resourceId;
            m_AccelerationStructures->CollectTlasResidentResources(update.accelerationStructures[i],
                                                                   set->extraResidentReads);
        }
    }

    for (size_t i = 0; i < update.samplers.size() && slot->SamplerId != MetalArgumentSlot::kUnused; ++i)
    {
        MetalSampler* sampler = m_Samplers.Get(ToGeneric(update.samplers[i]));
        if (sampler == nullptr || sampler->sampler == nullptr)
        {
            continue;
        }
        const uint32_t slotId = slot->SamplerId + update.arrayElement + static_cast<uint32_t>(i);
        entries[slotId] = sampler->sampler->gpuResourceID()._impl;
        // Samplers need no residency.
    }
}

void MetalDevice::DestroyDescriptorSet(DescriptorSetHandle descriptorSet)
{
    std::lock_guard<std::recursive_mutex> lock(m_ResourceMutex);
    const ::GenerationalVector::Handle raw = ToGenerationalHandle<::GenerationalVector::Handle>(descriptorSet);
    MetalDescriptorSet* set = m_DescriptorSets.Get(raw);
    if (set == nullptr)
    {
        return;
    }
    if (set->ownsArgumentBuffer)
    {
        DeferRelease(set->argumentBuffer);
    }
    set->argumentBuffer = nullptr;
    set->entries = nullptr;
    set->sizeConstants = nullptr;
    m_ReleasedDescriptorSets.GetOrInsert(set->layout->TotalSlotCount).push_back(set->ReleaseStorage());
    m_DescriptorSets.Destroy(raw);
}

} // namespace Rendering
} // namespace GameEngine
