#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Engine/Rendering/IRenderFeature.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/Color.h"
#include "Types/Types.h"

namespace GameEngine::Components
{
enum class LightType : uint32;
}

namespace GameEngine::Rendering
{
struct ShaderMeta;
}

namespace GameEngine::Engine::Renderer
{

struct ExtractedLight;

/// Tiered 8-cascade 16x16x16 toroidal world light grid with per-world temporal light tracking.
/// Registered as an IRenderFeature via RenderServices::EnsureFeature<GIWorldLightGrid>().
class GIWorldLightGrid final : public IRenderFeature
{
  public:
    enum class Tier : uint8_t
    {
        T3 = 0,
        T2 = 1,
        T1 = 2,
        T0 = 3
    };

    static constexpr uint32_t kGridDim = 16u;
    static constexpr uint32_t kCellsPerCascade = kGridDim * kGridDim * kGridDim;
    static constexpr uint32_t kMaxCascades = 8u;
    static constexpr uint32_t kMaxLightsPerCellCap = 64u;
    static constexpr uint32_t kMaxGridLights = 1024u;
    static constexpr uint32_t kMaxDirectionalIndices = 4u;
    static constexpr uint32_t kInvalidLightType = 0xFFFFFFFFu;

    static constexpr uint32_t kMeanWindowFrames = 16u;
    static constexpr float kStepFactor = 1.7f;
    static constexpr uint32_t kCellResetCooldownFrames = 30u;
    static constexpr uint32_t kMovingLightHoldFrames = 30u;
    static constexpr uint64_t kWorldMaxIdleFrames =
        Rendering::RenderGraph::RGFrame::kPersistentMaxIdleFrames;
    static constexpr float kDefaultBaseCellSize = 1.0f;

    static constexpr uint32_t kLightFlagStepped = 1u;
    static constexpr uint32_t kLightFlagMoving = 2u;
    static constexpr uint32_t kLightFlagTombstone = 4u;
    static constexpr uint32_t kLightFlagEmitterProxy = 8u;

    static constexpr uint32_t kCellCountMask = 0xFFu;
    static constexpr uint32_t kCellFlagMoving = 0x100u;
    static constexpr uint32_t kCellFlagResetThisFrame = 0x200u;
    static constexpr uint32_t kCellFlagOverflowed = 0x400u;

    struct TierConfig
    {
        uint32_t CascadeCount = 8u;
        uint32_t MaxLightsPerCell = 64u;
        float BaseCellSize = kDefaultBaseCellSize;
    };

    /// Exact std140 mirror of Includes/gi_light_grid_common.glsl's GILightGridParamsBlock.
    struct GridParamsGPU
    {
        uint32_t GridConfig[4] = {};
        uint32_t LightCounts[4] = {};
        Mathematics::Vector4 BaseParams = Mathematics::Vector4(kDefaultBaseCellSize, 0.0f, 0.0f, 0.0f);
        int32_t CascadeOrigin[kMaxCascades][4] = {};
        int32_t PrevCascadeOrigin[kMaxCascades][4] = {};
        uint32_t DirectionalIndices[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    };

    /// Exact std430 mirror of Includes/gi_light_grid_common.glsl's GE_GILightTemporal.
    struct LightTemporalGPU
    {
        float MeanIntensity = 0.0f;
        float CurrentIntensity = 0.0f;
        uint32_t LastStepFrame = 0u;
        uint32_t Flags = 0u;
    };

    /// Exact std430 mirror of Includes/gi_light_grid_common.glsl's GE_GILightCullRecord.
    struct LightCullRecordGPU
    {
        Mathematics::Vector4 PosRange = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        Mathematics::Vector4 DirSpotCosOuter = Mathematics::Vector4(0.0f, -1.0f, 0.0f, 1.0f);
        Mathematics::Vector4 ColorMean = Mathematics::Vector4(1.0f, 1.0f, 1.0f, 0.0f);
        uint32_t LightIndex = 0u;
        uint32_t LightType = 0u;
        uint32_t Flags = 0u;
        float RadiusOrDecay = 0.0f;
    };

