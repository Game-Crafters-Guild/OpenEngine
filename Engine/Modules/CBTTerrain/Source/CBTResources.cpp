#include "CBTTerrain/CBTResources.h"

#include <algorithm>

#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTSphereFaceMap.h"

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Logger/Logger.h"

#include <cassert>
#include <cmath>
#include <cstring>

namespace GameEngine::CBTTerrain
{

using namespace GameEngine::Rendering;

namespace
{
// Per-binding element byte size (std430). Multiplied by the count below to size
// each buffer. Non-per-bisector buffers use a fixed word count.
struct BufferSpec
{
    uint64_t bytes;
    uint32_t extraUsage; // beyond Storage | TransferSrc | TransferDst
    const char* name;
};

BufferSpec SpecFor(CBTBinding binding, uint32_t p)
{
    const uint64_t P = p;
    switch (binding)
    {
    case CBTBinding::HeapID:          return {P * sizeof(uint64_t), 0, "CBT.HeapID"};
    case CBTBinding::NeighborsA:      return {P * sizeof(CBTNeighbors), 0, "CBT.NeighborsA"};
    case CBTBinding::NeighborsB:      return {P * sizeof(CBTNeighbors), 0, "CBT.NeighborsB"};
    case CBTBinding::BisectorData:    return {P * sizeof(CBTBisectorData), 0, "CBT.BisectorData"};
    case CBTBinding::Bitfield:        return {static_cast<uint64_t>(CBTBitfieldWords(p)) * 4u, 0, "CBT.Bitfield"};
    case CBTBinding::SumTree:         return {static_cast<uint64_t>(CBTSumTreeWords(p)) * 4u, 0, "CBT.SumTree"};
    case CBTBinding::WorkQueue:       return {static_cast<uint64_t>(WQElementCount(p)) * 4u, 0, "CBT.WorkQueue"};
    case CBTBinding::IndirectDispatch: return {kIndirectDispatchWords * 4u,
                                               static_cast<uint32_t>(BufferUsage::Indirect), "CBT.IndirectDispatch"};
    case CBTBinding::IndirectDraw:    return {kIndirectDrawWords * 4u,
                                               static_cast<uint32_t>(BufferUsage::Indirect), "CBT.IndirectDraw"};
    case CBTBinding::IndicesAll:      return {P * sizeof(uint32_t), 0, "CBT.IndicesAll"};
    case CBTBinding::IndicesVisible:  return {P * sizeof(uint32_t), 0, "CBT.IndicesVisible"};
    case CBTBinding::IndicesModified: return {P * sizeof(uint32_t), 0, "CBT.IndicesModified"};
    case CBTBinding::CurrentVertex:   return {P * sizeof(CBTVertexData), 0, "CBT.CurrentVertex"};
    case CBTBinding::Validation:      return {kValidationWords * 4u, 0, "CBT.Validation"};
    default:                          return {0, 0, "CBT.Unknown"};
    }
}

// The debug name of copy `frameSet` of the sets, so that a capture shows which copy a dispatch binds.
const char* DescriptorSetName(uint32_t frameSets, uint32_t frameSet)
{
    static constexpr auto kCopyNames =
        std::to_array<const char*>({"CBT.DescriptorSet.FrameSlot0", "CBT.DescriptorSet.FrameSlot1",
                                    "CBT.DescriptorSet.FrameSlot2", "CBT.DescriptorSet.FrameSlot3"});
    static_assert(kCopyNames.size() == kCBTFrameParamsRing, "one name for each copy of the sets");
    return frameSets == 1u ? "CBT.DescriptorSet" : kCopyNames[frameSet];
}
} // namespace

CBTResources::~CBTResources()
{
    Shutdown();
}

BufferHandle CBTResources::CreateStorageBuffer(uint64_t size, uint32_t extraUsage, const char* name)
{
    BufferDesc desc{};
    desc.size = static_cast<size_t>(size);
    // Every persistent buffer supports GPU zero-fill (root init), CPU upload
    // (root data), and readback copies (debug counters), plus its extra usage.
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc |
                                       BufferUsage::TransferDst) |
                 extraUsage;
    desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    desc.persistent = true;
    desc.debugName = name;
    return m_Device->CreateBuffer(desc);
}

