#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Engine/Rendering/GIWorldLightGrid.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGReadbackRing.h"
#include "Types/Color.h"
#include "Types/Types.h"

namespace GameEngine::Rendering
{
struct ShaderMeta;
}

namespace GameEngine::Engine::Renderer
{

class GIStaticSetTracker;
struct GIWorldRadianceCacheTestAccess;

/// L2 World Radiance Cache (56 B/cell 2-SSBO SoA spatial hash, request ring, 2-frame tombstone
/// eviction, origin recenter, static-only split plane, ShadeSurfacePoint, and Sun Mode).
/// Accessed via RenderServices::EnsureFeature<GIWorldRadianceCache>().
class GIWorldRadianceCache final : public IRenderFeature
{
  public:
    enum class Tier : uint8_t
    {
        T3 = 0,
        T2 = 1,
        T1 = 2,
        T0 = 3
    };

    static constexpr uint32_t kBytesPerCellCheck = 4u;
    static constexpr uint32_t kPayloadPlanes = 13u;
    static constexpr uint32_t kBytesPerCellPayload = kPayloadPlanes * sizeof(uint32_t);
    static constexpr uint32_t kBytesPerCell = kBytesPerCellCheck + kBytesPerCellPayload;
    static constexpr uint32_t kBytesPerRequest = 32u;
    static constexpr uint32_t kCounterSlotUints = 32u;
    static constexpr uint32_t kCounterHeaderUints = 64u;
    static constexpr uint32_t kProbeWindow = 8u;
    static constexpr uint32_t kMaxLevel = 12u;
    static constexpr uint32_t kUnreadEvictFrames = 32768u;
    static constexpr uint64_t kWorldMaxIdleFrames =
        Rendering::RenderGraph::RGFrame::kPersistentMaxIdleFrames;
    static constexpr int32_t kRecenterSectorThreshold = 256;
    static constexpr float kBaseCellSizeMeters = 0.25f;
    static constexpr float kSunModeRateThresholdDegPerSec = 0.02f;
    static constexpr float kSunJumpThresholdDeg = 2.0f;
    static constexpr uint32_t kInvalidLightIndex = 0xFFFFFFFFu;
    static constexpr uint64_t kTier3MemoryBudgetBytes = 81ull * 1024ull * 1024ull;

    static constexpr uint32_t kStateSunModeActive = 1u;
    static constexpr uint32_t kStateSunJumped = 2u;
    static constexpr uint32_t kStateUseProbeTerm = 4u;
    static constexpr uint32_t kStateHasMovers = 8u;
    static constexpr uint32_t kStateHasFoliage = 16u;
    static constexpr uint32_t kStateEnableSplitTest = 32u;
    static constexpr uint32_t kStateHasNonStaticMask = 64u;

    struct TierConfig
    {
        uint32_t Capacity = 1u << 20u;
        uint32_t MaxRequests = 4096u;
        uint32_t StillUpdateBudget = 20000u;
        uint32_t SunModeUpdateBudget = 40000u;
        uint32_t SplitBudget = 2000u;
        float BaseCellSize = kBaseCellSizeMeters;
    };

    /// Exact std140 mirror of Includes/gi_cache_common.glsl's GICacheParamsBlock.
    struct ParamsGPU
    {
        uint32_t Config[4] = {};
        uint32_t Budgets[4] = {};
        uint32_t WorklistOffsets[4] = {};
        uint32_t WorklistCaps[4] = {};
        uint32_t QueueMeta[4] = {};
        uint32_t StateFlags[4] = {};
        int32_t OriginSector[4] = {0, 0, 0, -1};
        int32_t AnchorSector[4] = {};
        int32_t PrevAnchorSector[4] = {};
        int32_t SectorDelta[4] = {};
        Mathematics::Vector4 AnchorLocal = Mathematics::Vector4(0.0f, 0.0f, 0.0f, kBaseCellSizeMeters);
        Mathematics::Vector4 SunDirWS = Mathematics::Vector4(0.0f, -1.0f, 0.0f, 0.0f);
        Mathematics::Vector4 SunRadiance = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 32.0f);
        Mathematics::Vector4 ShadeParams = Mathematics::Vector4(0.005f, 1.0f, 100.0f, 1.0f);
        uint32_t Misc[4] = {};
    };