    /// CPU light description fed to UpdateLightHistory and DeclareBuildPassWithLights.
    struct LightInput
    {
        uint64_t StableKey = 0u;
        uint32_t LightIndex = 0u;
        uint32_t Type = 0u;  // 0=dir, 1=point, 2=spot, 3=emitter proxy, 4=area
        Mathematics::Vector3 PositionWS;
        float Range = 0.0f;
        Mathematics::Vector3 DirectionWS = Mathematics::Vector3(0.0f, -1.0f, 0.0f);
        float SpotCosOuter = 1.0f;
        ColorLinear Color = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
        float Intensity = 0.0f;
        float Radius = 0.0f;
        bool CastsLight = true;
    };

    /// Per-light temporal tracking state maintained across frames by stable key.
    struct LightHistoryState
    {
        float MeanIntensity = 0.0f;
        float CurrentIntensity = 0.0f;
        Mathematics::Vector3 LastPositionWS;
        float LastRange = 0.0f;
        Mathematics::Vector3 LastDirectionWS = Mathematics::Vector3(0.0f, -1.0f, 0.0f);
        float LastSpotCosOuter = 1.0f;
        uint32_t LastType = 0u;
        uint32_t LastStepFrame = 0u;
        uint32_t LastMovedFrame = 0u;
        uint32_t LastSeenFrame = 0u;
        bool SteppedThisFrame = false;
        bool IsMovingLight = false;
        bool TombstoneEmitted = false;
    };

    /// Per-frame GPU bindings produced by DeclareBuildPassWithLights for downstream readers.
    struct FrameBindings
    {
        Rendering::BufferHandle ParamsBuffer;
        uint64_t ParamsOffset = 0u;
        uint64_t ParamsBytes = 0u;
        Rendering::RenderGraph::RGBuffer CellMetaRG;
        uint64_t CellMetaBytes = 0u;
        Rendering::RenderGraph::RGBuffer CellIndicesRG;
        uint64_t CellIndicesBytes = 0u;
        Rendering::BufferHandle TemporalBuffer;
        uint64_t TemporalOffset = 0u;
        uint64_t TemporalBytes = 0u;
        bool Valid = false;
    };

    GIWorldLightGrid();
    ~GIWorldLightGrid() override;

    GIWorldLightGrid(const GIWorldLightGrid&) = delete;
    GIWorldLightGrid& operator=(const GIWorldLightGrid&) = delete;

    bool Initialize(Rendering::IDevice* device);
    bool IsInitialized() const { return m_Device != nullptr; }
    void Shutdown();
    void OnDeviceRebuilt(Rendering::IDevice* device) override;
    void RemoveWorld(uint64_t worldId);
    uint64_t GetTotalGpuBytes() const;

    /// Selects GI light-grid tier from device capabilities (bindless, ray query, array layers, VRAM).
    static Tier SelectTierForCapabilities(const Rendering::RenderingDeviceCapabilities& caps);

    /// Updates history for `worldId` from `lights` and declares GI.LightGridBuild in PassPhase::kEarlySetup.
    FrameBindings DeclareBuildPassWithLights(Rendering::RenderGraph::RGFrame& frame,
                                             std::span<const LightInput> lights,
                                             const Mathematics::Vector3& anchorWS,
                                             uint64_t worldId = 0u);

    /// Maps engine LightType to DDGI light type (0=dir, 1=point/volume, 2=spot, 4=area); returns false for Ambient.
    static bool TryMapAnalyticLightType(Components::LightType type, uint32_t& outDdgiType);
    static uint64_t MakeEmitterStableKey(size_t instanceIndex, uint32_t meshIndex, uint32_t materialIndex);
    static LightInput MakeAnalyticLightInput(const ExtractedLight& in, uint32_t lightIndex);
    static LightInput MakeEmitterLightInput(uint64_t stableKey, uint32_t lightIndex,
                                            const Mathematics::Vector3& centerWS, float radius, float range,
                                            const ColorLinear& radiance);

  private:
    friend struct GIWorldLightGridTestAccess;

    void SetTier(Tier tier);
    Tier GetTier() const { return m_Tier; }
    TierConfig GetConfig() const { return m_Config; }
    static TierConfig ConfigForTier(Tier tier);