bool CBTResources::Initialize(IDevice& device, const CBTKernelSet& kernelSet, uint32_t poolSize)
{
    Shutdown();
    m_Device = &device;
    m_PoolSize = poolSize;

    if (poolSize != kDefaultBisectorPoolSize)
    {
        Logger::Log::Error("CBTResources: C1 supports only the default {} pool (got {})",
                           kDefaultBisectorPoolSize, poolSize);
        return false;
    }

    m_PersistentBytes = 0;
    for (uint32_t i = 0; i < kCBTBindingCount; ++i)
    {
        const CBTBinding binding = static_cast<CBTBinding>(i);
        const BufferSpec spec = SpecFor(binding, poolSize);
        BufferHandle h = CreateStorageBuffer(spec.bytes, spec.extraUsage, spec.name);
        if (!h.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create buffer {}", spec.name);
            Shutdown();
            return false;
        }
        m_Buffers[i] = h;
        m_PersistentBytes += spec.bytes;
    }
    RebuildDataBarriers();

    // C3 draw resources. Identity index buffer (index[i] = i, 3*P u32 = 12 MiB at the
    // 1M pool — it scales with the pool, not with the live set) and the one-element
    // draw-count buffer (holds 1). TransferSrc keeps them readback-testable;
    // Index/Indirect are the graphics consumption usages.
    m_IdentityIndexBuffer = CreateStorageBuffer(
        static_cast<uint64_t>(IdentityIndexCount(poolSize)) * sizeof(uint32_t),
        static_cast<uint32_t>(BufferUsage::Index), "CBT.IdentityIndex");
    m_DrawCountBuffer = CreateStorageBuffer(
        sizeof(uint32_t), static_cast<uint32_t>(BufferUsage::Indirect), "CBT.DrawCount");
    if (!m_IdentityIndexBuffer.IsValid() || !m_DrawCountBuffer.IsValid())
    {
        Logger::Log::Error("CBTResources: failed to create draw resources");
        Shutdown();
        return false;
    }
    m_PersistentBytes += static_cast<uint64_t>(IdentityIndexCount(poolSize)) * sizeof(uint32_t);

    // C4 per-frame params UBO (host-visible ring, written once per frame) and the
    // terrain height source. The default height is a 1x1 zero R32_FLOAT so the
    // combined-image-sampler descriptor (binding 15) is always valid even before a
    // terrain binds a real heightmap; VertexEval multiplies by HeightScale (0 until
    // a terrain is bound), so its content is irrelevant. The linear-clamp sampler
    // matches the CDLOD path's GE_TS_CLAMP. Content upload + the ShaderResource
    // transition happen in CBTInstance::InitializeRoots (which owns command lists).
    {
        BufferDesc ubo{};
        ubo.size = static_cast<size_t>(kCBTFrameParamsRing) * kCBTFrameSlotBytes;
        ubo.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubo.memoryUsage = BufferMemoryUsage::Upload;
        ubo.persistent = true;
        ubo.debugName = "CBT.FrameParams";
        m_FrameParams = device.CreateBuffer(ubo);

        TextureDesc td{};
        td.width = 1;
        td.height = 1;
        td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) |
                   static_cast<uint32_t>(TextureUsage::TransferDst);
        td.persistent = true;
        // A draw or a dispatch can sample the default sources before InitializeRoots clears them, so each is created
        // in the layout its descriptor claims.
        td.initialState = ResourceState::ShaderResource;
        td.debugName = "CBT.DefaultHeight";
        m_DefaultHeight = device.CreateTexture(td);
        for (auto& slot : m_BoundHeight)
            slot = m_DefaultHeight;

        m_HeightSampler = device.CreateSampler(SamplerDesc::MaterialLinearClamp("CBT.HeightSampler"));

        if (!m_FrameParams.IsValid() || !m_DefaultHeight.IsValid() || !m_HeightSampler.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create C4 params/height resources");
            Shutdown();
            return false;
        }
        m_PersistentBytes += ubo.size;

        // Planet-shading surface params (plan §planet-shading) — a tiny host-visible UNIFORM ring the
        // fragment reads on the graphics side (radius, relief amplitude/frequency/octaves,
        // the planet pages). Per-slot stride padded to kCBTSurfaceParamsSlotStride so a per-slot
        // offset-bind meets minUniformBufferOffsetAlignment. Not in the compute descriptor set.
        BufferDesc surf{};
        surf.size = static_cast<size_t>(kCBTFrameParamsRing) * kCBTSurfaceParamsSlotStride;
        // Uniform, not Storage: the fragment reads it as a uniform block so it does not spend one
        // of WebGPU's 10 guaranteed per-stage storage slots (cbt_surface.glsl says why).
        surf.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        surf.memoryUsage = BufferMemoryUsage::Upload;
        surf.persistent = true;
        surf.debugName = "CBT.SurfaceParams";
        m_SurfaceParams = device.CreateBuffer(surf);
        if (!m_SurfaceParams.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create surface-params UBO");
            Shutdown();
            return false;
        }
        if (void* mapped = m_Device->MapBuffer(m_SurfaceParams))
        {
            std::memset(mapped, 0, surf.size);
            m_Device->UnmapBuffer(m_SurfaceParams);
        }
        m_PersistentBytes += surf.size;

        // Phase E resident-window atlas (bindings 17/18). The indirection SSBO is a
        // host-visible ring (kCBTFrameParamsRing slots of kAtlasWindowRows rows), written
        // once per frame from the residency table — same discipline as the sculpt atlas.
        // Zeroed on create so an atlas-disabled default reads every row as kAtlasNoSlot.
        BufferDesc atlasRows{};
        atlasRows.size = static_cast<size_t>(kCBTFrameParamsRing) *
                         static_cast<size_t>(kAtlasWindowRows) * kAtlasRowBytes;
        atlasRows.usage = static_cast<uint32_t>(BufferUsage::Storage);
        atlasRows.memoryUsage = BufferMemoryUsage::Upload;
        atlasRows.persistent = true;
        atlasRows.debugName = "CBT.AtlasRows";
        m_AtlasRows = device.CreateBuffer(atlasRows);
        if (!m_AtlasRows.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create atlas indirection SSBO");
            Shutdown();
            return false;
        }
        if (void* mapped = m_Device->MapBuffer(m_AtlasRows))
        {
            std::memset(mapped, 0xFF, atlasRows.size); // 0xFFFFFFFF Slot == kAtlasNoSlot
            m_Device->UnmapBuffer(m_AtlasRows);
        }
        m_PersistentBytes += atlasRows.size;

        // The default atlas height texture — a 1x1 zero R32_FLOAT so binding 18's ring is
        // always valid before any atlas-backed terrain binds. Shares the height sampler
        // (linear-clamp). heightScale gates its content to irrelevance when unbound.
        TextureDesc atd{};
        atd.width = 1;
        atd.height = 1;
        atd.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
        atd.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) |
                    static_cast<uint32_t>(TextureUsage::TransferDst);
        atd.persistent = true;
        atd.initialState = ResourceState::ShaderResource;
        atd.debugName = "CBT.DefaultAtlasHeight";
        m_DefaultAtlasHeight = device.CreateTexture(atd);
        atd.debugName = "CBT.DefaultAtlasCoarse";
        m_DefaultAtlasCoarse = device.CreateTexture(atd);
        if (!m_DefaultAtlasHeight.IsValid() || !m_DefaultAtlasCoarse.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create default atlas textures");
            Shutdown();
            return false;
        }
        for (auto& slot : m_BoundAtlasHeight)
            slot = m_DefaultAtlasHeight;
        for (auto& slot : m_BoundAtlasCoarse)
            slot = m_DefaultAtlasCoarse;
    }

    // The draw's level rule: a uniform ring the vertex modifier offset-binds per frame slot, zeroed
    // so a slot never written keeps the cached corners (scale 0).
    {
        BufferDesc level{};
        level.size = static_cast<size_t>(kCBTFrameParamsRing) * kCBTDrawLevelParamsSlotStride;
        level.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        level.memoryUsage = BufferMemoryUsage::Upload;
        level.persistent = true;
        level.debugName = "CBT.DrawLevelParams";
        m_DrawLevelParams = device.CreateBuffer(level);
        if (!m_DrawLevelParams.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create the draw-level UBO");
            Shutdown();
            return false;
        }
        if (void* mapped = m_Device->MapBuffer(m_DrawLevelParams))
        {
            std::memset(mapped, 0, level.size);
            m_Device->UnmapBuffer(m_DrawLevelParams);
        }
    }

    // The draw's prefiltered height chain, header only until a terrain provisions it (both arms: the
    // draw binds it whichever arm runs).
    m_HeightChain = CreateHeightChain(kCBTHeightChainHeaderWords);
    if (!m_HeightChain.IsValid())
    {
        Logger::Log::Error("CBTResources: failed to create the height chain buffer");
        Shutdown();
        return false;
    }
    m_HeightChainWords = kCBTHeightChainHeaderWords;
    m_PersistentBytes += static_cast<uint64_t>(m_HeightChainWords) * sizeof(uint32_t);
    // The far-field normal chain, a 1x1 placeholder until a lattice provisions it (both arms: the
    // surface binds it whichever arm runs).
    if (!CreateNormalChain(1u, 1u, 1u))
    {
        Logger::Log::Error("CBTResources: failed to create the normal chain placeholder");
        Shutdown();
        return false;
    }

    // Readback: indirect-draw records + validation counters, whichever is larger,
    // rounded to hold both.
    m_ReadbackSize = static_cast<uint64_t>(kIndirectDrawWords + kValidationWords) * 4u;
    m_Readback = device.CreateReadbackBuffer(static_cast<size_t>(m_ReadbackSize), "CBT.Readback");
    if (!m_Readback.IsValid())
    {
        Logger::Log::Error("CBTResources: failed to create readback buffer");
        Shutdown();
        return false;
    }

    // Binding 21: the height-range pyramid (content-aware split), wide arm only. Device-local;
    // Kernel_HeightRangeBuild writes it from the bound height texture before Classify reads it.
    if (!kernelSet.IsNarrowHeap())
    {
        const uint64_t bytes = static_cast<uint64_t>(kCBTHeightRangeBufferWords) * sizeof(uint32_t);
        m_HeightRange = CreateStorageBuffer(bytes, 0u, "CBT.HeightRange");
        if (!m_HeightRange.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create the height-range pyramid buffer");
            Shutdown();
            return false;
        }
        m_PersistentBytes += bytes;

        // Bindings 22/23: the paged height resolve (wide arm only). Binding 22 holds a zeroed header (level
        // count 0 resolves to 0) until SetPageTable binds TerrainPageFeature's ring.
        m_DefaultPageTable = CreateDefaultPageTable();
        m_PageTable = m_DefaultPageTable;
        TextureDesc pcd{};
        pcd.width = 1;
        pcd.height = 1;
        pcd.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
        pcd.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::TransferDst);
        pcd.persistent = true;
        pcd.initialState = ResourceState::ShaderResource;
        pcd.debugName = "CBT.DefaultPageCache";
        m_DefaultPageCache = device.CreateTexture(pcd);
        if (!m_DefaultPageTable.IsValid() || !m_DefaultPageCache.IsValid())
        {
            Logger::Log::Error("CBTResources: failed to create the default page table or the default page cache");
            Shutdown();
            return false;
        }
        for (auto& slot : m_BoundPageCache)
            slot = m_DefaultPageCache;
    }

    m_TextureRing = CBTTextureRingFor(kernelSet.IsNarrowHeap());
    m_FrameSets = device.DescriptorWriteNeedsRetiredSet() ? kCBTFrameParamsRing : 1u;
    m_BoundRing = std::max(m_FrameSets, m_TextureRing);
    // One set per kernel, each matching that kernel's filtered layout, where the shared
    // layout exceeds the device's per-stage storage-buffer budget: a set must match its
    // pipeline's layout exactly.
    std::vector<Rendering::DescriptorSetLayoutDesc> layouts;
    if (kernelSet.UsesPerKernelLayouts())
    {
        m_KernelSetBindings.resize(kCBTKernelCount);
        for (uint32_t k = 0; k < kCBTKernelCount; ++k)
        {
            const Rendering::DescriptorSetLayoutDesc* layout = kernelSet.KernelLayout(k);
            if (layout == nullptr)
            {
                Logger::Log::Error("CBTResources: kernel {} has no layout", k);
                Shutdown();
                return false;
            }
            layouts.push_back(*layout);
            m_KernelSetBindings[k].reserve(layout->bindings.size());
            for (const auto& b : layout->bindings)
                m_KernelSetBindings[k].push_back(b.binding);
        }
    }
    else
    {
        layouts.push_back(CBTKernelSet::MakeDescriptorSetLayout(kernelSet.IsNarrowHeap()));
    }
    m_Sets.reserve(static_cast<size_t>(m_FrameSets) * layouts.size());
    for (uint32_t frameSet = 0; frameSet < m_FrameSets; ++frameSet)
    {
        for (const Rendering::DescriptorSetLayoutDesc& layout : layouts)
        {
            DescriptorSetDesc dsDesc{};
            dsDesc.layout = layout;
            dsDesc.debugName = DescriptorSetName(m_FrameSets, frameSet);
            m_Sets.push_back(device.CreateDescriptorSet(dsDesc));
            if (!m_Sets.back().IsValid())
            {
                Logger::Log::Error("CBTResources: failed to create descriptor set {}", m_Sets.size() - 1u);
                Shutdown();
                return false;
            }
        }
    }
    WriteDescriptorSet();

    m_Ready = true;
    Logger::Log::Info("CBTResources: {} buffers, {} KiB persistent", kCBTBindingCount,
                      m_PersistentBytes / 1024u);
    return true;
}

