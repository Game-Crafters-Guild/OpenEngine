#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "Engine/Rendering/MaterialRegistryStamp.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGReadbackRing.h"
#include "Types/Color.h"
#include "Types/Types.h"

namespace GameEngine::Rendering
{
class IDevice;
struct RenderingDeviceCapabilities;
struct ShaderMeta;
namespace RenderGraph
{
class RGFrame;
}
}  // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

class MaterialSystem;
struct DDGIComputeKernel;

/// Owns the 64x64 mipmapped diffuse and emissive material map atlas for GI tracing.
/// Diffuse layers bake baseColor * albedo * (1 - metalness) while preserving opacity alpha.
/// Materials past the tier layer cap fall back to a 4-byte GPU-averaged linear diffuse color.
class DDGIMaterialMapAtlas
{
  public:
    static constexpr uint32_t kLayerSize = 64u;
    static constexpr uint32_t kMipCount = 7u;
    static constexpr uint32_t kBytesPerLayer = 21844u;

    static constexpr uint32_t kTier3MaxLayers = 768u;
    static constexpr uint32_t kTier2MaxLayers = 384u;
    static constexpr uint32_t kTier1MaxLayers = 192u;
    static constexpr uint32_t kTier0MaxLayers = 96u;
    static constexpr uint32_t kMaxLayers = kTier3MaxLayers;

    static constexpr float kNoLayer = -1.0f;
    static constexpr float kAwaitedLayer = -2.0f;
    static constexpr float kOverflowLayer = -3.0f;

    enum class LayerKind : uint8_t
    {
        Diffuse = 0,
        Emissive = 1
    };

    /// Per-material layer assignment, alpha cutoff, and packed mean diffuse. The UV transform stays
    /// in the material row (Material::GetTextureTransformRows of the albedo slot).
    struct MaterialRecord
    {
        float AlbedoLayer = kNoLayer;
        float EmissiveLayer = kNoLayer;
        float AlphaCutoff = 0.0f;
        uint32_t MeanDiffusePacked = 0u;
    };

    /// Compute pipeline handles handed to DeclareAtlasPasses by DDGIProbeFeature and tests.
    struct AtlasPassKernels
    {
        Rendering::ComputePipelineId BlitPipeline{};
        Rendering::DescriptorSetLayoutDesc BlitLayout{};
        const Rendering::ShaderMeta* BlitMeta = nullptr;
        Rendering::ComputePipelineId MipPipeline{};
        Rendering::DescriptorSetLayoutDesc MipLayout{};
        const Rendering::ShaderMeta* MipMeta = nullptr;
    };

    DDGIMaterialMapAtlas(Rendering::IDevice* device, MaterialSystem* materials);
    ~DDGIMaterialMapAtlas();

    DDGIMaterialMapAtlas(const DDGIMaterialMapAtlas&) = delete;
    DDGIMaterialMapAtlas& operator=(const DDGIMaterialMapAtlas&) = delete;

    /// Sweeps the material registry when its stamp moves, polls overflow readback, and re-arms pending fills.
    void Refresh();

    /// Refreshes and declares clear, dirty mip-0 blit/overflow, mip 1..6 downsample, and readback passes.
    void DeclareAtlasPasses(Rendering::RenderGraph::RGFrame& frame, const AtlasPassKernels& kernels,
                            const char* atlasImportName = "DDGI.MaterialMapAtlas");

    /// Refreshes and declares atlas passes using lazily loaded built-in blit and mip compute kernels.
    void DeclareAtlasPasses(Rendering::RenderGraph::RGFrame& frame,
                            const char* atlasImportName = "DDGI.MaterialMapAtlas");

    void OnFrameSubmittedRG(const Rendering::RenderGraph::RGFrame& frame,
                            const Rendering::IDevice::GpuSyncToken& token);
    void OnFrameStreamRetiredRG(const Rendering::RenderGraph::RGFrame& frame);

    uint64_t GetLayoutEpoch() const { return m_LayoutEpoch; }
    const MaterialRecord& GetRecordForMaterialSlot(uint32_t gpuSceneMaterialIndex) const;

    Rendering::TextureHandle GetTexture() const { return m_Texture; }
    uint32_t GetTextureLayerCount() const { return m_TextureLayerCapacity > 0u ? m_TextureLayerCapacity : 1u; }
    Rendering::SamplerHandle GetSampler() const { return m_Sampler; }

    Rendering::BufferHandle GetTableBuffer() const { return m_TableBuffer; }
    uint64_t GetTableBytes() const { return m_TableBytes; }
    uint64_t GetTotalGpuBytes() const;

    static ColorLinear UnpackMeanDiffuseRgb(uint32_t packedRgba8);
    static float EncodeMeanDiffuseLayerZ(uint32_t packedRgba8);
    static uint32_t SelectMaxLayersForCapabilities(const Rendering::RenderingDeviceCapabilities& caps);

  private:
    friend struct DDGIMaterialMapAtlasTestAccess;

    struct PendingBlit
    {
        LayerKind Kind = LayerKind::Diffuse;
        Rendering::TextureHandle Source;
        Rendering::TextureHandle MetallicSource;
        ColorLinear BaseColorFactor = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
        float MetallicFactor = 0.0f;
        uint32_t Layer = 0u;
        std::vector<uint32_t> MaterialSlots;
        std::shared_ptr<std::atomic<bool>> Recorded;
    };

    struct PendingMeanWriteback
    {
        uint32_t Layer = 0u;
        std::vector<uint32_t> MaterialSlots;
    };