    uint64_t GetCellIndicesBytes() const;
    uint64_t GetCellMetaBytes() const;
    uint64_t GetPerWorldGpuBytes() const;

    void UpdateLightHistory(std::span<const LightInput> lights, uint64_t worldId = 0u);
    const LightHistoryState* FindLightHistory(uint64_t stableKey, uint64_t worldId = 0u) const;
    size_t GetTrackedLightCount(uint64_t worldId = 0u) const;
    size_t GetWorldCount() const { return m_Worlds.size(); }
    uint32_t GetFrameIndex(uint64_t worldId = 0u) const;
    std::span<const LightTemporalGPU> GetLastFrameTemporal(uint64_t worldId = 0u) const;
    std::span<const LightCullRecordGPU> GetLastFrameCullRecords(uint64_t worldId = 0u) const;
    std::span<const uint32_t> GetLastFrameDirectionalIndices(uint64_t worldId = 0u) const;
    uint32_t GetLastFrameDirectionalCount(uint64_t worldId = 0u) const;

    static Mathematics::Vector3Int ComputeCascadeOriginCell(const Mathematics::Vector3& anchorWS,
                                                            float cellSize);
    static uint32_t ComputeToroidalCellIndex(uint32_t cascade, const Mathematics::Vector3Int& worldCell);
    struct BuildKernel
    {
        Rendering::ComputePipelineId PipelineId{};
        std::unique_ptr<Rendering::ShaderMeta> Meta;
        Rendering::DescriptorSetLayoutDesc Set0Layout{};
        bool LoadAttempted = false;
    };

    struct WorldState
    {
        uint32_t FrameIndex = 0u;
        uint64_t LastDeclaredTick = 0u;
        FastHashMap<uint64_t, LightHistoryState> History;
        std::vector<LightTemporalGPU> FrameTemporal;
        std::vector<LightCullRecordGPU> FrameCullRecords;
        std::array<uint32_t, kMaxDirectionalIndices> FrameDirectionalIndices{
            0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        uint32_t FrameDirectionalCount = 0u;
        std::array<Mathematics::Vector3Int, kMaxCascades> PrevOriginCell{};
        std::array<bool, kMaxCascades> CascadeValid{};
        std::string CellMetaName;
        std::string CellIndicesName;
        std::string ZeroMetaPassName;
        std::string ZeroIndicesPassName;
    };

    bool LoadBuildKernelIfNeeded();
    WorldState& GetOrCreateWorld(uint64_t worldId);
    const WorldState* FindWorld(uint64_t worldId) const;

    Rendering::IDevice* m_Device = nullptr;
    Tier m_Tier = Tier::T3;
    TierConfig m_Config = ConfigForTier(Tier::T3);
    BuildKernel m_BuildKernel;
    uint64_t m_GlobalTick = 0u;
    FastHashMap<uint64_t, std::unique_ptr<WorldState>> m_Worlds;
};

static_assert(sizeof(GIWorldLightGrid::GridParamsGPU) == 320u,
              "GridParamsGPU must match GILightGridParamsBlock std140 layout");
static_assert(offsetof(GIWorldLightGrid::GridParamsGPU, LightCounts) == 16u);
static_assert(offsetof(GIWorldLightGrid::GridParamsGPU, BaseParams) == 32u);
static_assert(offsetof(GIWorldLightGrid::GridParamsGPU, CascadeOrigin) == 48u);
static_assert(offsetof(GIWorldLightGrid::GridParamsGPU, PrevCascadeOrigin) == 176u);
static_assert(offsetof(GIWorldLightGrid::GridParamsGPU, DirectionalIndices) == 304u);
static_assert(sizeof(GIWorldLightGrid::LightTemporalGPU) == 16u,
              "LightTemporalGPU must match GE_GILightTemporal std430 layout");
static_assert(sizeof(GIWorldLightGrid::LightCullRecordGPU) == 64u,
              "LightCullRecordGPU must match GE_GILightCullRecord std430 layout");
static_assert(offsetof(GIWorldLightGrid::LightCullRecordGPU, LightIndex) == 48u);

}  // namespace GameEngine::Engine::Renderer