    /// Exact std430 mirror of Includes/gi_cache_common.glsl's GE_GICacheRequest (32 B).
    /// PosAndNormalBody.w packs octahedral normal (24b) + bodyId (8-bit rigid-body frame index
    /// reserved for per-body local-frame cell keys; 0 = world static frame).
    struct CacheRequestGPU
    {
        Mathematics::Vector4 PosAndNormalBody = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        uint32_t Meta[4] = {};
    };

    /// CPU telemetry snapshot decoded from the last completed GPU counter readback.
    struct TelemetrySnapshot
    {
        uint32_t LiveCells = 0u;
        uint32_t PendingSplits = 0u;
        uint32_t SiblingCount = 0u;
        uint32_t PendingResets = 0u;
        uint32_t RecentReadCells = 0u;
        uint32_t TombstonesMarked = 0u;
        uint32_t TombstonesFreed = 0u;
        uint32_t FullUpdates = 0u;
        uint32_t SunOnlyUpdates = 0u;
        /// Nominal ray budget (4 rays per full update, 1 ray per sun-only update).
        uint32_t RaysTraced = 0u;
        uint32_t SplitsTested = 0u;
        uint32_t SplitsFound = 0u;
        uint32_t LateSplitResets = 0u;
        uint32_t RecenterPreserved = 0u;
        uint32_t RecenterEvicted = 0u;
        uint32_t RequestsIngested = 0u;
        uint32_t RequestsInserted = 0u;
        uint32_t FailedInserts = 0u;
        float LoadFactor = 0.0f;
        float UpdatePeriodFrames = 0.0f;
    };

    /// Per-frame GPU bindings produced by DeclarePreTracePasses and consumed by DDGI.TraceHW and
    /// DeclarePostTracePasses.
    struct FrameBindings
    {
        Rendering::BufferHandle ParamsBuffer{};
        uint64_t ParamsOffset = 0u;
        uint64_t ParamsBytes = 0u;
        Rendering::RenderGraph::RGBuffer CheckRG{};
        uint64_t CheckBytes = 0u;
        Rendering::RenderGraph::RGBuffer PayloadRG{};
        uint64_t PayloadBytes = 0u;
        Rendering::RenderGraph::RGBuffer RequestsRG{};
        uint64_t RequestsBytes = 0u;
        Rendering::RenderGraph::RGBuffer WorklistsRG{};
        uint64_t WorklistsBytes = 0u;
        Rendering::BufferHandle ChangeBoxesBuffer{};
        uint64_t ChangeBoxesOffset = 0u;
        uint64_t ChangeBoxesBytes = 0u;
        Rendering::BufferHandle GenCellsBuffer{};
        uint64_t GenCellsOffset = 0u;
        uint64_t GenCellsBytes = 0u;
        Rendering::BufferHandle NonStaticMaskBuffer{};
        uint64_t NonStaticMaskOffset = 0u;
        uint64_t NonStaticMaskBytes = 0u;
        Rendering::BufferHandle MaterialParamsBuffer{};
        uint64_t MaterialParamsOffset = 0u;
        uint64_t MaterialParamsSize = 0u;
        Rendering::BufferHandle MapTableBuffer{};
        uint64_t MapTableOffset = 0u;
        uint64_t MapTableBytes = 0u;
        Rendering::RenderGraph::RGBuffer MapTableRG{};
        bool UseExternalAtlas = false;
        Rendering::TextureHandle MapAtlasTexture{};
        Rendering::RenderGraph::RGTexture MapAtlasRG{};
        Rendering::RenderGraph::RGTexture FallbackAtlasRG{};
        Rendering::SamplerHandle MapAtlasSampler{};
        Rendering::RenderGraph::RGFrameStamp ForFrame{};
        uint64_t WorldId = 0u;
        uint32_t FrameIndex = 0u;
        uint32_t CounterSlotCur = 0u;
        uint32_t ShadeBudget = 0u;
        uint32_t SplitBudget = 0u;
        bool Valid = false;
        bool RecenteredThisFrame = false;
        bool SunModeActive = false;
        bool SunJumpedThisFrame = false;