    struct PendingOverflow
    {
        uint32_t MaterialSlot = 0u;
        Rendering::TextureHandle Source;
        Rendering::TextureHandle MetallicSource;
        ColorLinear BaseColorFactor = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
        float MetallicFactor = 0.0f;
        std::shared_ptr<std::atomic<bool>> Recorded;
    };

    struct LayerDesc
    {
        LayerKind Kind = LayerKind::Diffuse;
        Rendering::TextureHandle Source;
        Rendering::TextureHandle MetallicSource;
        ColorLinear BaseColorFactor = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
        float MetallicFactor = 0.0f;
        std::vector<uint32_t> MaterialSlots;

        bool ContentEquals(const LayerDesc& other) const;
    };

    struct LayerAssigner;

    struct OverflowDesc
    {
        uint32_t MaterialSlot = 0u;
        Rendering::TextureHandle Source;
        Rendering::TextureHandle MetallicSource;
        ColorLinear BaseColorFactor = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
        float MetallicFactor = 0.0f;
    };

    struct OverflowReadbackPayload
    {
        uint64_t LayoutEpoch = 0u;
        uint64_t ByteCount = 0u;
    };

    struct CachedOverflowMean
    {
        uint64_t KeyHash = 0u;
        uint32_t PackedMean = 0u;
    };

    struct RetiredResources
    {
        Rendering::TextureHandle Texture;
        std::array<Rendering::TextureViewHandle, kMipCount> MipViews{};
        Rendering::BufferHandle Buffer;
        uint64_t FrameStamp = 0u;
    };

    struct RetiredReadbackRing
    {
        std::unique_ptr<Rendering::RenderGraph::RGReadbackRing<OverflowReadbackPayload>> Ring;
        uint64_t FrameStamp = 0u;
    };

    struct FillLatch
    {
        bool Filled = false;
        std::shared_ptr<std::atomic<bool>> Recorded;
    };

    void SetMaxLayers(uint32_t maxLayers);
    uint32_t GetMaxLayers() const { return m_MaxLayers; }
    uint32_t GetOverflowMaterialCount() const { return m_OverflowMaterialCount; }
    uint32_t GetLayerCount() const { return static_cast<uint32_t>(m_LayerDescs.size()); }
    Rendering::TextureViewHandle GetMipView(uint32_t mip) const;
    std::span<const PendingBlit> GetPendingBlits() const { return m_PendingBlits; }
    std::span<const PendingMeanWriteback> GetPendingMeanWritebacks() const { return m_PendingMeanWritebacks; }
    std::span<const PendingOverflow> GetPendingOverflows() const { return m_PendingOverflows; }
    Rendering::BufferHandle GetMeanDiffuseBuffer() const { return m_MeanDiffuseBuffer; }
    uint64_t GetMeanDiffuseBytes() const { return m_MeanDiffuseBytes; }
    uint64_t GetAtlasTextureBytes() const;
    static uint32_t PackUnorm4x8(const ColorLinear& color);

    Rendering::BufferHandle CreateStorageBuffer(uint64_t bytes, const char* debugName);
    void DestroyRetired(const RetiredResources& retired);
    void RecreateTexture(uint32_t layerCount);
    void PollOverflowReadback();
    void RearmPendingWork();
    void UploadTables();
    void CollectRetired();
    void ReleaseAll();

    Rendering::IDevice* m_Device = nullptr;
    MaterialSystem* m_Materials = nullptr;

    Rendering::TextureHandle m_Texture;
    uint32_t m_TextureLayerCapacity = 0u;
    bool m_TextureNeedsClear = false;
    std::shared_ptr<std::atomic<bool>> m_ClearRecorded;
    std::array<Rendering::TextureViewHandle, kMipCount> m_MipViews{};
    Rendering::SamplerHandle m_Sampler;
    Rendering::BufferHandle m_TableBuffer;
    uint64_t m_TableBytes = 0u;
    Rendering::BufferHandle m_MeanDiffuseBuffer;
    uint64_t m_MeanDiffuseBytes = 0u;

    uint32_t m_MaxLayers = kTier3MaxLayers;
    uint32_t m_OverflowMaterialCount = 0u;
    uint32_t m_LastWarnedOverflowCount = 0u;
    uint32_t m_LastWarnedMaxLayers = 0u;

    std::vector<LayerDesc> m_LayerDescs;
    std::vector<FillLatch> m_LayerFill;
    std::vector<FillLatch> m_MeanWritebackFill;
    std::shared_ptr<std::atomic<bool>> m_MeanWritebackBatchRecorded;
    std::vector<OverflowDesc> m_OverflowDescs;
    std::vector<FillLatch> m_OverflowFill;
    std::vector<MaterialRecord> m_RecordsByMaterialSlot;
    std::vector<PendingBlit> m_PendingBlits;
    std::vector<PendingMeanWriteback> m_PendingMeanWritebacks;
    std::vector<PendingOverflow> m_PendingOverflows;
    FastHashMap<uint32_t, CachedOverflowMean> m_CachedOverflowMeans;
    std::unique_ptr<Rendering::RenderGraph::RGReadbackRing<OverflowReadbackPayload>> m_OverflowReadbackRing;
    std::vector<RetiredReadbackRing> m_RetiredReadbackRings;

    uint64_t m_LayoutHash = 0u;
    uint64_t m_LayoutEpoch = 0u;
    MaterialRegistryStamp m_SweptStamp;
    bool m_HaveSweptStamp = false;
    uint64_t m_FrameClock = 0u;
    std::vector<RetiredResources> m_Retired;
    std::unique_ptr<DDGIComputeKernel> m_BlitKernel;
    std::unique_ptr<DDGIComputeKernel> m_MipKernel;
};

}  // namespace GameEngine::Engine::Renderer
