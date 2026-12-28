#include "Engine/Rendering/DDGIMaterialMapAtlas.h"

#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/GIWorldLightGrid.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Types/Fnv1a.h"
#include "Types/StringId.h"
#include "Types/Types.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace GameEngine::Engine::Renderer
{

namespace
{

constexpr StringId kAlbedoSlotName = HashStringId("albedoMap");
constexpr StringId kEmissiveSlotName = HashStringId("emissiveMap");
constexpr StringId kMetallicSlotName = HashStringId("metallicRoughnessMap");
constexpr StringId kBaseColorParamName = HashStringId("baseColor");
constexpr StringId kMetallicParamName = HashStringId("metallic");
constexpr StringId kAlphaCutoffParamName = HashStringId("alphaCutoff");
constexpr uint32_t kMaxMaterialSlots = 65536u;
constexpr uint32_t kMinNonEmptyAtlasCapacity = 16u;

uint32_t ComputeTargetLayerCapacity(uint32_t neededLayers, uint32_t currentCapacity, uint32_t maxLayers)
{
    if (neededLayers == 0u)
        return 1u;
    const uint32_t clampedNeeded = std::min(neededLayers, maxLayers);
    uint32_t capacity = std::max(currentCapacity, kMinNonEmptyAtlasCapacity);
    while (capacity < clampedNeeded && capacity < maxLayers)
        capacity = (capacity <= maxLayers / 2u) ? (capacity * 2u) : maxLayers;
    return std::clamp(capacity, clampedNeeded, maxLayers);
}

const DDGIMaterialMapAtlas::MaterialRecord kDefaultRecord{};
static_assert(sizeof(DDGIMaterialMapAtlas::MaterialRecord) == 16u,
              "MaterialRecord must have no padding bytes for deterministic hashing");

struct LayerKey
{
    uint8_t Kind = 0u;
    uint64_t SourceId = 0u;
    uint64_t MetallicId = 0u;
    uint32_t BaseRBits = 0u;
    uint32_t BaseGBits = 0u;
    uint32_t BaseBBits = 0u;
    uint32_t BaseABits = 0u;
    uint32_t MetalBits = 0u;

    bool operator==(const LayerKey&) const = default;
};

struct LayerKeyDigest
{
    size_t operator()(const LayerKey& key) const noexcept
    {
        uint64_t h = Hashing::kFnv1a64OffsetBasis;
        h = Hashing::Fnv1a64Value(h, key.Kind);
        h = Hashing::Fnv1a64Value(h, key.SourceId);
        h = Hashing::Fnv1a64Value(h, key.MetallicId);
        h = Hashing::Fnv1a64Value(h, key.BaseRBits);
        h = Hashing::Fnv1a64Value(h, key.BaseGBits);
        h = Hashing::Fnv1a64Value(h, key.BaseBBits);
        h = Hashing::Fnv1a64Value(h, key.BaseABits);
        h = Hashing::Fnv1a64Value(h, key.MetalBits);
        return static_cast<size_t>(h);
    }
};

using LayerKeyMap = FastHashMap<LayerKey, uint32_t, LayerKeyDigest>;

struct BlitParamsUBO
{
    uint32_t LayerAndSize[4];
    uint32_t MaterialAndFlags[4];
    Mathematics::Vector4 BaseColorFactor;
    Mathematics::Vector4 MetallicAndPad;
};

struct MipParamsUBO
{
    uint32_t LayerAndDims[4];
    uint32_t SlotRange[4];
};

uint32_t CanonicalFloatBits(float value)
{
    if (!std::isfinite(value) || value == 0.0f)
        return 0u;
    uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

uint64_t ComputeOverflowKeyHash(const Rendering::TextureHandle& source,
                                const Rendering::TextureHandle& metallicSource,
                                const ColorLinear& baseColor, float metallicFactor)
{
    uint64_t h = Hashing::kFnv1a64OffsetBasis;
    h = Hashing::Fnv1a64Value(h, source.id);
    h = Hashing::Fnv1a64Value(h, metallicSource.id);
    h = Hashing::Fnv1a64Value(h, CanonicalFloatBits(baseColor.r));
    h = Hashing::Fnv1a64Value(h, CanonicalFloatBits(baseColor.g));
    h = Hashing::Fnv1a64Value(h, CanonicalFloatBits(baseColor.b));
    h = Hashing::Fnv1a64Value(h, CanonicalFloatBits(baseColor.a));
    h = Hashing::Fnv1a64Value(h, CanonicalFloatBits(metallicFactor));
    return h;
}

bool EnvFlagEnabled(const char* name)
{
    const char* value = std::getenv(name);
    return !(value && value[0] == '0');
}

bool AlbedoMapsEnabled()
{
    static const bool enabled = EnvFlagEnabled("GE_DDGI_ALBEDO_MAPS");
    return enabled;
}

bool EmissiveMapsEnabled()
{
    static const bool enabled = EnvFlagEnabled("GE_DDGI_EMISSIVE_MAPS");
    return enabled;
}

bool MetallicMapsEnabled()
{
    static const bool enabled = EnvFlagEnabled("GE_DDGI_METALLIC_MAPS");
    return enabled;
}

bool AtlasTraceEnabled()
{
    const char* value = std::getenv("GE_DDGI_ATLAS_TRACE");
    return value && value[0] != '\0' && value[0] != '0';
}

ColorLinear ReadMaterialBaseColor(const Material& material)
{
    Mathematics::Vector4 lanes(1.0f, 1.0f, 1.0f, 1.0f);
    material.GetVector(kBaseColorParamName, lanes.v, 4u);
    return ColorLinear(std::max(lanes.x, 0.0f), std::max(lanes.y, 0.0f), std::max(lanes.z, 0.0f),
                       Math::Clamp01(lanes.w));
}

uint32_t QuantizeUnorm8(float v)
{
    return static_cast<uint32_t>(Math::Clamp01(v) * 255.0f + 0.5f);
}

// Frame-0 CPU seed: glTF materials keep metallicFactor=1 while the map holds dielectric 0.
uint32_t ComputeSeedMeanDiffuse(const ColorLinear& baseColor, float metallicFactor, bool hasMetallicMap)
{
    const float effectiveMetal =
        (hasMetallicMap && metallicFactor >= 0.99f) ? 0.0f : Math::Clamp01(metallicFactor);
    const float diffuseScale = 1.0f - effectiveMetal;
    const ColorLinear seed(Math::Clamp01(baseColor.r * diffuseScale),
                           Math::Clamp01(baseColor.g * diffuseScale),
                           Math::Clamp01(baseColor.b * diffuseScale), Math::Clamp01(baseColor.a));
    return QuantizeUnorm8(seed.r) | (QuantizeUnorm8(seed.g) << 8u) | (QuantizeUnorm8(seed.b) << 16u) |
           (QuantizeUnorm8(seed.a) << 24u);
}

}  // namespace

struct DDGIMaterialMapAtlas::LayerAssigner
{
    LayerKeyMap LayerByKey;

    float AssignDiffuse(std::vector<LayerDesc>& layerDescs, uint32_t maxLayers,
                        const Rendering::TextureHandle& albedoTex,
                        const Rendering::TextureHandle& metallicTex, const ColorLinear& baseColor,
                        float metallicFactor, uint32_t materialSlot, bool& outOverflow)
    {
        outOverflow = false;
        if (!albedoTex.IsValid() && !metallicTex.IsValid())
            return kNoLayer;

        LayerKey key{};
        key.Kind = static_cast<uint8_t>(LayerKind::Diffuse);
        key.SourceId = albedoTex.id;
        key.MetallicId = metallicTex.id;
        key.BaseRBits = CanonicalFloatBits(baseColor.r);
        key.BaseGBits = CanonicalFloatBits(baseColor.g);
        key.BaseBBits = CanonicalFloatBits(baseColor.b);
        key.BaseABits = CanonicalFloatBits(baseColor.a);
        key.MetalBits = CanonicalFloatBits(metallicFactor);

        if (const auto it = LayerByKey.find(key); it != LayerByKey.end())
        {
            layerDescs[it->second].MaterialSlots.push_back(materialSlot);
            return static_cast<float>(it->second);
        }
        if (layerDescs.size() >= maxLayers)
        {
            outOverflow = true;
            return kOverflowLayer;
        }

        const auto layer = static_cast<uint32_t>(layerDescs.size());
        LayerDesc desc{};
        desc.Kind = LayerKind::Diffuse;
        desc.Source = albedoTex;
        desc.MetallicSource = metallicTex;
        desc.BaseColorFactor = baseColor;
        desc.MetallicFactor = metallicFactor;
        desc.MaterialSlots.push_back(materialSlot);
        layerDescs.push_back(std::move(desc));
        LayerByKey.emplace(key, layer);
        return static_cast<float>(layer);
    }

    float AssignEmissive(std::vector<LayerDesc>& layerDescs, uint32_t maxLayers,
                         const Rendering::TextureHandle& emissiveTex, bool& outOverflow)
    {
        outOverflow = false;
        if (!emissiveTex.IsValid())
            return kNoLayer;

        LayerKey key{};
        key.Kind = static_cast<uint8_t>(LayerKind::Emissive);
        key.SourceId = emissiveTex.id;

        if (const auto it = LayerByKey.find(key); it != LayerByKey.end())
            return static_cast<float>(it->second);
        if (layerDescs.size() >= maxLayers)
        {
            outOverflow = true;
            return kNoLayer;
        }

        const auto layer = static_cast<uint32_t>(layerDescs.size());
        LayerDesc desc{};
        desc.Kind = LayerKind::Emissive;
        desc.Source = emissiveTex;
        layerDescs.push_back(std::move(desc));
        LayerByKey.emplace(key, layer);
        return static_cast<float>(layer);
    }
};

bool DDGIMaterialMapAtlas::LayerDesc::ContentEquals(const LayerDesc& other) const
{
    return Kind == other.Kind && Source == other.Source && MetallicSource == other.MetallicSource &&
           CanonicalFloatBits(BaseColorFactor.r) == CanonicalFloatBits(other.BaseColorFactor.r) &&
           CanonicalFloatBits(BaseColorFactor.g) == CanonicalFloatBits(other.BaseColorFactor.g) &&
           CanonicalFloatBits(BaseColorFactor.b) == CanonicalFloatBits(other.BaseColorFactor.b) &&
           CanonicalFloatBits(BaseColorFactor.a) == CanonicalFloatBits(other.BaseColorFactor.a) &&
           CanonicalFloatBits(MetallicFactor) == CanonicalFloatBits(other.MetallicFactor);
}

uint32_t DDGIMaterialMapAtlas::PackUnorm4x8(const ColorLinear& color)
{
    return QuantizeUnorm8(color.r) | (QuantizeUnorm8(color.g) << 8u) | (QuantizeUnorm8(color.b) << 16u) |
           (QuantizeUnorm8(color.a) << 24u);
}

ColorLinear DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(uint32_t packedRgba8)
{
    constexpr float kInv255 = 1.0f / 255.0f;
    return ColorLinear(static_cast<float>(packedRgba8 & 0xFFu) * kInv255,
                       static_cast<float>((packedRgba8 >> 8u) & 0xFFu) * kInv255,
                       static_cast<float>((packedRgba8 >> 16u) & 0xFFu) * kInv255, 1.0f);
}

float DDGIMaterialMapAtlas::EncodeMeanDiffuseLayerZ(uint32_t packedRgba8)
{
    const uint32_t rgb24 = packedRgba8 & 0x00FFFFFFu;
    return -static_cast<float>(rgb24 + 1u);
}

uint32_t DDGIMaterialMapAtlas::SelectMaxLayersForCapabilities(
    const Rendering::RenderingDeviceCapabilities& caps)
{
    uint32_t tierLayers = kTier3MaxLayers;
    switch (GIWorldLightGrid::SelectTierForCapabilities(caps))
    {
    case GIWorldLightGrid::Tier::T3: tierLayers = kTier3MaxLayers; break;
    case GIWorldLightGrid::Tier::T2: tierLayers = kTier2MaxLayers; break;
    case GIWorldLightGrid::Tier::T1: tierLayers = kTier1MaxLayers; break;
    case GIWorldLightGrid::Tier::T0: tierLayers = kTier0MaxLayers; break;
    }
    const uint32_t deviceLimit = caps.maxTextureArrayLayers > 0u ? caps.maxTextureArrayLayers : tierLayers;
    return std::clamp(std::min(tierLayers, deviceLimit), 1u, kTier3MaxLayers);
}

DDGIMaterialMapAtlas::DDGIMaterialMapAtlas(Rendering::IDevice* device, MaterialSystem* materials)
    : m_Device(device), m_Materials(materials)
{
    if (m_Device)
        m_MaxLayers = SelectMaxLayersForCapabilities(m_Device->GetCapabilities());
}

DDGIMaterialMapAtlas::~DDGIMaterialMapAtlas()
{
    if (!m_Device)
        return;
    ReleaseAll();
    for (const RetiredResources& retired : m_Retired)
        DestroyRetired(retired);
    m_Retired.clear();
    for (RetiredReadbackRing& retired : m_RetiredReadbackRings)
    {
        if (retired.Ring)
            retired.Ring->Destroy(m_Device);
    }
    m_RetiredReadbackRings.clear();
}

void DDGIMaterialMapAtlas::OnFrameSubmittedRG(const Rendering::RenderGraph::RGFrame& frame,
                                              const Rendering::IDevice::GpuSyncToken& token)
{
    if (m_OverflowReadbackRing)
        m_OverflowReadbackRing->OnFrameSubmitted(frame, token);
}

void DDGIMaterialMapAtlas::OnFrameStreamRetiredRG(const Rendering::RenderGraph::RGFrame& frame)
{
    if (m_OverflowReadbackRing)
        m_OverflowReadbackRing->OnFrameStreamRetired(frame);
}

void DDGIMaterialMapAtlas::SetMaxLayers(uint32_t maxLayers)
{
    const uint32_t clamped = std::clamp(maxLayers, 1u, kTier3MaxLayers);
    if (clamped == m_MaxLayers)
        return;
    m_MaxLayers = clamped;
    m_HaveSweptStamp = false;
}

Rendering::TextureViewHandle DDGIMaterialMapAtlas::GetMipView(uint32_t mip) const
{
    if (mip >= kMipCount)
        return {};
    return m_MipViews[mip];
}

uint64_t DDGIMaterialMapAtlas::GetAtlasTextureBytes() const
{
    if (!m_Texture.IsValid())
        return 0u;
    return static_cast<uint64_t>(GetTextureLayerCount()) * kBytesPerLayer;
}

uint64_t DDGIMaterialMapAtlas::GetTotalGpuBytes() const
{
    return GetAtlasTextureBytes() + m_TableBytes + m_MeanDiffuseBytes;
}

const DDGIMaterialMapAtlas::MaterialRecord& DDGIMaterialMapAtlas::GetRecordForMaterialSlot(
    uint32_t gpuSceneMaterialIndex) const
{
    if (gpuSceneMaterialIndex >= m_RecordsByMaterialSlot.size())
        return kDefaultRecord;
    return m_RecordsByMaterialSlot[gpuSceneMaterialIndex];
}

void DDGIMaterialMapAtlas::PollOverflowReadback()
{
    if (!m_Device || !m_OverflowReadbackRing || !m_OverflowReadbackRing->IsInitialized())
        return;

    OverflowReadbackPayload payload{};
    const void* mapped = m_OverflowReadbackRing->MapNewestReady(m_Device, &payload);
    if (!mapped)
        return;

    bool anyUpdated = false;
    if (payload.LayoutEpoch == m_LayoutEpoch && payload.ByteCount >= sizeof(uint32_t))
    {
        const auto* packedMeans = static_cast<const uint32_t*>(mapped);
        const size_t valueCount = static_cast<size_t>(payload.ByteCount / sizeof(uint32_t));
        for (const OverflowDesc& ov : m_OverflowDescs)
        {
            if (ov.MaterialSlot >= valueCount || ov.MaterialSlot >= m_RecordsByMaterialSlot.size())
                continue;
            const uint32_t gpuMean = packedMeans[ov.MaterialSlot];
            const uint64_t keyHash =
                ComputeOverflowKeyHash(ov.Source, ov.MetallicSource, ov.BaseColorFactor, ov.MetallicFactor);
            m_CachedOverflowMeans[ov.MaterialSlot] = CachedOverflowMean{keyHash, gpuMean};
            if (m_RecordsByMaterialSlot[ov.MaterialSlot].MeanDiffusePacked != gpuMean)
            {
                m_RecordsByMaterialSlot[ov.MaterialSlot].MeanDiffusePacked = gpuMean;
                anyUpdated = true;
            }
        }
    }
    m_OverflowReadbackRing->Unmap(m_Device);
    if (anyUpdated)
        ++m_LayoutEpoch;
}

void DDGIMaterialMapAtlas::Refresh()
{
    if (!m_Device || !m_Materials)
        return;

    ++m_FrameClock;
    CollectRetired();
    PollOverflowReadback();

    const MaterialRegistryStamp stamp = m_Materials->GetRegistryStamp();
    if (m_HaveSweptStamp && stamp == m_SweptStamp && m_Texture.IsValid())
    {
        RearmPendingWork();
        return;
    }
    m_SweptStamp = stamp;
    m_HaveSweptStamp = true;

    std::vector<LayerDesc> layerDescs;
    std::vector<OverflowDesc> overflowDescs;
    std::vector<MaterialRecord> records;
    LayerAssigner assigner;
    uint32_t overflowCount = 0u;
    const uint32_t maxLayers = m_MaxLayers;

    // Iterate in deterministic GPU material-slot order so registry rehashes cannot scramble layer indices.
    struct SlotMaterial
    {
        uint32_t Slot = 0u;
        const Material* Mat = nullptr;
    };
    std::vector<SlotMaterial> orderedMaterials;
    m_Materials->Registry().ForEach(
        [&orderedMaterials](const GUID&, const Material& material)
        {
            const uint32_t slot = material.GetGpuSceneMaterialIndex();
            if (slot == Material::kInvalidSSBOIndex || slot >= kMaxMaterialSlots)
                return;
            orderedMaterials.push_back(SlotMaterial{slot, &material});
        });
    std::sort(orderedMaterials.begin(), orderedMaterials.end(),
              [](const SlotMaterial& a, const SlotMaterial& b) { return a.Slot < b.Slot; });

    for (const SlotMaterial& entry : orderedMaterials)
    {
        const uint32_t slot = entry.Slot;
        const Material& material = *entry.Mat;

        const ColorLinear baseColor = ReadMaterialBaseColor(material);
        const float metallicFactor = Math::Clamp01(material.GetFloat(kMetallicParamName, 0.0f));
        const Rendering::TextureHandle albedoTex =
            AlbedoMapsEnabled() ? material.GetTexture(kAlbedoSlotName) : Rendering::TextureHandle{};
        const Rendering::TextureHandle metallicTex =
            MetallicMapsEnabled() ? material.GetTexture(kMetallicSlotName) : Rendering::TextureHandle{};
        const Rendering::TextureHandle emissiveTex =
            EmissiveMapsEnabled() ? material.GetTexture(kEmissiveSlotName) : Rendering::TextureHandle{};

        MaterialRecord record{};
        record.AlphaCutoff =
            (material.GetAlphaMode() == MaterialAlphaMode::Mask)
                ? Math::Clamp01(material.GetFloat(kAlphaCutoffParamName, kDefaultAlphaCutoff))
                : 0.0f;
        record.MeanDiffusePacked =
            ComputeSeedMeanDiffuse(baseColor, metallicFactor, metallicTex.IsValid());

        bool diffuseOverflow = false;
        record.AlbedoLayer = assigner.AssignDiffuse(layerDescs, maxLayers, albedoTex, metallicTex, baseColor,
                                                    metallicFactor, slot, diffuseOverflow);

        bool emissiveOverflow = false;
        record.EmissiveLayer =
            material.IsTextureAwaited(kEmissiveSlotName)
                ? kAwaitedLayer
                : assigner.AssignEmissive(layerDescs, maxLayers, emissiveTex, emissiveOverflow);

        if (diffuseOverflow)
        {
            const uint64_t ovKey =
                ComputeOverflowKeyHash(albedoTex, metallicTex, baseColor, metallicFactor);
            if (const auto cached = m_CachedOverflowMeans.find(slot);
                cached != m_CachedOverflowMeans.end() && cached->second.KeyHash == ovKey)
            {
                record.MeanDiffusePacked = cached->second.PackedMean;
            }
            overflowDescs.push_back(OverflowDesc{slot, albedoTex, metallicTex, baseColor, metallicFactor});
        }
        if (diffuseOverflow || emissiveOverflow)
            ++overflowCount;

        if (records.size() <= slot)
            records.resize(slot + 1u);
        records[slot] = record;
    }

    uint64_t hash = Hashing::kFnv1a64OffsetBasis;
    hash = Hashing::Fnv1a64Value(hash, m_MaxLayers);
    for (const LayerDesc& desc : layerDescs)
    {
        hash = Hashing::Fnv1a64Value(hash, desc.Kind);
        hash = Hashing::Fnv1a64Value(hash, desc.Source.id);
        hash = Hashing::Fnv1a64Value(hash, desc.MetallicSource.id);
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(desc.BaseColorFactor.r));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(desc.BaseColorFactor.g));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(desc.BaseColorFactor.b));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(desc.BaseColorFactor.a));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(desc.MetallicFactor));
    }
    for (const OverflowDesc& ov : overflowDescs)
    {
        hash = Hashing::Fnv1a64Value(hash, ov.MaterialSlot);
        hash = Hashing::Fnv1a64Value(hash, ov.Source.id);
        hash = Hashing::Fnv1a64Value(hash, ov.MetallicSource.id);
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(ov.BaseColorFactor.r));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(ov.BaseColorFactor.g));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(ov.BaseColorFactor.b));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(ov.BaseColorFactor.a));
        hash = Hashing::Fnv1a64Value(hash, CanonicalFloatBits(ov.MetallicFactor));
    }
    for (const MaterialRecord& record : records)
        hash = Hashing::Fnv1a64Value(hash, record);

    if (hash == m_LayoutHash && m_Texture.IsValid())
    {
        RearmPendingWork();
        return;
    }

    if (overflowCount > 0u)
    {
        if (overflowCount != m_LastWarnedOverflowCount || m_MaxLayers != m_LastWarnedMaxLayers)
        {
            m_LastWarnedOverflowCount = overflowCount;
            m_LastWarnedMaxLayers = m_MaxLayers;
            Logger::Log::Warning(
                "DDGIMaterialMapAtlas: {} material(s) exceeded this device's {}-layer cap and use a 4-byte "
                "mean diffuse color. Use fewer unique textured materials in the scene.",
                overflowCount, m_MaxLayers);
        }
    }
    else
    {
        m_LastWarnedOverflowCount = 0u;
        m_LastWarnedMaxLayers = 0u;
    }

    // Promote recorded fills before checking per-layer reuse so unchanged layers stay resident.
    for (FillLatch& fill : m_LayerFill)
    {
        if (!fill.Filled && fill.Recorded && fill.Recorded->load(std::memory_order_acquire))
        {
            fill.Filled = true;
            fill.Recorded.reset();
        }
    }

    const uint32_t neededLayers = static_cast<uint32_t>(layerDescs.size());
    const bool needNewTexture = !m_Texture.IsValid() || neededLayers > m_TextureLayerCapacity ||
                                m_TextureLayerCapacity > m_MaxLayers;
    if (needNewTexture)
    {
        const uint32_t targetCapacity =
            ComputeTargetLayerCapacity(neededLayers, m_TextureLayerCapacity, m_MaxLayers);
        m_LayerDescs = std::move(layerDescs);
        RecreateTexture(targetCapacity);
        m_LayerFill.assign(m_LayerDescs.size(), FillLatch{});
    }
    else
    {
        std::vector<FillLatch> nextLayerFill(layerDescs.size());
        const size_t sharedCount = std::min(layerDescs.size(), m_LayerDescs.size());
        for (size_t i = 0; i < sharedCount; ++i)
        {
            if (layerDescs[i].ContentEquals(m_LayerDescs[i]))
                nextLayerFill[i] = std::move(m_LayerFill[i]);
        }
        m_LayerDescs = std::move(layerDescs);
        m_LayerFill = std::move(nextLayerFill);
    }

    m_OverflowDescs = std::move(overflowDescs);
    m_OverflowMaterialCount = overflowCount;
    m_RecordsByMaterialSlot = std::move(records);
    m_LayoutHash = hash;
    ++m_LayoutEpoch;

    // UploadTables replaces m_TableBuffer and m_MeanDiffuseBuffer; re-arm one batched mean writeback.
    m_MeanWritebackFill.assign(m_LayerDescs.size(), FillLatch{});
    m_MeanWritebackBatchRecorded.reset();
    m_OverflowFill.assign(m_OverflowDescs.size(), FillLatch{});

    UploadTables();
    RearmPendingWork();

    Logger::Log::Info("DDGIMaterialMapAtlas: {} layers ({}x{}x{} mips, {} B) across {} slots (overflow={})",
                      m_LayerDescs.size(), kLayerSize, kLayerSize, kMipCount, GetAtlasTextureBytes(),
                      m_RecordsByMaterialSlot.size(), m_OverflowMaterialCount);
}