        bool IsValidFor(const Rendering::RenderGraph::RGFrame& frame) const
        {
            return Valid && ForFrame.IsFor(frame);
        }
    };

    struct PreTraceInputs
    {
        uint64_t WorldId = 0u;
        Mathematics::Vector3Int AnchorSector{};
        Mathematics::Vector3 AnchorLocal{};
        Mathematics::Vector3 SunDirectionWS = Mathematics::Vector3(0.0f, -1.0f, 0.0f);
        ColorLinear SunRadiance = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
        uint32_t PrimarySunLightIndex = kInvalidLightIndex;
        float DeltaTimeSeconds = 1.0f / 60.0f;
        float SunAngularSpeedOverrideDegPerSec = -1.0f;
        float TraceBiasWS = 0.005f;
        float SkyScale = 1.0f;
        float RadianceClamp = 100.0f;
        float BounceIntensity = 1.0f;
        uint32_t TotalLightCount = 0u;
        uint32_t InstanceCount = 0u;
        bool UseProbeTerm = true;
        bool EnableSplitTest = true;
        bool HasMovers = false;
        bool HasFoliage = false;
        const GIStaticSetTracker* StaticSet = nullptr;
        Rendering::BufferHandle MaterialParamsBuffer{};
        uint64_t MaterialParamsOffset = 0u;
        uint64_t MaterialParamsSize = 0u;
        Rendering::BufferHandle MapTableBuffer{};
        uint64_t MapTableBytes = 0u;
        Rendering::TextureHandle MapAtlasTexture{};
        Rendering::SamplerHandle MapAtlasSampler{};
        Rendering::RenderGraph::RGTexture MapAtlasRG{};
        Rendering::RenderGraph::RGBuffer MapTableRG{};
    };

    struct PostTraceInputs
    {
        Rendering::TlasSlotHandle TlasSlot{};
        Rendering::RenderGraph::RGAccelerationStructure TlasRG{};
        Rendering::BufferHandle GpuInstanceBuffer{};
        uint64_t GpuInstanceBytes = 0u;
        Rendering::RenderGraph::RGBuffer GpuInstancesRG{};
        Rendering::BufferHandle MeshGeomBuffer{};
        uint64_t MeshGeomBytes = 0u;
        Rendering::BufferHandle LightBuffer{};
        uint64_t LightOffset = 0u;
        uint64_t LightBytes = 0u;
        GIWorldLightGrid::FrameBindings LightGrid{};
        Rendering::BufferHandle DdgiParamsBuffer{};
        uint64_t DdgiParamsOffset = 0u;
        uint64_t DdgiParamsBytes = 0u;
        Rendering::BufferHandle ProbeStateBuffer{};
        uint64_t ProbeStateOffset = 0u;
        uint64_t ProbeStateBytes = 0u;
        Rendering::RenderGraph::RGBuffer ProbeStateRG{};
        Rendering::TextureHandle PrevIrradianceAtlas{};
        Rendering::TextureHandle PrevDepthAtlas{};
        Rendering::SamplerHandle AtlasSampler{};
        Rendering::RenderGraph::RGTexture PrevIrradianceRG{};
        Rendering::RenderGraph::RGTexture PrevDepthRG{};
        Rendering::BufferHandle DdgiFineParamsBuffer{};
        uint64_t DdgiFineParamsOffset = 0u;
        uint64_t DdgiFineParamsBytes = 0u;
        Rendering::BufferHandle ProbeStateFineBuffer{};
        uint64_t ProbeStateFineOffset = 0u;
        uint64_t ProbeStateFineBytes = 0u;
        Rendering::RenderGraph::RGBuffer ProbeStateFineRG{};
        Rendering::TextureHandle PrevIrradianceAtlasFine{};
        Rendering::TextureHandle PrevDepthAtlasFine{};
        Rendering::RenderGraph::RGTexture PrevIrradianceFineRG{};
        Rendering::RenderGraph::RGTexture PrevDepthFineRG{};
        Rendering::TextureHandle SkyIrradiance{};
        Rendering::SamplerHandle SkySampler{};
        Rendering::RenderGraph::RGTexture SkyIrradianceRG{};
    };