uint32_t CBTResources::SetsPerFrame() const
{
    return m_KernelSetBindings.empty() ? 1u : static_cast<uint32_t>(m_KernelSetBindings.size());
}

Rendering::DescriptorSetHandle CBTResources::GetDescriptorSet(uint32_t frameCounter, uint32_t kernelIndex) const
{
    const uint32_t perFrame = SetsPerFrame();
    const uint32_t index = perFrame == 1u ? 0u : kernelIndex;
    if (index >= perFrame || m_Sets.empty())
        return {};
    const uint32_t frameSet = m_FrameSets > 1u ? CBTFrameRingSlot(frameCounter) : 0u;
    return m_Sets[static_cast<size_t>(frameSet) * perFrame + index];
}

void CBTResources::RebuildDataBarriers()
{
    m_DataBarriers.clear();
    m_DataBarriers.reserve(kCBTBindingCount - 1u);
    for (uint32_t i = 0; i < kCBTBindingCount; ++i)
    {
        if (static_cast<CBTBinding>(i) != CBTBinding::IndirectDispatch)
            m_DataBarriers.push_back(ResourceBarrier::CreateBufferBarrier(
                m_Buffers[i], ResourceState::UnorderedAccess, ResourceState::UnorderedAccess));
    }
}

void CBTResources::WriteDescriptorSet()
{
    static const std::vector<uint32_t> kEveryBinding;
    const uint32_t perFrame = SetsPerFrame();
    for (size_t i = 0; i < m_Sets.size(); ++i)
    {
        const uint32_t kernel = static_cast<uint32_t>(i % perFrame);
        WriteOneSet(m_Sets[i], m_KernelSetBindings.empty() ? kEveryBinding : m_KernelSetBindings[kernel],
                    static_cast<uint32_t>(i / perFrame));
    }
}