void DDGIMaterialMapAtlas::RearmPendingWork()
{
    m_PendingBlits.clear();
    m_PendingMeanWritebacks.clear();
    m_PendingOverflows.clear();
    if (!m_Texture.IsValid())
        return;

    m_LayerFill.resize(m_LayerDescs.size());
    m_MeanWritebackFill.resize(m_LayerDescs.size());
    for (uint32_t layer = 0u; layer < m_LayerDescs.size(); ++layer)
    {
        FillLatch& fill = m_LayerFill[layer];
        FillLatch& meanFill = m_MeanWritebackFill[layer];
        if (!fill.Filled && fill.Recorded && fill.Recorded->load(std::memory_order_acquire))
        {
            fill.Filled = true;
            fill.Recorded.reset();
            meanFill.Filled = true;
            meanFill.Recorded.reset();
        }
        if (!meanFill.Filled && meanFill.Recorded && meanFill.Recorded->load(std::memory_order_acquire))
        {
            meanFill.Filled = true;
            meanFill.Recorded.reset();
        }

        const LayerDesc& desc = m_LayerDescs[layer];
        if (!fill.Filled)
        {
            if (!desc.Source.IsValid() && !desc.MetallicSource.IsValid())
                continue;
            if (!fill.Recorded)
                fill.Recorded = std::make_shared<std::atomic<bool>>(false);
            m_PendingBlits.push_back(PendingBlit{desc.Kind, desc.Source, desc.MetallicSource,
                                                 desc.BaseColorFactor, desc.MetallicFactor, layer,
                                                 desc.MaterialSlots, fill.Recorded});
        }
        else if (desc.Kind == LayerKind::Diffuse && !desc.MaterialSlots.empty() && !meanFill.Filled)
        {
            if (!m_MeanWritebackBatchRecorded ||
                m_MeanWritebackBatchRecorded->load(std::memory_order_acquire))
            {
                m_MeanWritebackBatchRecorded = std::make_shared<std::atomic<bool>>(false);
            }
            meanFill.Recorded = m_MeanWritebackBatchRecorded;
            m_PendingMeanWritebacks.push_back(PendingMeanWriteback{layer, desc.MaterialSlots});
        }
    }

    m_OverflowFill.resize(m_OverflowDescs.size());
    for (size_t i = 0; i < m_OverflowDescs.size(); ++i)
    {
        FillLatch& fill = m_OverflowFill[i];
        if (fill.Filled)
            continue;
        if (fill.Recorded && fill.Recorded->load(std::memory_order_acquire))
        {
            fill.Filled = true;
            fill.Recorded.reset();
            continue;
        }
        const OverflowDesc& desc = m_OverflowDescs[i];
        if (!desc.Source.IsValid() && !desc.MetallicSource.IsValid())
            continue;
        if (!fill.Recorded)
            fill.Recorded = std::make_shared<std::atomic<bool>>(false);
        m_PendingOverflows.push_back(PendingOverflow{desc.MaterialSlot, desc.Source, desc.MetallicSource,
                                                     desc.BaseColorFactor, desc.MetallicFactor,
                                                     fill.Recorded});
    }
}

