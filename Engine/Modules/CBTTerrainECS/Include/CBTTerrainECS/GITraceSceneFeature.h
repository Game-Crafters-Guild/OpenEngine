#pragma once

#include "CBTTerrain/GITerrainClipmap.h"
#include "CBTTerrain/GIWaterPlaneList.h"
#include "CBTTerrainECS/TerrainShadowBake.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGFrameStamp.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::TerrainECS
{
class TerrainRenderFeature;
struct TerrainInstanceInfo;
} // namespace GameEngine::TerrainECS

namespace GameEngine::CBTTerrainECS
{

/// The GI viewpoint owner supplies the anchor sector and the clipmap center for one frame.
struct GITraceSceneRequest
{
    Mathematics::Vector3Int AnchorSector{};
    Mathematics::WorldPosition ClipmapCenterWS{};
};

/// Per-frame RG handles and GPU parameters returned to the requesting GI consumer.
struct GITraceSceneFrame
{
    Rendering::RenderGraph::RGTexture TerrainBase{};
    Rendering::RenderGraph::RGTexture TerrainMinMax{};
    Rendering::RenderGraph::RGBuffer WaterPlanes{};
    CBTTerrain::GITerrainClipmapGPUParams ClipmapGPUParams{};
    Rendering::SamplerHandle ClipmapPointSampler{};
    Mathematics::Vector3Int WaterAnchorSector{};
    uint32_t WaterPlaneCount = 0u;
    uint64_t TerrainBakeSerial = 0u;
    uint64_t WaterContentKey = 0u;

    bool HasTerrainClipmap() const { return TerrainBase.IsValid() && TerrainMinMax.IsValid(); }
    bool HasWaterPlanes() const { return WaterPlanes.IsValid() && WaterPlaneCount > 0u; }
};

/// Owns the Form 1 GI terrain clipmap (6.00 MiB nested RG32_UINT base + RG32_FLOAT min/max pyramid)
/// and the analytic GI water-plane SSBO (GI after-release survey, trace scene). Declares only in
/// frames where an active GI consumer requests it via DeclareForConsumer.
class GITraceSceneFeature final : public Engine::Renderer::IRenderFeature
{
  public:
    GITraceSceneFeature();
    ~GITraceSceneFeature() override;
    GITraceSceneFeature(const GITraceSceneFeature&) = delete;
    GITraceSceneFeature& operator=(const GITraceSceneFeature&) = delete;

    /// True when the scene has active planar or spherical CBT terrain, or at least one traceable calm water plane.
    /// Single source of truth shared by producer guards and consumer Class 0 gates; zero allocations.
    static bool HasTraceableTerrainOrWater(const Engine::Renderer::RenderServices& rs);

    /// Declares terrain clipmap and water planes for `frame` if not yet declared and returns handles.
    /// The first request of a frame sets the clipmap center and primary water anchor; later callers
    /// in another XZ sector receive rebased clipmap parameters and a re-anchored water buffer.
    GITraceSceneFrame DeclareForConsumer(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                                         const GITraceSceneRequest& request);

    /// Forgets dead handles after an in-place device rebuild so the next requested frame recreates them.
    void OnDeviceRebuilt(Rendering::IDevice* device) override;

    /// Clears frame-scoped stamps tied to a retiring frame stream so recycled addresses never match stale state.
    void OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame) override;

  private:
    friend struct GITraceSceneFeatureTestAccess;

    enum class BakeVariant : uint8_t
    {
        Bindless,
        Paged,
        NoBindless,
    };

    struct Kernel
    {
        bool LoadAttempted = false;
        Rendering::ComputePipelineId PipelineId{};
        std::unique_ptr<Rendering::ShaderMeta> Meta;
        Rendering::DescriptorSetLayoutDesc Set0Layout{};
        Rendering::DescriptorSetLayoutDesc Set2Layout{};
        bool HasSet1Bindless = false;
        bool HasSet2TerrainParams = false;
        bool IsPaged = false;
    };