Rendering::TextureHandle CBTResources::RingElementSource(
    const std::array<Rendering::TextureHandle, kCBTTextureRingMax>& bound, Rendering::TextureHandle fallback,
    uint32_t frameSet, uint32_t element) const
{
    if (m_FrameSets == 1u)
        return bound[element];
    // A frame reads only its own element of its own copy. The other elements stay on the default.
    return element == frameSet % m_TextureRing ? bound[frameSet] : fallback;
}

// `only` empty means "this set carries every binding"; otherwise a binding absent from it belongs
// to a different kernel's layout and writing it would not match the set.
void CBTResources::WriteOneSet(Rendering::DescriptorSetHandle set,
                               const std::vector<uint32_t>& only, uint32_t frameSet)
{
    const auto has = [&](uint32_t b) {
        return only.empty() || std::find(only.begin(), only.end(), b) != only.end();
    };
    for (uint32_t i = 0; i < kCBTBindingCount; ++i)
    {
        // size = 0 binds the whole buffer from offset 0.
        if (has(i))
            m_Device->UpdateStorageBufferBinding(set, i, m_Buffers[i], 0, 0);
    }
    // Binding 14: the whole params UBO ring (the shader indexes it by frame slot).
    if (has(kCBTFrameParamsBinding))
        m_Device->UpdateBufferBinding(set, kCBTFrameParamsBinding, m_FrameParams, 0,
                                  static_cast<size_t>(kCBTFrameParamsRing) * kCBTFrameSlotBytes);
    // Binding 15: every element starts on the flat default until SetHeightSource rebinds
    // a frame slot to a real heightmap. One element where the ring is collapsed.
    for (uint32_t slot = 0; slot < m_TextureRing && has(kCBTHeightTextureBinding); ++slot)
        m_Device->UpdateCombinedImageSamplerBinding(
            set, kCBTHeightTextureBinding, RingElementSource(m_BoundHeight, m_DefaultHeight, frameSet, slot),
            m_HeightSampler, slot);
    // Binding 17: the whole atlas indirection ring SSBO (the shader indexes it by frame slot).
    if (has(kCBTAtlasRowsBinding))
        m_Device->UpdateStorageBufferBinding(set, kCBTAtlasRowsBinding, m_AtlasRows, 0, 0);
    // Binding 18: every element starts on the flat default until SetAtlasSource rebinds
    // a frame slot to a real atlas texture.
    for (uint32_t slot = 0; slot < m_TextureRing && has(kCBTAtlasHeightBinding); ++slot)
        m_Device->UpdateCombinedImageSamplerBinding(
            set, kCBTAtlasHeightBinding,
            RingElementSource(m_BoundAtlasHeight, m_DefaultAtlasHeight, frameSet, slot), m_HeightSampler, slot);
    // Binding 19: the coarse fallback field, default until SetCoarseSource rebinds it.
    for (uint32_t slot = 0; slot < m_TextureRing && has(kCBTAtlasCoarseBinding); ++slot)
        m_Device->UpdateCombinedImageSamplerBinding(
            set, kCBTAtlasCoarseBinding,
            RingElementSource(m_BoundAtlasCoarse, m_DefaultAtlasCoarse, frameSet, slot), m_HeightSampler, slot);
    // Binding 21: the height-range pyramid (wide arm only; the narrow layouts do not carry it).
    if (has(kCBTHeightRangeBinding) && m_HeightRange.IsValid())
        m_Device->UpdateStorageBufferBinding(set, kCBTHeightRangeBinding, m_HeightRange, 0, 0);
    // Bindings 22/23: the paged height resolve (wide arm only, like 21).
    if (has(kCBTPageTableBinding) && m_PageTable.IsValid())
        m_Device->UpdateStorageBufferBinding(set, kCBTPageTableBinding, m_PageTable, 0, 0);
    for (uint32_t slot = 0; slot < m_TextureRing && has(kCBTPageCacheBinding) && m_DefaultPageCache.IsValid(); ++slot)
        m_Device->UpdateCombinedImageSamplerBinding(
            set, kCBTPageCacheBinding, RingElementSource(m_BoundPageCache, m_DefaultPageCache, frameSet, slot),
            m_HeightSampler, slot);
    // Binding 24: the prefiltered height chain (wide arm only, like 21).
    if (has(kCBTHeightChainBinding) && m_HeightRange.IsValid() && m_HeightChain.IsValid())
        m_Device->UpdateStorageBufferBinding(set, kCBTHeightChainBinding, m_HeightChain, 0, 0);
    // Binding 25: the normal chain's mips, one storage view each (wide arm only).
    if (has(kCBTNormalChainBinding) && m_HeightRange.IsValid() && m_NormalChain.IsValid())
        m_Device->UpdateStorageImages(set, kCBTNormalChainBinding,
                                      std::vector<TextureViewHandle>(m_NormalChainViews.begin(), m_NormalChainViews.end()));
}