void DDGIMaterialMapAtlas::DeclareAtlasPasses(Rendering::RenderGraph::RGFrame& frame,
                                              const AtlasPassKernels& kernels,
                                              const char* atlasImportName)
{
    namespace RG = Rendering::RenderGraph;
    Refresh();

    if (m_TextureNeedsClear && m_ClearRecorded && m_ClearRecorded->load(std::memory_order_acquire))
    {
        m_TextureNeedsClear = false;
        m_ClearRecorded.reset();
    }

    if (AtlasTraceEnabled())
    {
        Logger::Log::Info(
            "[DDGIAtlasTrace] pending={} writebacks={} overflows={} blitPipeline={} mipPipeline={}",
            m_PendingBlits.size(), m_PendingMeanWritebacks.size(), m_PendingOverflows.size(),
            kernels.BlitPipeline.IsValid() ? "valid" : "INVALID",
            kernels.MipPipeline.IsValid() ? "valid" : "INVALID");
    }

    const bool hasMipWork = !m_PendingBlits.empty() || !m_PendingMeanWritebacks.empty();
    if (!m_TextureNeedsClear && !hasMipWork && m_PendingOverflows.empty())
        return;

    const Rendering::TextureViewHandle mip0View = GetMipView(0u);
    if (!m_Texture.IsValid() || !m_Sampler.IsValid() || !m_TableBuffer.IsValid() ||
        !m_MeanDiffuseBuffer.IsValid() || !mip0View.IsValid())
    {
        return;
    }

    const uint32_t textureLayers = GetTextureLayerCount();
    const RG::RGTexture atlasRG = frame.ImportExternalTexture(
        atlasImportName ? atlasImportName : "DDGI.MaterialMapAtlas", m_Texture,
        Rendering::ResourceState::ShaderResource, Rendering::TextureFormat::RGBA8_UNORM, kMipCount,
        textureLayers);

    bool wroteAtlas = false;

    if (m_TextureNeedsClear)
    {
        if (!m_ClearRecorded)
            m_ClearRecorded = std::make_shared<std::atomic<bool>>(false);
        const std::shared_ptr<std::atomic<bool>> clearRecorded = m_ClearRecorded;
        frame.AddPass(
            "DDGI.MapAtlasClear", Rendering::PassPhase::kEarlySetup,
            [atlasRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(atlasRG, RG::RGTextureWrite::CopyDst);
            },
            [atlasRG, textureLayers, clearRecorded](RG::RGContext& ctx)
            {
                if (!ctx.Cmd)
                    return;
                const Rendering::TextureHandle tex = ctx.GetTexture(atlasRG);
                if (!tex.IsValid())
                    return;
                const ColorLinear kClear(0.0f, 0.0f, 0.0f, 1.0f);
                for (uint32_t mip = 0u; mip < kMipCount; ++mip)
                {
                    for (uint32_t layer = 0u; layer < textureLayers; ++layer)
                        ctx.Cmd->ClearColorImageSubresource(tex, mip, layer, kClear);
                }
                if (clearRecorded)
                    clearRecorded->store(true, std::memory_order_release);
            });
        wroteAtlas = true;
    }

    if ((!hasMipWork && m_PendingOverflows.empty()) || !kernels.BlitPipeline.IsValid() || !kernels.BlitMeta)
    {
        if (wroteAtlas)
            frame.MarkOutput(atlasRG, RG::RGImageLayout::ShaderReadOnly);
        return;
    }

    const RG::RGBuffer tableRG =
        frame.ImportExternalBuffer("DDGI.MaterialMapTable", m_TableBuffer, m_TableBytes);
    const RG::RGBuffer meanDiffuseRG =
        frame.ImportExternalBuffer("DDGI.MaterialMeanDiffuse", m_MeanDiffuseBuffer, m_MeanDiffuseBytes);

    std::vector<uint32_t> mipSlots;
    std::vector<uint32_t> blitSlotOffset(m_PendingBlits.size(), 0u);
    for (size_t i = 0; i < m_PendingBlits.size(); ++i)
    {
        blitSlotOffset[i] = static_cast<uint32_t>(mipSlots.size());
        mipSlots.insert(mipSlots.end(), m_PendingBlits[i].MaterialSlots.begin(),
                        m_PendingBlits[i].MaterialSlots.end());
    }
    const uint32_t writebackPairOffset = static_cast<uint32_t>(mipSlots.size());
    uint32_t writebackPairCount = 0u;
    for (const PendingMeanWriteback& wb : m_PendingMeanWritebacks)
    {
        for (uint32_t slot : wb.MaterialSlots)
        {
            mipSlots.push_back(wb.Layer);
            mipSlots.push_back(slot);
            ++writebackPairCount;
        }
    }
    const uint64_t mipSlotsBytes = std::max<size_t>(mipSlots.size(), 1u) * sizeof(uint32_t);
    auto mipSlotsUpload = frame.AllocUpload(mipSlotsBytes, 256u);
    if (!mipSlotsUpload.Ptr)
    {
        if (wroteAtlas)
            frame.MarkOutput(atlasRG, RG::RGImageLayout::ShaderReadOnly);
        return;
    }
    if (!mipSlots.empty())
        std::memcpy(mipSlotsUpload.Ptr, mipSlots.data(), mipSlots.size() * sizeof(uint32_t));
    else
        *static_cast<uint32_t*>(mipSlotsUpload.Ptr) = 0u;

    constexpr uint32_t kBlitGroupSize = 8u;
    constexpr uint32_t kBlitGroups = (kLayerSize + kBlitGroupSize - 1u) / kBlitGroupSize;
    const RG::RGRange mip0AllLayers{0u, 1u, 0u, RG::kRemaining};

    const Rendering::SamplerHandle sampler = m_Sampler;
    const Rendering::BufferHandle meanDiffuseBuf = m_MeanDiffuseBuffer;
    const uint64_t meanDiffuseBytes = m_MeanDiffuseBytes;
    const Rendering::BufferHandle tableBuf = m_TableBuffer;
    const uint64_t tableBytes = m_TableBytes;
    const bool mipKernelReady = kernels.MipPipeline.IsValid() && kernels.MipMeta != nullptr;

    std::vector<size_t> emittedBlits;
    emittedBlits.reserve(m_PendingBlits.size());
    std::vector<std::shared_ptr<std::atomic<bool>>> blitDispatched(m_PendingBlits.size());

    // Group 1 (mip 0): emit pending dirty blits and overflow reductions before mip 1..6.
    if (mipKernelReady)
    {
        for (size_t bi = 0; bi < m_PendingBlits.size(); ++bi)
        {
            const PendingBlit& blit = m_PendingBlits[bi];
            const Rendering::TextureHandle boundSource =
                blit.Source.IsValid() ? blit.Source : blit.MetallicSource;
            const Rendering::TextureHandle boundMetallic =
                blit.MetallicSource.IsValid() ? blit.MetallicSource : blit.Source;
            if (!boundSource.IsValid() || !boundMetallic.IsValid())
                continue;

            auto ub = frame.AllocUpload<BlitParamsUBO>();
            if (!ub.Valid())
                break;

            const RG::RGTexture sourceRG = frame.ImportExternalTexture(
                "DDGI.MapBlit.Source", boundSource, Rendering::ResourceState::ShaderResource);
            const RG::RGTexture metallicRG = frame.ImportExternalTexture(
                "DDGI.MapBlit.Metallic", boundMetallic, Rendering::ResourceState::ShaderResource);

            const uint32_t mode = (blit.Kind == LayerKind::Emissive) ? 1u : 0u;
            const uint32_t flags = (blit.Source.IsValid() ? 1u : 0u) |
                                   (blit.MetallicSource.IsValid() ? 2u : 0u);
            ub.Ptr->LayerAndSize[0] = blit.Layer;
            ub.Ptr->LayerAndSize[1] = kLayerSize;
            ub.Ptr->LayerAndSize[2] = mode;
            ub.Ptr->LayerAndSize[3] = flags;
            ub.Ptr->MaterialAndFlags[0] = 0u;
            ub.Ptr->MaterialAndFlags[1] = 0u;
            ub.Ptr->MaterialAndFlags[2] = 0u;
            ub.Ptr->MaterialAndFlags[3] = 0u;
            ub.Ptr->BaseColorFactor =
                Mathematics::Vector4(blit.BaseColorFactor.r, blit.BaseColorFactor.g,
                                     blit.BaseColorFactor.b, blit.BaseColorFactor.a);
            ub.Ptr->MetallicAndPad = Mathematics::Vector4(blit.MetallicFactor, 0.0f, 0.0f, 0.0f);

            auto dispatchedFlag = std::make_shared<std::atomic<bool>>(false);
            blitDispatched[bi] = dispatchedFlag;

            frame.AddComputePass(
                "DDGI.MapBlit", Rendering::PassPhase::kEarlySetup,
                [atlasRG, sourceRG, metallicRG, mip0AllLayers](RG::RGPassBuilder& p)
                {
                    p.RequestAsyncCompute();
                    p.PreventCulling();
                    p.Read(sourceRG, RG::RGTextureRead::Sampled);
                    if (metallicRG.Id != sourceRG.Id)
                        p.Read(metallicRG, RG::RGTextureRead::Sampled);
                    p.Write(atlasRG, RG::RGTextureWrite::Storage, mip0AllLayers);
                },
                [ub, mip0View, sampler, boundSource, boundMetallic, meanDiffuseBuf, meanDiffuseBytes,
                 tableBuf, tableBytes, blitPipe = kernels.BlitPipeline, blitLayout = kernels.BlitLayout,
                 blitMeta = kernels.BlitMeta, layerIdx = blit.Layer, dispatchedFlag](RG::RGContext& ctx)
                {
                    auto* dev = ctx.GetDevice();
                    auto* cl = ctx.Cmd;
                    if (!dev || !cl || !blitMeta)
                        return;
                    Rendering::DescriptorSetDesc dsDesc{};
                    dsDesc.layout = blitLayout;
                    dsDesc.transient = true;
                    dsDesc.debugName = "DDGI.MapBlit.Set0";
                    auto ds = dev->CreateDescriptorSet(dsDesc);
                    Rendering::NamedDescriptorWriter wd(dev, ds, *blitMeta, 0u);
                    wd.AddCombinedImageSampler("uSourceTexture", boundSource, sampler);
                    wd.AddCombinedImageSampler("uMetallicTexture", boundMetallic, sampler);
                    wd.AddUniformBuffer("DDGIParams", ub.Buffer, ub.Offset, sizeof(BlitParamsUBO));
                    wd.AddStorageBuffer("DDGIMeanDiffuseOut", meanDiffuseBuf, 0u, meanDiffuseBytes);
                    wd.AddStorageBuffer("DDGIMapTableOut", tableBuf, 0u, tableBytes);
                    if (!wd.TryAddStorageImage("uAtlas", mip0View))
                    {
                        Logger::Log::Error("DDGI.MapBlit: missing 'uAtlas' reflection for layer {}",
                                           layerIdx);
                        return;
                    }
                    wd.Flush();
                    Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(blitPipe);
                    if (!pipe.IsValid())
                        return;
                    cl->SetPipeline(pipe);
                    cl->BindDescriptorSet(0u, ds, pipe);
                    cl->Dispatch(kBlitGroups, kBlitGroups, 1u);
                    dispatchedFlag->store(true, std::memory_order_release);
                });
            wroteAtlas = true;
            emittedBlits.push_back(bi);
        }
    }

    bool emittedOverflows = false;
    for (const PendingOverflow& ov : m_PendingOverflows)
    {
        const Rendering::TextureHandle boundSource =
            ov.Source.IsValid() ? ov.Source : ov.MetallicSource;
        const Rendering::TextureHandle boundMetallic =
            ov.MetallicSource.IsValid() ? ov.MetallicSource : ov.Source;
        if (!boundSource.IsValid() || !boundMetallic.IsValid())
            continue;

        auto ub = frame.AllocUpload<BlitParamsUBO>();
        if (!ub.Valid())
            break;

        const RG::RGTexture sourceRG = frame.ImportExternalTexture(
            "DDGI.MapOverflow.Source", boundSource, Rendering::ResourceState::ShaderResource);
        const RG::RGTexture metallicRG = frame.ImportExternalTexture(
            "DDGI.MapOverflow.Metallic", boundMetallic, Rendering::ResourceState::ShaderResource);

        const uint32_t flags = (ov.Source.IsValid() ? 1u : 0u) |
                               (ov.MetallicSource.IsValid() ? 2u : 0u);
        ub.Ptr->LayerAndSize[0] = 0u;
        ub.Ptr->LayerAndSize[1] = kLayerSize;
        ub.Ptr->LayerAndSize[2] = 2u;  // OverflowMean
        ub.Ptr->LayerAndSize[3] = flags;
        ub.Ptr->MaterialAndFlags[0] = ov.MaterialSlot;
        ub.Ptr->MaterialAndFlags[1] = 0u;
        ub.Ptr->MaterialAndFlags[2] = 0u;
        ub.Ptr->MaterialAndFlags[3] = 0u;
        ub.Ptr->BaseColorFactor =
            Mathematics::Vector4(ov.BaseColorFactor.r, ov.BaseColorFactor.g, ov.BaseColorFactor.b,
                                 ov.BaseColorFactor.a);
        ub.Ptr->MetallicAndPad = Mathematics::Vector4(ov.MetallicFactor, 0.0f, 0.0f, 0.0f);

        frame.AddComputePass(
            "DDGI.MapOverflowMean", Rendering::PassPhase::kEarlySetup,
            [atlasRG, sourceRG, metallicRG, meanDiffuseRG, tableRG, mip0AllLayers](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Read(sourceRG, RG::RGTextureRead::Sampled);
                if (metallicRG.Id != sourceRG.Id)
                    p.Read(metallicRG, RG::RGTextureRead::Sampled);
                // Shader binds uAtlas to mip0View (StorageImage); keep mip 0 in GENERAL layout.
                p.Write(atlasRG, RG::RGTextureWrite::Storage, mip0AllLayers);
                p.Write(meanDiffuseRG, RG::RGBufferWrite::Storage);
                p.Write(tableRG, RG::RGBufferWrite::Storage);
            },
            [ub, mip0View, sampler, boundSource, boundMetallic, meanDiffuseBuf, meanDiffuseBytes,
             tableBuf, tableBytes, blitPipe = kernels.BlitPipeline, blitLayout = kernels.BlitLayout,
             blitMeta = kernels.BlitMeta, recorded = ov.Recorded](RG::RGContext& ctx)
            {
                auto* dev = ctx.GetDevice();
                auto* cl = ctx.Cmd;
                if (!dev || !cl || !blitMeta)
                    return;
                Rendering::DescriptorSetDesc dsDesc{};
                dsDesc.layout = blitLayout;
                dsDesc.transient = true;
                dsDesc.debugName = "DDGI.MapOverflowMean.Set0";
                auto ds = dev->CreateDescriptorSet(dsDesc);
                Rendering::NamedDescriptorWriter wd(dev, ds, *blitMeta, 0u);
                wd.AddCombinedImageSampler("uSourceTexture", boundSource, sampler);
                wd.AddCombinedImageSampler("uMetallicTexture", boundMetallic, sampler);
                wd.AddUniformBuffer("DDGIParams", ub.Buffer, ub.Offset, sizeof(BlitParamsUBO));
                wd.AddStorageBuffer("DDGIMeanDiffuseOut", meanDiffuseBuf, 0u, meanDiffuseBytes);
                wd.AddStorageBuffer("DDGIMapTableOut", tableBuf, 0u, tableBytes);
                if (!wd.TryAddStorageImage("uAtlas", mip0View))
                    return;
                wd.Flush();
                Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(blitPipe);
                if (!pipe.IsValid())
                    return;
                cl->SetPipeline(pipe);
                cl->BindDescriptorSet(0u, ds, pipe);
                cl->Dispatch(1u, 1u, 1u);
                if (recorded)
                    recorded->store(true, std::memory_order_release);
            });
        wroteAtlas = true;
        emittedOverflows = true;
    }

    // Copy overflow mean buffer back to CPU asynchronously so SW records match the GPU overflow mean.
    if (emittedOverflows && meanDiffuseBytes > 0u)
    {
        const bool needRing = !m_OverflowReadbackRing || !m_OverflowReadbackRing->IsInitialized() ||
                              m_OverflowReadbackRing->SlotBytes() < meanDiffuseBytes;
        if (needRing)
        {
            if (m_OverflowReadbackRing && m_OverflowReadbackRing->IsInitialized())
            {
                m_RetiredReadbackRings.push_back(
                    RetiredReadbackRing{std::move(m_OverflowReadbackRing), m_FrameClock});
            }
            m_OverflowReadbackRing =
                std::make_unique<RG::RGReadbackRing<OverflowReadbackPayload>>();
            Rendering::BufferDesc rbDesc{};
            rbDesc.size = std::max<uint64_t>(meanDiffuseBytes, 256u * sizeof(uint32_t));
            rbDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::TransferDst);
            rbDesc.memoryUsage = Rendering::BufferMemoryUsage::Readback;
            rbDesc.flags = Rendering::BufferCreateFlags::PersistentlyMapped;
            rbDesc.debugName = "DDGI.MaterialOverflowMean.Readback";
            const uint32_t slotCount =
                std::max(1u, m_Device->GetFramesInFlight()) +
                RG::RGReadbackRing<OverflowReadbackPayload>::kSlotsPastFramesInFlight;
            m_OverflowReadbackRing->Init(m_Device, rbDesc, slotCount);
        }

        if (m_OverflowReadbackRing && m_OverflowReadbackRing->IsInitialized())
        {
            const OverflowReadbackPayload payload{m_LayoutEpoch, meanDiffuseBytes};
            const Rendering::BufferHandle rbSlot = m_OverflowReadbackRing->BeginWrite(frame, payload);
            if (rbSlot.IsValid())
            {
                const RG::RGBuffer rbRG = frame.ImportExternalBuffer(
                    "DDGI.MaterialOverflowMean.ReadbackSlot", rbSlot, m_OverflowReadbackRing->SlotBytes());
                frame.AddPass(
                    "DDGI.MapOverflowReadback", Rendering::PassPhase::kEarlySetup,
                    [meanDiffuseRG, rbRG](RG::RGPassBuilder& p)
                    {
                        p.PreventCulling();
                        p.Read(meanDiffuseRG, RG::RGBufferRead::CopySrc);
                        p.Write(rbRG, RG::RGBufferWrite::CopyDst);
                    },
                    [meanDiffuseBuf, rbSlot, meanDiffuseBytes](RG::RGContext& ctx)
                    {
                        if (!ctx.Cmd)
                            return;
                        ctx.Cmd->CopyBuffer(meanDiffuseBuf, rbSlot, meanDiffuseBytes);
                    });
            }
        }
    }

    // Group 2 (mips 1..6): downsample dirty layers, then batch retained mean writebacks into one pass.
    if (mipKernelReady && (!emittedBlits.empty() || writebackPairCount > 0u))
    {
        bool uploadExhausted = false;
        if (!emittedBlits.empty())
        {
            for (uint32_t mip = 1u; mip < kMipCount && !uploadExhausted; ++mip)
            {
                const Rendering::TextureViewHandle srcView = GetMipView(mip - 1u);
                const Rendering::TextureViewHandle dstView = GetMipView(mip);
                if (!srcView.IsValid() || !dstView.IsValid())
                    break;

                const RG::RGRange srcRange{mip - 1u, 1u, 0u, RG::kRemaining};
                const RG::RGRange dstRange{mip, 1u, 0u, RG::kRemaining};
                const uint32_t dstSize = std::max(kLayerSize >> mip, 1u);
                const uint32_t mipGroups = (dstSize + kBlitGroupSize - 1u) / kBlitGroupSize;
                const bool isLastMip = (mip == kMipCount - 1u);

                for (size_t bi : emittedBlits)
                {
                    const PendingBlit& blit = m_PendingBlits[bi];
                    auto mipUb = frame.AllocUpload<MipParamsUBO>();
                    if (!mipUb.Valid())
                    {
                        uploadExhausted = true;
                        break;
                    }

                    const bool isDiffuse = blit.Kind == LayerKind::Diffuse;
                    const uint32_t slotCount = static_cast<uint32_t>(blit.MaterialSlots.size());
                    const bool writesMean = isLastMip && isDiffuse && slotCount > 0u;

                    mipUb.Ptr->LayerAndDims[0] = blit.Layer;
                    mipUb.Ptr->LayerAndDims[1] = dstSize;
                    mipUb.Ptr->LayerAndDims[2] = mip;
                    mipUb.Ptr->LayerAndDims[3] = isDiffuse ? 1u : 0u;
                    mipUb.Ptr->SlotRange[0] = blitSlotOffset[bi];
                    mipUb.Ptr->SlotRange[1] = slotCount;
                    mipUb.Ptr->SlotRange[2] = 0u;
                    mipUb.Ptr->SlotRange[3] = 0u;

                    frame.AddComputePass(
                        "DDGI.MapMip", Rendering::PassPhase::kEarlySetup,
                        [atlasRG, meanDiffuseRG, tableRG, srcRange, dstRange, writesMean](RG::RGPassBuilder& p)
                        {
                            p.RequestAsyncCompute();
                            p.PreventCulling();
                            p.Read(atlasRG, RG::RGTextureRead::Sampled, srcRange);
                            p.Write(atlasRG, RG::RGTextureWrite::Storage, dstRange);
                            if (writesMean)
                            {
                                p.Write(meanDiffuseRG, RG::RGBufferWrite::Storage);
                                p.Write(tableRG, RG::RGBufferWrite::Storage);
                            }
                        },
                        [mipUb, srcView, dstView, sampler, mipSlotsUpload, mipSlotsBytes, meanDiffuseBuf,
                         meanDiffuseBytes, tableBuf, tableBytes, mipPipe = kernels.MipPipeline,
                         mipLayout = kernels.MipLayout, mipMeta = kernels.MipMeta, mipGroups, isLastMip,
                         recorded = blit.Recorded, mip0Done = blitDispatched[bi]](RG::RGContext& ctx)
                        {
                            auto* dev = ctx.GetDevice();
                            auto* cl = ctx.Cmd;
                            if (!dev || !cl || !mipMeta)
                                return;
                            Rendering::DescriptorSetDesc dsDesc{};
                            dsDesc.layout = mipLayout;
                            dsDesc.transient = true;
                            dsDesc.debugName = "DDGI.MapMip.Set0";
                            auto ds = dev->CreateDescriptorSet(dsDesc);
                            Rendering::NamedDescriptorWriter wd(dev, ds, *mipMeta, 0u);
                            wd.AddUniformBuffer("DDGIParams", mipUb.Buffer, mipUb.Offset,
                                                sizeof(MipParamsUBO));
                            wd.AddStorageBuffer("DDGIMipSlotList", mipSlotsUpload.Buffer,
                                                mipSlotsUpload.Offset, mipSlotsBytes);
                            wd.AddStorageBuffer("DDGIMeanDiffuseOut", meanDiffuseBuf, 0u, meanDiffuseBytes);
                            wd.AddStorageBuffer("DDGIMapTableOut", tableBuf, 0u, tableBytes);
                            if (!wd.TryAddCombinedImageSampler("uSrcMip", srcView, sampler) ||
                                !wd.TryAddStorageImage("uDstMip", dstView))
                            {
                                return;
                            }
                            wd.Flush();

                            Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(mipPipe);
                            if (!pipe.IsValid())
                                return;
                            cl->SetPipeline(pipe);
                            cl->BindDescriptorSet(0u, ds, pipe);
                            cl->Dispatch(mipGroups, mipGroups, 1u);
                            if (isLastMip && recorded && mip0Done &&
                                mip0Done->load(std::memory_order_acquire))
                            {
                                recorded->store(true, std::memory_order_release);
                            }
                        });
                    wroteAtlas = true;
                }
            }
        }

        if (writebackPairCount > 0u && !uploadExhausted)
        {
            constexpr uint32_t kWritebackGroupSize = kBlitGroupSize * kBlitGroupSize;
            const Rendering::TextureViewHandle srcView = GetMipView(kMipCount - 2u);
            const Rendering::TextureViewHandle dstView = GetMipView(kMipCount - 1u);
            auto mipUb = frame.AllocUpload<MipParamsUBO>();
            if (srcView.IsValid() && dstView.IsValid() && mipUb.Valid())
            {
                const RG::RGRange srcRange{kMipCount - 2u, 1u, 0u, RG::kRemaining};
                const RG::RGRange dstRange{kMipCount - 1u, 1u, 0u, RG::kRemaining};
                const uint32_t writebackGroups =
                    (writebackPairCount + kWritebackGroupSize - 1u) / kWritebackGroupSize;

                mipUb.Ptr->LayerAndDims[0] = 0u;
                mipUb.Ptr->LayerAndDims[1] = 1u;
                mipUb.Ptr->LayerAndDims[2] = kMipCount - 1u;
                mipUb.Ptr->LayerAndDims[3] = 1u;
                mipUb.Ptr->SlotRange[0] = writebackPairOffset;
                mipUb.Ptr->SlotRange[1] = writebackPairCount;
                mipUb.Ptr->SlotRange[2] = 1u;
                mipUb.Ptr->SlotRange[3] = 0u;

                const std::shared_ptr<std::atomic<bool>> batchRecorded = m_MeanWritebackBatchRecorded;
                frame.AddComputePass(
                    "DDGI.MapMeanWriteback", Rendering::PassPhase::kEarlySetup,
                    [atlasRG, meanDiffuseRG, tableRG, srcRange, dstRange](RG::RGPassBuilder& p)
                    {
                        p.RequestAsyncCompute();
                        p.PreventCulling();
                        p.Read(atlasRG, RG::RGTextureRead::Sampled, srcRange);
                        p.Write(atlasRG, RG::RGTextureWrite::Storage, dstRange);
                        p.Write(meanDiffuseRG, RG::RGBufferWrite::Storage);
                        p.Write(tableRG, RG::RGBufferWrite::Storage);
                    },
                    [mipUb, srcView, dstView, sampler, mipSlotsUpload, mipSlotsBytes, meanDiffuseBuf,
                     meanDiffuseBytes, tableBuf, tableBytes, mipPipe = kernels.MipPipeline,
                     mipLayout = kernels.MipLayout, mipMeta = kernels.MipMeta, writebackGroups,
                     batchRecorded](RG::RGContext& ctx)
                    {
                        auto* dev = ctx.GetDevice();
                        auto* cl = ctx.Cmd;
                        if (!dev || !cl || !mipMeta)
                            return;
                        Rendering::DescriptorSetDesc dsDesc{};
                        dsDesc.layout = mipLayout;
                        dsDesc.transient = true;
                        dsDesc.debugName = "DDGI.MapMeanWriteback.Set0";
                        auto ds = dev->CreateDescriptorSet(dsDesc);
                        Rendering::NamedDescriptorWriter wd(dev, ds, *mipMeta, 0u);
                        wd.AddUniformBuffer("DDGIParams", mipUb.Buffer, mipUb.Offset, sizeof(MipParamsUBO));
                        wd.AddStorageBuffer("DDGIMipSlotList", mipSlotsUpload.Buffer,
                                            mipSlotsUpload.Offset, mipSlotsBytes);
                        wd.AddStorageBuffer("DDGIMeanDiffuseOut", meanDiffuseBuf, 0u, meanDiffuseBytes);
                        wd.AddStorageBuffer("DDGIMapTableOut", tableBuf, 0u, tableBytes);
                        if (!wd.TryAddCombinedImageSampler("uSrcMip", srcView, sampler) ||
                            !wd.TryAddStorageImage("uDstMip", dstView))
                        {
                            return;
                        }
                        wd.Flush();

                        Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(mipPipe);
                        if (!pipe.IsValid())
                            return;
                        cl->SetPipeline(pipe);
                        cl->BindDescriptorSet(0u, ds, pipe);
                        cl->Dispatch(writebackGroups, 1u, 1u);
                        if (batchRecorded)
                            batchRecorded->store(true, std::memory_order_release);
                    });
                wroteAtlas = true;
            }
        }
    }

    if (wroteAtlas)
        frame.MarkOutput(atlasRG, RG::RGImageLayout::ShaderReadOnly);
}