    struct ClipmapBakeKey
    {
        double TerrainX = 0.0;
        double TerrainZ = 0.0;
        double BaseY = 0.0;
        float SizeX = 0.0f;
        float SizeZ = 0.0f;
        float CasterSizeX = 0.0f;
        float CasterSizeZ = 0.0f;
        float HeightScale = 0.0f;
        uint64_t HeightSourceId = 0u;
        uint64_t AtlasCoarseId = 0u;
        uint64_t BaseTexId = 0u;
        uint64_t MinMaxTexId = 0u;
        uint64_t AtlasTableVersion = 0u;
        BakeVariant Variant = BakeVariant::NoBindless;
        bool IsSpherical = false;
        double PlanetCenterX = 0.0;
        double PlanetCenterY = 0.0;
        double PlanetCenterZ = 0.0;
        double TangentPointX = 0.0;
        double TangentPointY = 0.0;
        double TangentPointZ = 0.0;
        float PlanetRadius = 0.0f;
        float ReliefAmplitude = 0.0f;
        float ReliefFrequency = 0.0f;
        uint32_t ReliefOctaves = 0u;

        bool operator==(const ClipmapBakeKey&) const = default;
    };

    struct FrameRequestState
    {
        Rendering::RenderGraph::RGFrameStamp Stamp{};
        bool Active = false;
        GITraceSceneRequest Request{};
    };

    struct ClipmapFrameState
    {
        Rendering::RenderGraph::RGFrameStamp Stamp{};
        bool Present = false;
        Rendering::RenderGraph::RGTexture Base{};
        Rendering::RenderGraph::RGTexture MinMax{};
        uint32_t BakeRectCount = 0u;
        uint32_t DirtyLevelMask = 0u;
    };

    struct WaterFrameState
    {
        Rendering::RenderGraph::RGFrameStamp Stamp{};
        bool Declared = false;
        Rendering::RenderGraph::RGBuffer Buffer{};
        Mathematics::Vector3Int AnchorSector{};
    };

    struct PendingClipmapBake
    {
        uint64_t Serial = 0u;
        std::optional<ClipmapBakeKey> FullKey;
        uint64_t PageChangeSerial = 0u;
    };

    struct WaterSnapshotCache;
    struct ClipmapTerrainInputs;
    struct ClipmapMaterialBindings;
    struct ClipmapPreparedUploads;
    struct ClipmapBakePassData;
    struct ClipmapMinMaxPassData;

    bool IsRequestedForFrame(const Rendering::RenderGraph::RGFrame& frame) const
    {
        return m_Request.Active && m_Request.Stamp.IsFor(frame);
    }
    bool HasTerrainClipmap(const Rendering::RenderGraph::RGFrame& frame) const
    {
        return m_ClipmapFrame.Present && m_ClipmapFrame.Stamp.IsFor(frame);
    }
    bool IsWaterDeclaredForFrame(const Rendering::RenderGraph::RGFrame& frame) const
    {
        return m_WaterFrame.Declared && m_WaterFrame.Stamp.IsFor(frame);
    }
    bool HasWaterPlanes(const Rendering::RenderGraph::RGFrame& frame) const
    {
        return m_WaterBufferAllocated && m_LastWaterPlaneCount > 0u && IsWaterDeclaredForFrame(frame);
    }