void CBTResources::UploadFrameParams(uint32_t frameCounter, const CBTFrameParams& params,
                                     const SphereEditRegions& sphereDirty, const HeightChangeCells& heightCells)
{
    if (!m_FrameParams.IsValid())
        return;
    // The residual is the rounding remainder of the 32-bit corner. A larger value means the two corners name different
    // terrains: set both with SetPlanarTerrainCorner from one TerrainCorner.
    assert(std::abs(params.TerrainCornerResidual.x) <=
               PlanarCornerResidualBound(params.TerrainOrigin[0], params.TerrainSize[0]) &&
           std::abs(params.TerrainCornerResidual.y) <=
               PlanarCornerResidualBound(params.TerrainOrigin[1], params.TerrainSize[1]) &&
           "TerrainCornerResidual is larger than the rounding of the 32-bit corner TerrainOrigin");
    const uint32_t slot = CBTFrameRingSlot(frameCounter);
    void* mapped = m_Device->MapBuffer(m_FrameParams);
    if (!mapped)
        return;
    uint8_t* slotBytes = static_cast<uint8_t*>(mapped) + static_cast<size_t>(slot) * kCBTFrameSlotBytes;
    auto* dst = reinterpret_cast<CBTFrameParams*>(slotBytes);
    std::memcpy(dst, &params, sizeof(CBTFrameParams));
    // Classify reads the cells only under a planar rect with area, so a frame without one skips the copy.
    if (heightCells.HasArea())
        std::memcpy(slotBytes + sizeof(CBTFrameParams), heightCells.Words().data(),
                    kHeightChangeWords * sizeof(uint32_t));
    // The first word of this frame's page tables travels with the frame that reads it (CBT_PageRingBase).
    dst->PageParams[kCBTPageRingBaseLane] = m_PageTableBaseWord;
    for (Mathematics::Vector4& rect : dst->SphereDirty)
        rect = Mathematics::Vector4{};
    for (uint32_t i = 0; i < sphereDirty.Count; ++i)
    {
        const SphereFaceUVRect& rect = sphereDirty.Rects[i];
        assert(rect.Face < kCubeFaceCount6 && "a sphere dirty rect names a cube face");
        dst->SphereDirty[rect.Face] = Mathematics::Vector4{rect.MinU, rect.MinV, rect.MaxU, rect.MaxV};
    }
    m_Device->UnmapBuffer(m_FrameParams);
}

BufferHandle CBTResources::CreateHeightChain(uint32_t words)
{
    const BufferHandle chain =
        CreateStorageBuffer(static_cast<uint64_t>(words) * sizeof(uint32_t), 0u, "CBT.HeightChain");
    if (!chain.IsValid())
        return chain;
    // A zeroed header names no lattice, so the draw keeps the cached corners until the chain is built.
    const std::array<uint32_t, kCBTHeightChainHeaderWords> header{};
    m_Device->UpdateBuffer(chain, 0, sizeof(header), header.data());
    return chain;
}

bool CBTResources::ProvisionHeightChainWords(uint32_t words)
{
    if (!m_HeightChain.IsValid() || !m_HeightRange.IsValid())
        return false; // the narrow arm builds no chain
    if (words <= m_HeightChainWords)
        return true;
    // Create first: a refused allocation leaves the previous chain, and the sets that point at it.
    const BufferHandle next = CreateHeightChain(words);
    if (!next.IsValid())
    {
        Logger::Log::Error("CBTResources: failed to grow the height chain to {} KiB; the terrain draws its "
                           "level-0 corners at every distance",
                           static_cast<uint64_t>(words) * sizeof(uint32_t) / 1024u);
        return false;
    }
    // Every copy of the compute sets is rewritten in place below, and the draw binds the buffer by handle:
    // wait for the previous graphics users before replacing it, without changing the device-wide idle
    // state during render-graph declaration.
    m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken());
    m_Device->DestroyBuffer(m_HeightChain);
    m_PersistentBytes -= static_cast<uint64_t>(m_HeightChainWords) * sizeof(uint32_t);
    m_HeightChain = next;
    m_HeightChainWords = words;
    m_PersistentBytes += static_cast<uint64_t>(words) * sizeof(uint32_t);
    WriteDescriptorSet();
    Logger::Log::Info("CBTResources: height chain grown to {} KiB", static_cast<uint64_t>(words) * sizeof(uint32_t) / 1024u);
    return true;
}

bool CBTResources::CreateNormalChain(uint32_t width, uint32_t height, uint32_t mips)
{
    TextureDesc td{};
    td.width = width;
    td.height = height;
    td.mipLevels = mips;
    td.format = static_cast<uint32_t>(TextureFormat::R16G16_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::UnorderedAccess) |
               static_cast<uint32_t>(TextureUsage::TransferSrc); // TransferSrc: readback for the tests and the debug server
    td.persistent = true;
    td.sampledInGeneralLayout = true; // GetNormalChainTexture says why
    td.debugName = "CBT.NormalChain";
    const TextureHandle texture = m_Device->CreateTexture(td);
    if (!texture.IsValid())
        return false;
    std::array<TextureViewHandle, kCBTNormalChainMaxMips> views{};
    for (uint32_t m = 0; m < kCBTNormalChainMaxMips; ++m)
    {
        TextureViewDesc vd{};
        vd.baseMip = std::min(m, mips - 1u); // every storage element valid; mips past the chain repeat the last
        vd.levelCount = 1u;
        views[m] = m_Device->CreateTextureView(texture, vd);
        if (views[m] == INVALID_TEXTURE_VIEW_HANDLE)
        {
            for (uint32_t k = 0; k < m; ++k)
                m_Device->DestroyTextureView(views[k]);
            m_Device->DestroyTexture(texture);
            return false;
        }
    }
    // Rest it in GENERAL (UnorderedAccess), the state the render graph imports it in every frame.
    auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined, ResourceState::UnorderedAccess, 0u, mips));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    m_Device->ExecuteCommandLists(lists);
    m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken());
    m_NormalChain = texture;
    m_NormalChainViews = views;
    m_NormalChainMips = mips;
    return true;
}

void CBTResources::DestroyNormalChain()
{
    for (TextureViewHandle& view : m_NormalChainViews)
    {
        if (view != INVALID_TEXTURE_VIEW_HANDLE)
            m_Device->DestroyTextureView(view);
        view = INVALID_TEXTURE_VIEW_HANDLE;
    }
    if (m_NormalChain.IsValid())
        m_Device->DestroyTexture(m_NormalChain);
    m_NormalChain = {};
    m_NormalChainMips = 0u;
    m_NormalChainLattice = 0u;
}