Rendering::BufferHandle DDGIMaterialMapAtlas::CreateStorageBuffer(uint64_t bytes, const char* debugName)
{
    Rendering::BufferDesc desc{};
    desc.size = bytes;
    desc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage) |
                 static_cast<uint32_t>(Rendering::BufferUsage::TransferDst) |
                 static_cast<uint32_t>(Rendering::BufferUsage::TransferSrc);
    desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    desc.persistent = true;
    desc.debugName = debugName;
    return m_Device->CreateBuffer(desc);
}

void DDGIMaterialMapAtlas::DestroyRetired(const RetiredResources& retired)
{
    // Destroy views before the parent texture to satisfy Vulkan image-view lifetime rules.
    for (const Rendering::TextureViewHandle& view : retired.MipViews)
    {
        if (view.IsValid())
            m_Device->DestroyTextureView(view);
    }
    if (retired.Texture.IsValid())
        m_Device->DestroyTexture(retired.Texture);
    if (retired.Buffer.IsValid())
        m_Device->DestroyBuffer(retired.Buffer);
}

void DDGIMaterialMapAtlas::RecreateTexture(uint32_t layerCount)
{
    if (m_Texture.IsValid())
    {
        m_Retired.push_back(RetiredResources{m_Texture, m_MipViews, {}, m_FrameClock});
        m_Texture = {};
        m_MipViews = {};
        m_TextureLayerCapacity = 0u;
    }

    const uint32_t actualLayers = std::max(layerCount, 1u);
    Rendering::TextureDesc desc{};
    desc.width = kLayerSize;
    desc.height = kLayerSize;
    desc.depth = 1u;
    desc.mipLevels = kMipCount;
    desc.arrayLayers = actualLayers;
    desc.flags = Rendering::TextureCreateFlags::ForceArrayView;
    desc.sampleCount = 1u;
    desc.format = static_cast<uint32_t>(Rendering::TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                       Rendering::TextureUsage::ShaderResource |
                                       Rendering::TextureUsage::TransferDst |
                                       Rendering::TextureUsage::TransferSrc);
    desc.persistent = true;
    desc.initialState = Rendering::ResourceState::ShaderResource;
    desc.debugName = "DDGI.MaterialMapAtlas";
    m_Texture = m_Device->CreateTexture(desc);
    if (!m_Texture.IsValid())
    {
        Logger::Log::Error("DDGIMaterialMapAtlas: failed to create {}-layer 64x64x{} atlas", actualLayers,
                           kMipCount);
        return;
    }
    m_TextureLayerCapacity = actualLayers;
    m_TextureNeedsClear = true;
    m_ClearRecorded.reset();

    for (uint32_t mip = 0u; mip < kMipCount; ++mip)
    {
        Rendering::TextureViewDesc vd{};
        vd.aspect = Rendering::TextureAspect::Color;
        vd.viewType = Rendering::TextureViewType::View2DArray;
        vd.baseMip = mip;
        vd.levelCount = 1u;
        vd.baseLayer = 0u;
        vd.layerCount = actualLayers;
        vd.debugName = "DDGI.MaterialMapAtlas.MipView";
        m_MipViews[mip] = m_Device->CreateTextureView(m_Texture, vd);
    }

    if (!m_Sampler.IsValid())
    {
        m_Sampler = m_Device->CreateSampler(
            Rendering::SamplerDesc::MaterialLinearRepeat("DDGI.MaterialMapAtlasSampler"));
    }
}