    Kernel* EnsureBakeKernel(Rendering::IDevice& device, BakeVariant variant);
    Kernel* EnsureMinMaxKernel(Rendering::IDevice& device);
    static void PatchBakeKernelLayout(Kernel& kernel, uint32_t maxBindless, uint32_t setIndex,
                                      Rendering::DescriptorSetLayoutDesc& layout);
    bool EnsureCommonResources(Rendering::IDevice& device);
    void DestroyOwnedDeviceObjects();
    void SettlePendingBake();
    void ApplyRequestAnchor(const GITraceSceneRequest& request);
    void RequestForFrame(Rendering::RenderGraph::RGFrame& frame, const GITraceSceneRequest& request);
    void ClearSphericalClipmapState(Rendering::RenderGraph::RGFrame& frame);
    void TryDeclareActiveTerrainClipmap(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame);
    static void PopulateClipmapTerrainInputs(const TerrainECS::TerrainRenderFeature& terrainFeature,
                                             const Rendering::RenderGraph::RGFrame& frame,
                                             const TerrainECS::TerrainInstanceInfo& drawn,
                                             const CBTTerrain::PlanarTerrainBounds& bounds,
                                             const TerrainShadowSource& source,
                                             const CBTTerrain::GITerrainClipmapDirtyUV& dirtyUV,
                                             ClipmapTerrainInputs& outInputs);
    void DeclareTerrainClipmap(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                               const ClipmapTerrainInputs& inputs);
    void DeclareWaterPlanes(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame);
    bool ResolveClipmapKernelsAndMaterials(Engine::Renderer::RenderServices& rs, Rendering::IDevice& device,
                                           const ClipmapTerrainInputs& inputs, ClipmapMaterialBindings& outBindings,
                                           BakeVariant& outVariant, bool& outPaged, Kernel*& outBakeKernel,
                                           Kernel*& outMinMaxKernel);
    void ResolveClipmapTerrainParamsRow(Engine::Renderer::RenderServices& rs, const ClipmapTerrainInputs& inputs,
                                        ClipmapMaterialBindings& bindings);
    bool ImportClipmapTextures(Rendering::RenderGraph::RGFrame& frame, Rendering::RenderGraph::RGTexture& outBaseRG,
                               Rendering::RenderGraph::RGTexture& outMinMaxRG, bool& outFreshBase,
                               bool& outFreshMinMax);
    CBTTerrain::GITerrainClipmapDirtyUV CollectPagedDirtyUV(Engine::Renderer::RenderServices& rs,
                                                            const ClipmapTerrainInputs& inputs, bool paged,
                                                            uint64_t& outCurrentPageChangeSerial) const;
    bool PrepareClipmapUploads(Rendering::IDevice& device, Rendering::RenderGraph::RGFrame& frame,
                               const ClipmapTerrainInputs& inputs, const ClipmapMaterialBindings& matBindings,
                               const CBTTerrain::GITerrainClipmapUpdatePlan& plan,
                               Rendering::TextureHandle primaryHeight, bool paged, bool atlas,
                               ClipmapPreparedUploads& outUploads) const;
    uint64_t DeclareClipmapPasses(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                                  const ClipmapTerrainInputs& inputs, const ClipmapMaterialBindings& matBindings,
                                  const Kernel& bakeKernel, const Kernel& minMaxKernel,
                                  Rendering::TextureHandle primaryHeight, bool atlas,
                                  Rendering::RenderGraph::RGTexture baseRG, Rendering::RenderGraph::RGTexture minMaxRG,
                                  ClipmapPreparedUploads&& uploads);
    void RecordClipmapBakePass(Rendering::RenderGraph::RGContext& ctx, const ClipmapBakePassData& data);
    static void RecordClipmapMinMaxPass(Rendering::RenderGraph::RGContext& ctx, const ClipmapMinMaxPassData& data);
    bool SyncOceanWaterSnapshot(Engine::Renderer::RenderServices& rs);
    void BuildWaterPlaneBufferForAnchor(Engine::Renderer::RenderServices& rs, double anchorWorldX, double anchorWorldZ,
                                        bool logOverflowWarning, CBTTerrain::GIWaterPlaneBufferGPU& outBuffer,
                                        uint32_t& outPlaneCount, uint64_t& outContentKey);
    void RebuildWaterPlaneBuffer(Engine::Renderer::RenderServices& rs, bool logOverflowWarning);
    void DeclareReanchoredWaterPlanes(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                                      const Mathematics::Vector3Int& anchorSector, GITraceSceneFrame& out);