bool CBTResources::ProvisionNormalChain(uint32_t samplesX, uint32_t samplesZ)
{
    if (!m_NormalChain.IsValid() || !m_HeightRange.IsValid())
        return false; // the narrow arm builds no chain
    const uint32_t lattice = samplesX | (samplesZ << 16u);
    const uint32_t mips = CBTNormalChainMips(samplesX, samplesZ);
    if (mips == 0u)
        return false;
    if (lattice == m_NormalChainLattice)
        return true;
    // Every copy of the sets is rewritten in place below, and the surface binds the texture by handle:
    // wait for the previous graphics users before replacing it (as ProvisionHeightChainWords).
    m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken());
    DestroyNormalChain();
    if (!CreateNormalChain(CBTNormalChainTexels(samplesX, 0u), CBTNormalChainTexels(samplesZ, 0u), mips))
    {
        Logger::Log::Error("CBTResources: failed to create the normal chain for a {} x {} lattice; the terrain "
                           "shades its far field from the level-0 normal map",
                           samplesX, samplesZ);
        CreateNormalChain(1u, 1u, 1u);
        WriteDescriptorSet();
        return false;
    }
    m_NormalChainLattice = lattice;
    WriteDescriptorSet();
    return true;
}

void CBTResources::UploadDrawLevelParams(uint32_t frameCounter, const CBTDrawLevelParams& params)
{
    if (!m_DrawLevelParams.IsValid())
        return;
    const uint32_t slot = CBTFrameRingSlot(frameCounter);
    void* mapped = m_Device->MapBuffer(m_DrawLevelParams);
    if (!mapped)
        return;
    std::memcpy(static_cast<uint8_t*>(mapped) + static_cast<size_t>(slot) * kCBTDrawLevelParamsSlotStride, &params,
                sizeof(CBTDrawLevelParams));
    m_Device->UnmapBuffer(m_DrawLevelParams);
}

void CBTResources::UploadSurfaceParams(uint32_t frameCounter, const CBTSurfaceParams& params)
{
    if (!m_SurfaceParams.IsValid())
        return;
    const uint32_t slot = CBTFrameRingSlot(frameCounter);
    void* mapped = m_Device->MapBuffer(m_SurfaceParams);
    if (!mapped)
        return;
    std::memcpy(static_cast<uint8_t*>(mapped) +
                    static_cast<size_t>(slot) * kCBTSurfaceParamsSlotStride,
                &params, sizeof(CBTSurfaceParams));
    m_Device->UnmapBuffer(m_SurfaceParams);
}

// The write goes to every set of one copy: on the web build each kernel binds its own set, and
// a set that is not written keeps the flat default with no validation error. The backend drops
// a write to a binding that a set's layout does not declare.
void CBTResources::UpdateTerrainSourceBinding(uint32_t binding, Rendering::TextureHandle texture,
                                              uint32_t boundSlot)
{
    const uint32_t perFrame = SetsPerFrame();
    const size_t first = static_cast<size_t>(boundSlot % m_FrameSets) * perFrame;
    const uint32_t element = boundSlot % m_TextureRing;
    if (m_UnframedSubmitPending)
    {
        m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken());
        m_UnframedSubmitPending = false;
    }
    for (size_t i = first; i < first + perFrame && i < m_Sets.size(); ++i)
        m_Device->UpdateCombinedImageSamplerBinding(m_Sets[i], binding, texture, m_HeightSampler, element);
}

void CBTResources::SetHeightSource(uint32_t frameCounter, Rendering::TextureHandle texture)
{
    if (!m_Ready)
        return;
    const uint32_t slot = BoundSlot(frameCounter);
    const Rendering::TextureHandle target = texture.IsValid() ? texture : m_DefaultHeight;
    if (target == m_BoundHeight[slot])
        return; // unchanged — nothing to rewrite in this frame's element
    m_BoundHeight[slot] = target;
    UpdateTerrainSourceBinding(kCBTHeightTextureBinding, m_BoundHeight[slot], slot);
    ++m_TerrainSourceGeneration;
}

Rendering::TextureHandle CBTResources::GetBoundHeightSource(uint32_t frameCounter) const
{
    if (!m_Ready)
        return {};
    const Rendering::TextureHandle bound = m_BoundHeight[BoundSlot(frameCounter)];
    return bound.IsValid() ? bound : m_DefaultHeight;
}

void CBTResources::SetAtlasSource(uint32_t frameCounter, Rendering::TextureHandle atlasTexture)
{
    if (!m_Ready)
        return;
    const uint32_t slot = BoundSlot(frameCounter);
    const Rendering::TextureHandle target = atlasTexture.IsValid() ? atlasTexture : m_DefaultAtlasHeight;
    if (target == m_BoundAtlasHeight[slot])
        return; // unchanged — nothing to rewrite in this frame's element
    m_BoundAtlasHeight[slot] = target;
    UpdateTerrainSourceBinding(kCBTAtlasHeightBinding, m_BoundAtlasHeight[slot], slot);
    ++m_TerrainSourceGeneration;
}

void CBTResources::SetCoarseSource(uint32_t frameCounter, Rendering::TextureHandle coarseTexture)
{
    if (!m_Ready)
        return;
    const uint32_t slot = BoundSlot(frameCounter);
    const Rendering::TextureHandle target = coarseTexture.IsValid() ? coarseTexture : m_DefaultAtlasCoarse;
    if (target == m_BoundAtlasCoarse[slot])
        return;
    m_BoundAtlasCoarse[slot] = target;
    UpdateTerrainSourceBinding(kCBTAtlasCoarseBinding, m_BoundAtlasCoarse[slot], slot);
    ++m_TerrainSourceGeneration;
}

void CBTResources::SetPageCacheSource(uint32_t frameCounter, Rendering::TextureHandle cacheTexture)
{
    if (!m_Ready || !m_DefaultPageCache.IsValid())
        return;
    const uint32_t slot = BoundSlot(frameCounter);
    const Rendering::TextureHandle target = cacheTexture.IsValid() ? cacheTexture : m_DefaultPageCache;
    if (target == m_BoundPageCache[slot])
        return;
    m_BoundPageCache[slot] = target;
    UpdateTerrainSourceBinding(kCBTPageCacheBinding, m_BoundPageCache[slot], slot);
    ++m_TerrainSourceGeneration;
}