void DDGIMaterialMapAtlas::UploadTables()
{
    // Exact 16 B mirror of ddgi_trace_common.glsl's GE_DDGIMaterialMapRecord.
    struct TableRow
    {
        Mathematics::Vector4 Layers;  // x=diffuse, y=emissive, z=encodedMeanDiffuse, w=alphaCutoff
    };
    static_assert(sizeof(TableRow) == 16u, "TableRow must match GE_DDGIMaterialMapRecord");

    if (m_TableBuffer.IsValid())
    {
        m_Retired.push_back(RetiredResources{{}, {}, m_TableBuffer, m_FrameClock});
        m_TableBuffer = {};
        m_TableBytes = 0u;
    }
    if (m_MeanDiffuseBuffer.IsValid())
    {
        m_Retired.push_back(RetiredResources{{}, {}, m_MeanDiffuseBuffer, m_FrameClock});
        m_MeanDiffuseBuffer = {};
        m_MeanDiffuseBytes = 0u;
    }

    const size_t slotCount = std::max<size_t>(m_RecordsByMaterialSlot.size(), 1u);
    const uint32_t defaultPacked = PackUnorm4x8(ColorLinear(1.0f, 1.0f, 1.0f, 1.0f));
    const TableRow defaultRow{
        Mathematics::Vector4(kNoLayer, kNoLayer, EncodeMeanDiffuseLayerZ(defaultPacked), 0.0f)};
    std::vector<TableRow> rows(slotCount, defaultRow);
    std::vector<uint32_t> meanDiffuse(slotCount, defaultPacked);

    for (size_t i = 0; i < m_RecordsByMaterialSlot.size(); ++i)
    {
        const MaterialRecord& record = m_RecordsByMaterialSlot[i];
        meanDiffuse[i] = record.MeanDiffusePacked;
        rows[i] = TableRow{
            Mathematics::Vector4(record.AlbedoLayer, record.EmissiveLayer,
                                 EncodeMeanDiffuseLayerZ(record.MeanDiffusePacked), record.AlphaCutoff)};
    }

    const uint64_t tableBytes = rows.size() * sizeof(TableRow);
    m_TableBuffer = CreateStorageBuffer(tableBytes, "DDGI.MaterialMapTable");
    if (m_TableBuffer.IsValid())
    {
        m_Device->UpdateBuffer(m_TableBuffer, 0u, tableBytes, rows.data());
        m_TableBytes = tableBytes;
    }
    else
    {
        Logger::Log::Error("DDGIMaterialMapAtlas: failed to create material map table buffer");
    }

    const uint64_t meanBytes = meanDiffuse.size() * sizeof(uint32_t);
    m_MeanDiffuseBuffer = CreateStorageBuffer(meanBytes, "DDGI.MaterialMeanDiffuse");
    if (m_MeanDiffuseBuffer.IsValid())
    {
        m_Device->UpdateBuffer(m_MeanDiffuseBuffer, 0u, meanBytes, meanDiffuse.data());
        m_MeanDiffuseBytes = meanBytes;
    }
    else
    {
        Logger::Log::Error("DDGIMaterialMapAtlas: failed to create mean diffuse buffer");
    }
}