    GIWorldRadianceCache();
    ~GIWorldRadianceCache() override;

    GIWorldRadianceCache(const GIWorldRadianceCache&) = delete;
    GIWorldRadianceCache& operator=(const GIWorldRadianceCache&) = delete;

    bool Initialize(Rendering::IDevice* device);
    bool IsInitialized() const { return m_Device != nullptr; }
    void Shutdown();
    void OnDeviceRebuilt(Rendering::IDevice* device) override;
    void OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                            const Rendering::IDevice::GpuSyncToken& token) override;
    void OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame) override;
    void RemoveWorld(uint64_t worldId);

    static bool IsEnabled() noexcept;
    static void SetEnabled(bool enabled) noexcept;
    static const char* TierName(Tier tier) noexcept;

    Tier GetTier() const { return m_Tier; }
    TierConfig GetConfig() const { return m_Config; }
    uint64_t GetPerWorldGpuBytes() const;
    uint64_t GetTotalGpuBytes() const;
    TelemetrySnapshot GetTelemetry(uint64_t worldId = 0u) const;

    /// Declares conditional GI.CacheRecenter and GI.CacheIngestRequests ahead of DDGI.TraceHW.
    FrameBindings DeclarePreTracePasses(Rendering::RenderGraph::RGFrame& frame,
                                        const PreTraceInputs& inputs);

    /// Declares non-concurrent GI.CacheEvict, GI.CacheSplit, GI.CacheShade, and telemetry readback
    /// after DDGI.TraceHW.
    void DeclarePostTracePasses(Rendering::RenderGraph::RGFrame& frame, const FrameBindings& bindings,
                                const PostTraceInputs& inputs);

  private:
    friend struct GIWorldRadianceCacheTestAccess;

    /// Exact std430 mirror of Includes/gi_cache_common.glsl's GE_GIChangeBox (32 B).
    struct ChangeBoxGPU
    {
        Mathematics::Vector4 MinAndStamp = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        Mathematics::Vector4 MaxAndPad = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 0.0f);
    };

    /// Exact std430 mirror of Includes/gi_cache_common.glsl's GE_GIGenerationCell (16 B).
    struct GenerationCellGPU
    {
        int32_t CellX = 0;
        int32_t CellY = 0;
        int32_t CellZ = 0;
        uint32_t Generation = 0u;
    };

    static constexpr uint32_t kShadeStagingRecordBytes = 32u;
    static_assert(sizeof(ChangeBoxGPU) == 32u, "ChangeBoxGPU must match GE_GIChangeBox 32-byte layout");
    static_assert(sizeof(GenerationCellGPU) == 16u,
                  "GenerationCellGPU must match GE_GIGenerationCell 16-byte layout");

    struct ComputeKernel
    {
        Rendering::ComputePipelineId PipelineId{};
        std::unique_ptr<Rendering::ShaderMeta> Meta;
        Rendering::DescriptorSetLayoutDesc Set0Layout{};
        bool LoadAttempted = false;
    };

    struct TelemetryPayload
    {
        uint32_t Capacity = 0u;
        uint32_t ShadeBudget = 0u;
    };

    struct WorklistLayout
    {
        uint32_t P0Offset = 0u;
        uint32_t P1Offset = 0u;
        uint32_t P2Offset = 0u;
        uint32_t P3Offset = 0u;
        uint32_t SplitOffset = 0u;
        uint32_t P0Cap = 0u;
        uint32_t P1Cap = 0u;
        uint32_t P2Cap = 0u;
        uint32_t P3Cap = 0u;
        uint32_t TotalUints = 0u;
    };

    struct WorldState
    {
        uint32_t FrameIndex = 0u;
        uint32_t TickCounter = 0u;
        uint64_t LastTrackerFrame = 0u;
        uint32_t TrackerWorldFrame = 0u;
        bool HasLastTrackerFrame = false;
        uint64_t LastDeclaredTick = 0u;
        uint32_t ScanCursor = 0u;
        Mathematics::Vector3Int OriginSector{};
        bool HasOriginSector = false;
        Mathematics::Vector3Int PrevAnchorSector{};
        bool HasPrevAnchorSector = false;
        Mathematics::Vector3 PrevSunDirWS = Mathematics::Vector3(0.0f, -1.0f, 0.0f);
        bool HasPrevSunDir = false;
        uint32_t LevelBias = 0u;
        uint64_t ContentEpoch = 0u;
        uint64_t TelemetryRingBytes = 0u;
        TelemetrySnapshot Telemetry{};
        Rendering::RenderGraph::RGReadbackRing<TelemetryPayload> TelemetryRing;
        std::shared_ptr<std::atomic<bool>> ShadeExecuted = std::make_shared<std::atomic<bool>>(false);

        std::string CheckName;
        std::string PayloadName;
        std::string RequestsName;
        std::string WorklistsName;
        std::string ZeroCheckPassName;
        std::string ZeroPayloadPassName;
        std::string ZeroRequestsPassName;
        std::string ZeroWorklistsPassName;
        std::string TelemetryRingName;
    };

    void SetTier(Tier tier);
    static Tier SelectTierForCapabilities(const Rendering::RenderingDeviceCapabilities& caps);
    static TierConfig ConfigForTier(Tier tier);
    static float ComputeBounceCap(float sunAngularSpeedDegPerSec);

    uint64_t GetCheckBytes() const;
    uint64_t GetPayloadBytes() const;
    uint64_t GetRequestBufferBytes() const;
    uint64_t GetWorklistBytes() const;

    size_t GetWorldCount() const { return m_Worlds.size(); }
    uint32_t GetFrameIndex(uint64_t worldId = 0u) const;
    Mathematics::Vector3Int GetOriginSector(uint64_t worldId = 0u) const;

    WorklistLayout ComputeWorklistLayout() const;
    bool LoadKernelIfNeeded(ComputeKernel& kernel, const char* pkgPath, const char* debugName);
    bool EnsureKernelsLoaded();
    WorldState& GetOrCreateWorld(uint64_t worldId);
    const WorldState* FindWorld(uint64_t worldId) const;
    void PruneIdleWorlds();
    void ReadbackTelemetry(WorldState& world);

    Rendering::IDevice* m_Device = nullptr;
    Tier m_Tier = Tier::T3;
    TierConfig m_Config = ConfigForTier(Tier::T3);
    ComputeKernel m_RecenterKernel;
    ComputeKernel m_RequestsKernel;
    ComputeKernel m_EvictKernel;
    ComputeKernel m_SplitKernel;
    ComputeKernel m_ShadeKernel;
    ComputeKernel m_CommitKernel;
    Rendering::SamplerHandle m_FallbackSampler{};
    uint64_t m_GlobalTick = 0u;
    uint64_t m_NextContentEpoch = 1u;
    bool m_WarnedGenCellOverflow = false;
    std::vector<ChangeBoxGPU> m_ChangeBoxesScratch;
    std::vector<GenerationCellGPU> m_GenCellsScratch;
    FastHashMap<uint64_t, std::unique_ptr<WorldState>> m_Worlds;
};

static_assert(GIWorldRadianceCache::kBytesPerCell == 56u, "L2 radiance cache cell must be 56 bytes");
static_assert(sizeof(GIWorldRadianceCache::ParamsGPU) == 240u,
              "ParamsGPU must match GICacheParamsBlock std140 layout");
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, OriginSector) == 96u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, AnchorSector) == 112u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, PrevAnchorSector) == 128u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, SectorDelta) == 144u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, AnchorLocal) == 160u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, SunDirWS) == 176u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, SunRadiance) == 192u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, ShadeParams) == 208u);
static_assert(offsetof(GIWorldRadianceCache::ParamsGPU, Misc) == 224u);
static_assert(sizeof(GIWorldRadianceCache::CacheRequestGPU) == 32u,
              "CacheRequestGPU must match GE_GICacheRequest 32-byte layout");

}  // namespace GameEngine::Engine::Renderer