Rendering::BufferHandle CBTResources::CreateDefaultPageTable()
{
    using namespace Rendering;
    BufferDesc desc{};
    desc.size = kCBTPageHeaderWords * sizeof(uint32_t);
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.persistent = true;
    desc.debugName = "CBT.DefaultPageTable";
    const BufferHandle table = m_Device->CreateBuffer(desc);
    if (!table.IsValid())
        return table;
    const std::array<uint32_t, kCBTPageHeaderWords> zero{};
    m_Device->UpdateBuffer(table, 0, sizeof(zero), zero.data());
    m_PersistentBytes += desc.size;
    return table;
}

void CBTResources::SetPageTable(Rendering::BufferHandle ring, uint32_t firstWord)
{
    if (!m_DefaultPageTable.IsValid())
        return;
    const Rendering::BufferHandle target = ring.IsValid() ? ring : m_DefaultPageTable;
    m_PageTableBaseWord = ring.IsValid() ? firstWord : 0u;
    if (target == m_PageTable)
        return;
    // Every copy of the sets is rewritten in place below. Wait for their previous graphics users before
    // the binding changes, without changing the device-wide idle state.
    m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken());
    m_PageTable = target;
    WriteDescriptorSet();
}

bool CBTResources::RebindTerrainSourcesToDefault()
{
    if (!m_Ready)
        return false;
    bool changed = false;
    auto rebindRing = [&](std::array<Rendering::TextureHandle, kCBTTextureRingMax>& ring,
                          Rendering::TextureHandle def, uint32_t binding)
    {
        for (uint32_t slot = 0; slot < m_BoundRing; ++slot)
        {
            if (ring[slot] == def)
                continue; // already the default — leave the descriptor untouched
            ring[slot] = def;
            UpdateTerrainSourceBinding(binding, def, slot);
            changed = true;
        }
    };
    rebindRing(m_BoundHeight, m_DefaultHeight, kCBTHeightTextureBinding);
    rebindRing(m_BoundAtlasHeight, m_DefaultAtlasHeight, kCBTAtlasHeightBinding);
    rebindRing(m_BoundAtlasCoarse, m_DefaultAtlasCoarse, kCBTAtlasCoarseBinding);
    if (m_DefaultPageCache.IsValid())
        rebindRing(m_BoundPageCache, m_DefaultPageCache, kCBTPageCacheBinding);
    if (changed)
        ++m_TerrainSourceGeneration;
    return changed;
}

uint32_t CBTResources::CountTerrainSourceSlots(Rendering::TextureHandle texture) const
{
    if (!texture.IsValid())
        return 0u;
    uint32_t count = 0u;
    for (const auto& h : m_BoundHeight)
        if (h == texture)
            ++count;
    for (const auto& h : m_BoundAtlasHeight)
        if (h == texture)
            ++count;
    for (const auto& h : m_BoundAtlasCoarse)
        if (h == texture)
            ++count;
    for (const auto& h : m_BoundPageCache)
        if (h == texture)
            ++count;
    return count;
}

void CBTResources::UploadAtlasRows(uint32_t frameCounter, const void* rows, uint32_t rowCount)
{
    if (!m_AtlasRows.IsValid())
        return;
    const uint32_t slot = CBTFrameRingSlot(frameCounter);
    const uint32_t clamped = rowCount < kAtlasWindowRows ? rowCount : kAtlasWindowRows;
    void* mapped = m_Device->MapBuffer(m_AtlasRows);
    if (!mapped)
        return;
    const size_t slotByteBase =
        static_cast<size_t>(slot) * static_cast<size_t>(kAtlasWindowRows) * kAtlasRowBytes;
    uint8_t* dst = static_cast<uint8_t*>(mapped) + slotByteBase;
    if (rows != nullptr && clamped > 0u)
        std::memcpy(dst, rows, static_cast<size_t>(clamped) * kAtlasRowBytes);
    // Zero the tail past the live rows so a shrunk table never resolves a stale tile
    // (a leftover 0 Slot would read as slot 0 resident; a full 0xFF row is kAtlasNoSlot).
    const size_t tailRows = static_cast<size_t>(kAtlasWindowRows) - clamped;
    if (tailRows > 0u)
        std::memset(dst + static_cast<size_t>(clamped) * kAtlasRowBytes, 0xFF,
                    tailRows * kAtlasRowBytes);
    m_Device->UnmapBuffer(m_AtlasRows);
}