void DDGIMaterialMapAtlas::CollectRetired()
{
    constexpr uint64_t kRetireMargin = Rendering::IDevice::kMaxSupportedFramesInFlight + 1u;
    std::erase_if(m_Retired,
                  [this](const RetiredResources& retired)
                  {
                      if (m_FrameClock - retired.FrameStamp <= kRetireMargin)
                          return false;
                      DestroyRetired(retired);
                      return true;
                  });
    std::erase_if(m_RetiredReadbackRings,
                  [this](RetiredReadbackRing& retired)
                  {
                      if (m_FrameClock - retired.FrameStamp <= kRetireMargin)
                          return false;
                      if (retired.Ring)
                          retired.Ring->Destroy(m_Device);
                      return true;
                  });
}

void DDGIMaterialMapAtlas::DeclareAtlasPasses(Rendering::RenderGraph::RGFrame& frame,
                                              const char* atlasImportName)
{
    if (!m_BlitKernel)
        m_BlitKernel = std::make_unique<DDGIComputeKernel>();
    if (!m_MipKernel)
        m_MipKernel = std::make_unique<DDGIComputeKernel>();
    LoadDDGIComputeKernel(m_Device, "Shaders/ddgi_map_atlas_blit.shaderpkg", *m_BlitKernel,
                          "DDGI.MapBlit");
    LoadDDGIComputeKernel(m_Device, "Shaders/ddgi_map_atlas_mip.shaderpkg", *m_MipKernel,
                          "DDGI.MapMip");

    AtlasPassKernels kernels{};
    kernels.BlitPipeline = m_BlitKernel->PipelineId;
    kernels.BlitLayout = m_BlitKernel->Set0Layout;
    kernels.BlitMeta = m_BlitKernel->Meta.get();
    kernels.MipPipeline = m_MipKernel->PipelineId;
    kernels.MipLayout = m_MipKernel->Set0Layout;
    kernels.MipMeta = m_MipKernel->Meta.get();
    DeclareAtlasPasses(frame, kernels, atlasImportName);
}