    Rendering::IDevice* m_Device = nullptr;

    Kernel m_BakeBindlessKernel;
    Kernel m_BakePagedKernel;
    Kernel m_BakeNoBindlessKernel;
    Kernel m_MinMaxKernel;

    Rendering::SamplerHandle m_HeightSampler{};
    Rendering::SamplerHandle m_ClipmapPointSampler{};

    // Persistent RG textures owned by RGFrame's persistent pool.
    Rendering::TextureHandle m_BaseTexture{};
    Rendering::TextureHandle m_MinMaxTexture{};
    uint64_t m_BaseAllocatedBytes = 0u;
    uint64_t m_MinMaxAllocatedBytes = 0u;

    std::array<CBTTerrain::GITerrainClipmapLevelState, CBTTerrain::kGITerrainClipmapLevels> m_LevelStates{};
    CBTTerrain::GITerrainClipmapGPUParams m_ClipmapGPUParams{};
    CBTTerrain::GITerrainClipmapTangentFrame m_SphericalFrame{};
    bool m_ClipmapIsSpherical = false;
    std::optional<ClipmapBakeKey> m_BakedKey;
    std::optional<PendingClipmapBake> m_PendingBake;
    uint64_t m_NextBakeSerial = 0u;
    uint64_t m_LastPageChangeSerial = 0u;
    std::atomic<uint64_t> m_RecordedBakeSerial{0u};
    FrameRequestState m_Request{};
    ClipmapFrameState m_ClipmapFrame{};
    std::unique_ptr<ClipmapTerrainInputs> m_ClipmapInputsScratch;
    bool m_MissingTerrainRowWarned = false;
    uint32_t m_LastMissingTerrainIndex = 0u;
    bool m_EditedPlanetRefusalWarned = false;
    uint64_t m_LastEditedPlanetEntityBits = 0u;

    // Water plane SSBO state (Ocean snapshot cached behind WaterSnapshotCache to keep Ocean out of this header).
    bool m_WaterBufferAllocated = false;
    bool m_WaterBufferBuilt = false;
    uint32_t m_LastWaterPlaneCount = 0u;
    uint64_t m_WaterContentKey = 0u;
    uint64_t m_OceanSnapshotCopyCount = 0u;
    bool m_LastFallbackPresent = false;
    float m_LastFallbackSurfaceY = 0.0f;
    double m_LastWaterAnchorWorldX = 0.0;
    double m_LastWaterAnchorWorldZ = 0.0;
    std::unique_ptr<WaterSnapshotCache> m_WaterSnapshotCache;
    CBTTerrain::GIWaterSceneInput m_WaterInputScratch{};
    CBTTerrain::GIWaterPlaneBufferGPU m_WaterBuildScratch{};
    CBTTerrain::GIWaterPlaneBufferGPU m_WaterReanchorScratch{};
    bool m_ReanchoredWaterValid = false;
    Mathematics::Vector3Int m_LastReanchoredSector{};
    uint64_t m_LastReanchoredPrimaryKey = 0u;
    uint32_t m_LastReanchoredPlaneCount = 0u;
    uint64_t m_LastReanchoredContentKey = 0u;
    Rendering::RenderGraph::RGFrameStamp m_ReanchoredWaterFrameStamp{};
    Mathematics::Vector3Int m_ReanchoredWaterFrameSector{};
    WaterFrameState m_WaterFrame{};

    // Anchor world origin derived from the requesting GI viewpoint's render-origin sector.
    double m_TraceAnchorWorldX = 0.0;
    double m_TraceAnchorWorldY = 0.0;
    double m_TraceAnchorWorldZ = 0.0;
};

} // namespace GameEngine::CBTTerrainECS