void CBTResources::Shutdown()
{
    if (m_Device)
    {
        for (Rendering::DescriptorSetHandle set : m_Sets)
        {
            if (set.IsValid())
                m_Device->DestroyDescriptorSet(set);
        }
        for (auto& b : m_Buffers)
        {
            if (b.IsValid())
                m_Device->DestroyBuffer(b);
            b = {};
        }
        if (m_IdentityIndexBuffer.IsValid())
            m_Device->DestroyBuffer(m_IdentityIndexBuffer);
        m_IdentityIndexBuffer = {};
        if (m_DrawCountBuffer.IsValid())
            m_Device->DestroyBuffer(m_DrawCountBuffer);
        m_DrawCountBuffer = {};
        if (m_FrameParams.IsValid())
            m_Device->DestroyBuffer(m_FrameParams);
        m_FrameParams = {};
        if (m_SurfaceParams.IsValid())
            m_Device->DestroyBuffer(m_SurfaceParams);
        m_SurfaceParams = {};
        if (m_DefaultHeight.IsValid())
            m_Device->DestroyTexture(m_DefaultHeight);
        m_DefaultHeight = {};
        m_BoundHeight = {};
        if (m_AtlasRows.IsValid())
            m_Device->DestroyBuffer(m_AtlasRows);
        m_AtlasRows = {};
        if (m_DefaultAtlasHeight.IsValid())
            m_Device->DestroyTexture(m_DefaultAtlasHeight);
        m_DefaultAtlasHeight = {};
        m_BoundAtlasHeight = {};
        if (m_DefaultAtlasCoarse.IsValid())
            m_Device->DestroyTexture(m_DefaultAtlasCoarse);
        m_DefaultAtlasCoarse = {};
        m_BoundAtlasCoarse = {};
        if (m_HeightRange.IsValid())
            m_Device->DestroyBuffer(m_HeightRange);
        m_HeightRange = {};
        if (m_HeightChain.IsValid())
            m_Device->DestroyBuffer(m_HeightChain);
        m_HeightChain = {};
        m_HeightChainWords = 0u;
        if (m_DrawLevelParams.IsValid())
            m_Device->DestroyBuffer(m_DrawLevelParams);
        m_DrawLevelParams = {};
        DestroyNormalChain();
        if (m_DefaultPageTable.IsValid())
            m_Device->DestroyBuffer(m_DefaultPageTable);
        m_DefaultPageTable = {};
        m_PageTable = {};
        m_PageTableBaseWord = 0u;
        if (m_DefaultPageCache.IsValid())
            m_Device->DestroyTexture(m_DefaultPageCache);
        m_DefaultPageCache = {};
        m_BoundPageCache = {};
        if (m_HeightSampler.IsValid())
            m_Device->DestroySampler(m_HeightSampler);
        m_HeightSampler = {};
        if (m_Readback.IsValid())
            m_Device->DestroyBuffer(m_Readback);
        m_Readback = {};
    }
    m_PoolSize = 0;
    m_CullViewStreams = 1u;
    m_RefusedCullViewStreams = 0u;
    m_PersistentBytes = 0;
    m_ReadbackSize = 0;
    m_DataBarriers.clear();
    m_Sets.clear();
    m_KernelSetBindings.clear();
    m_UnframedSubmitPending = false;
    m_Ready = false;
    m_Device = nullptr;
}

void CBTResources::ReprovisionAfterDeviceRebuild()
{
    // Handle-forget only: every VkObject behind these was already freed by the
    // rebuild teardown, so calling Destroy* here would re-enter destruction on dead
    // handles. Nulling m_Device additionally makes the Shutdown() that Initialize()
    // runs first a no-op, so the re-bring-up cannot resurrect that path.
    m_DataBarriers.clear();
    m_Sets.clear();
    m_KernelSetBindings.clear();
    m_UnframedSubmitPending = false;
    for (auto& b : m_Buffers)
        b = {};
    m_IdentityIndexBuffer = {};
    m_DrawCountBuffer = {};
    m_FrameParams = {};
    m_SurfaceParams = {};
    m_DefaultHeight = {};
    m_BoundHeight = {};
    m_AtlasRows = {};
    m_DefaultAtlasHeight = {};
    m_BoundAtlasHeight = {};
    m_DefaultAtlasCoarse = {};
    m_BoundAtlasCoarse = {};
    m_HeightRange = {};
    m_HeightChain = {};
    m_HeightChainWords = 0u;
    m_DrawLevelParams = {};
    m_NormalChain = {};
    m_NormalChainViews = {};
    m_NormalChainMips = 0u;
    m_NormalChainLattice = 0u;
    m_DefaultPageTable = {};
    m_PageTable = {};
    m_PageTableBaseWord = 0u;
    m_DefaultPageCache = {};
    m_BoundPageCache = {};
    m_HeightSampler = {};
    m_Readback = {};
    m_PoolSize = 0;
    m_CullViewStreams = 1u;
    m_RefusedCullViewStreams = 0u;
    m_PersistentBytes = 0;
    m_ReadbackSize = 0;
    m_Ready = false;
    m_Device = nullptr;
    // m_TerrainSourceGeneration is deliberately NOT reset: it is a monotonic binding
    // version that readers compare for change, so rewinding it could mask a rebind.
}

BufferHandle CBTResources::GetBuffer(CBTBinding binding) const
{
    const uint32_t idx = static_cast<uint32_t>(binding);
    if (idx >= kCBTBindingCount)
        return {};
    return m_Buffers[idx];
}

uint64_t CBTResources::GetBufferByteSize(CBTBinding binding) const
{
    const uint32_t idx = static_cast<uint32_t>(binding);
    if (idx >= kCBTBindingCount)
        return 0;
    const uint64_t bytes = SpecFor(binding, m_PoolSize).bytes;
    return binding == CBTBinding::IndicesVisible ? bytes * m_CullViewStreams : bytes;
}

bool CBTResources::ProvisionCullViewStreams(uint32_t views)
{
    assert(views >= 1u && views <= kCBTMaxCullViews && "a cull-view table holds 1 to kCBTMaxCullViews views");
    if (!m_Ready)
        return false;
    if (views <= m_CullViewStreams)
        return true;
    // A refused size is not tried again until the resources are made again: the views past the streams
    // that fit draw every leaf.
    if (m_RefusedCullViewStreams != 0u && views >= m_RefusedCullViewStreams)
        return false;
    const uint64_t streamBytes = SpecFor(CBTBinding::IndicesVisible, m_PoolSize).bytes;
    // Create first: a refused allocation leaves the previous buffer, and the sets that point at it.
    const BufferHandle next = CreateStorageBuffer(streamBytes * views, 0u, "CBT.IndicesVisible");
    if (!next.IsValid())
    {
        m_RefusedCullViewStreams = views;
        Logger::Log::Error("CBTResources: failed to grow the visible streams to {} views ({} MiB in total); the "
                           "views past {} draw every leaf of the tree",
                           views, streamBytes * views / (1024u * 1024u), m_CullViewStreams);
        return false;
    }
    // The draw binds the buffer by handle: wait for its previous graphics users before the swap. The
    // caller grows the streams only for a table that is new in this frame's params, so this frame's
    // update writes every listed stream before a draw reads it.
    m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken());
    BufferHandle& streams = m_Buffers[static_cast<uint32_t>(CBTBinding::IndicesVisible)];
    m_Device->DestroyBuffer(streams);
    streams = next;
    RebuildDataBarriers();
    m_PersistentBytes += streamBytes * (views - m_CullViewStreams);
    m_CullViewStreams = views;
    WriteDescriptorSet();
    Logger::Log::Info("CBTResources: visible streams grown to {} views ({} MiB in total)", views,
                      streamBytes * views / (1024u * 1024u));
    return true;
}

} // namespace GameEngine::CBTTerrain