void DDGIMaterialMapAtlas::ReleaseAll()
{
    if (m_Texture.IsValid())
        m_Retired.push_back(RetiredResources{m_Texture, m_MipViews, {}, m_FrameClock});
    if (m_TableBuffer.IsValid())
        m_Retired.push_back(RetiredResources{{}, {}, m_TableBuffer, m_FrameClock});
    if (m_MeanDiffuseBuffer.IsValid())
        m_Retired.push_back(RetiredResources{{}, {}, m_MeanDiffuseBuffer, m_FrameClock});
    if (m_OverflowReadbackRing)
    {
        if (m_OverflowReadbackRing->IsInitialized())
            m_RetiredReadbackRings.push_back(
                RetiredReadbackRing{std::move(m_OverflowReadbackRing), m_FrameClock});
        else
            m_OverflowReadbackRing.reset();
    }
    if (m_Sampler.IsValid())
        m_Device->DestroySampler(m_Sampler);

    m_Texture = {};
    m_TextureLayerCapacity = 0u;
    m_TextureNeedsClear = false;
    m_ClearRecorded.reset();
    m_MipViews = {};
    m_TableBuffer = {};
    m_MeanDiffuseBuffer = {};
    m_Sampler = {};
    m_TableBytes = 0u;
    m_MeanDiffuseBytes = 0u;
    m_OverflowMaterialCount = 0u;
    m_LastWarnedOverflowCount = 0u;
    m_LastWarnedMaxLayers = 0u;
    m_LayerDescs.clear();
    m_LayerFill.clear();
    m_MeanWritebackFill.clear();
    m_MeanWritebackBatchRecorded.reset();
    m_OverflowDescs.clear();
    m_OverflowFill.clear();
    m_RecordsByMaterialSlot.clear();
    m_PendingBlits.clear();
    m_PendingMeanWritebacks.clear();
    m_PendingOverflows.clear();
    m_CachedOverflowMeans.clear();
    m_LayoutHash = 0u;
    m_HaveSweptStamp = false;
    m_BlitKernel.reset();
    m_MipKernel.reset();
}

}  // namespace GameEngine::Engine::Renderer
