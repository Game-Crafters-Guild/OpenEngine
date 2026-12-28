#pragma once

#include "Engine/Rendering/ConfirmTokenPool.h"
#include "Engine/Rendering/DDGISkinnedGeometry.h"
#include "Engine/Rendering/DDGITraceFrame.h"
#include "Engine/Rendering/GIStaticSetTracker.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Handle.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace GameEngine::Rendering
{
class GPUScene;
class IDevice;
struct GPUInstance;
namespace RenderGraph
{
class RGFrame;
}
}  // namespace GameEngine::Rendering

namespace GameEngine::Mathematics
{
struct Matrix4x4;
}

namespace GameEngine::Engine::Renderer
{

class GITerrainBlasRings;
class MaterialSystem;

/// Single engine-level L1 GI trace-scene owner: holds up to kMaxViewpoints anchor-relative TLAS
/// viewpoints over the shared BLAS pool and the per-frame GIStaticSetTracker. Terrain and water
/// trace-scene producers consume this service's viewpoints and anchor sector rather than owning a second one.
class GITraceSceneService final : public IRenderFeature
{
  public:
    static constexpr uint32_t kMaxViewpoints = 2u;

    struct ViewpointTickDesc
    {
        uint32_t ViewpointIndex = 0u;
        Mathematics::Vector3Int AnchorSector{};
        bool AnyBlasBecameReady = false;
        std::span<const Rendering::GPUInstance> Instances{};
        std::span<const DDGISkinnedGeometry::SkinnedTlasRow> SkinnedRows{};
        std::span<const DDGISkinnedGeometry::PendingSkinnedBuild> PendingSkinnedBuilds{};
        std::shared_ptr<std::atomic<bool>> SkinnedConfirmToken{};
        const char* PassName = nullptr;
        const char* TlasDebugName = nullptr;
    };

    GITraceSceneService();
    ~GITraceSceneService() override;
    GITraceSceneService(const GITraceSceneService&) = delete;
    GITraceSceneService& operator=(const GITraceSceneService&) = delete;

    bool Initialize(Rendering::IDevice* device, SceneAccelerationStructureService* sceneAS,
                    Rendering::GPUScene* gpuScene, MaterialSystem* materials);
    bool IsInitialized() const { return m_Device != nullptr && m_GpuScene != nullptr; }

    /// Releases every claimed TLAS channel and immediately destroys all staging and retired buffers.
    void Shutdown();

    /// Resets dead buffer handles, confirmation state, and alias flags after an in-place device rebuild.
    void OnDeviceRebuilt(Rendering::IDevice* device) override;

    /// Alive flag for consumers holding a non-owning pointer across feature teardown.
    std::shared_ptr<std::atomic<bool>> GetAliveToken() const { return m_Alive; }

    /// Sets the finest GI probe spacing in meters for sub-probe classification.
    void SetFinestProbeSpacingMeters(float spacingMeters);

    /// Drains retired staging buffers and advances GIStaticSetTracker while at least one viewpoint is claimed.
    void BeginFrame(float finestProbeSpacingMeters = -1.0f);

    /// Advances GIStaticSetTracker without advancing the staging retire clock (used on claim frames).
    void SyncStaticSetBaseline(float finestProbeSpacingMeters = -1.0f);

    /// Claims a viewpoint TLAS channel (no-op when already claimed).
    bool ClaimViewpoint(uint32_t viewpointIndex, const char* debugName = nullptr);

    /// Releases a viewpoint TLAS channel, retires its staging buffer, and resets trace-frame state.
    void ReleaseViewpoint(uint32_t viewpointIndex);

    bool IsViewpointClaimed(uint32_t viewpointIndex) const;
    bool HasAnyClaimedViewpoint() const;
    bool HasPendingRetiredBuffers() const;

    /// Refreshes the viewpoint TLAS and declares its AS build pass when inputs or anchor sector moved.
    /// Viewpoint 1 aliases Viewpoint 0 when both share an anchor sector; returns true when traceable.
    bool TickViewpoint(Rendering::RenderGraph::RGFrame& frame, ViewpointTickDesc& desc);

    /// Binds an optional terrain BLAS ring source consumed automatically by Viewpoint 0.
    void SetTerrainBlasRings(const GITerrainBlasRings* terrainRings);

    /// Writes a column-major engine Matrix4x4 into a row-major 3x4 TlasInstanceData transform.
    static void WriteTlasTransform3x4(const Mathematics::Matrix4x4& matrix,
                                      Rendering::TlasInstanceData& dst) noexcept;

    Rendering::TlasSlotHandle GetTlasSlot(uint32_t viewpointIndex) const;
    SceneAccelerationStructureService* GetSceneAS() const { return m_SceneAS; }
    const GIStaticSetTracker& StaticSet() const { return m_StaticSet; }

  private:
    friend struct GITraceSceneServiceTestAccess;

    struct RetiredBuffer
    {
        Rendering::BufferHandle Buffer{};
        uint64_t FrameStamp = 0;
    };

    struct ViewpointState
    {
        Mathematics::Vector3Int AnchorSector{};
        bool HasAnchorSector = false;
        DDGITraceFrame TraceFrame{};
        Rendering::TlasSlotHandle TlasSlot{};
        bool Claimed = false;
        bool AliasesPrimary = false;

        Rendering::BufferHandle TlasInstanceStaging{};
        uint64_t StagedInstanceHash = 0;
        std::vector<RetiredBuffer> RetiredInstanceBuffers;

        uint64_t BuiltInstanceHash = 0;
        uint64_t PendingTlasHash = 0;
        uint32_t BuiltInstanceCount = 0;
        bool TlasContentValid = false;
        bool HadSkinnedRows = false;
        bool HadTerrainRows = false;
        uint64_t LastTerrainRowsHash = 0;
        std::shared_ptr<std::atomic<bool>> TlasBuildExecuted;

        bool HaveContentEpoch = false;
        uint64_t LastContentEpoch = 0;
        uint64_t LastBlasAddressEpoch = 0;
        uint64_t LastMaskEpoch = 0;

        bool LoggedInitialBuild = false;
        uint32_t LastLoggedInstanceCount = 0;
        size_t LastLoggedTotalInstanceCount = 0;
        Mathematics::Vector3Int LastLoggedAnchorSector{};
    };

    bool IsViewpointAliasingPrimary(uint32_t viewpointIndex) const;
    const DDGITraceFrame& GetTraceFrame(uint32_t viewpointIndex) const;
    uint32_t GetBuiltInstanceCount(uint32_t viewpointIndex) const;
    bool IsTlasReady(uint32_t viewpointIndex) const;
    Mathematics::Vector3Int GetAnchorSector(uint32_t viewpointIndex) const;
    size_t GetRetiredStagingBufferCount(uint32_t viewpointIndex) const;

    void BuildTlasInstances(std::span<const Rendering::GPUInstance> instances,
                            std::span<const DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows,
                            std::span<const Rendering::TlasInstanceData> extraTerrainRows,
                            const Mathematics::Vector3Int& anchorSector,
                            std::vector<Rendering::TlasInstanceData>& outRows,
                            uint32_t* outTerrainRowCount = nullptr) const;
    void InvalidateViewpointBuildState(ViewpointState& vp);
    void ReleaseViewpointSlot(ViewpointState& vp);
    void RetireViewpointStagingBuffer(ViewpointState& vp);
    void DrainRetiredBuffers(ViewpointState& vp);
    void DestroyViewpointBuffers(ViewpointState& vp);

    Rendering::IDevice* m_Device = nullptr;
    SceneAccelerationStructureService* m_SceneAS = nullptr;
    Rendering::GPUScene* m_GpuScene = nullptr;
    MaterialSystem* m_Materials = nullptr;
    const GITerrainBlasRings* m_TerrainBlasRings = nullptr;
    std::weak_ptr<const std::atomic<bool>> m_TerrainBlasRingsAlive{};

    std::shared_ptr<std::atomic<bool>> m_Alive{std::make_shared<std::atomic<bool>>(true)};
    GIStaticSetTracker m_StaticSet;
    ConfirmTokenPool m_TlasConfirmTokenPool;
    // Reused each tick; grows only when the traced instance count or pending BLAS count rises (scene growth, not steady state).
    std::vector<Rendering::TlasInstanceData> m_TlasRowsScratch;
    std::vector<SceneAccelerationStructureService::PendingBlasBuild> m_PendingBlasBuildsScratch;
    uint64_t m_FrameIndex = 0;
    uint64_t m_RetireClock = 0;
    float m_FinestProbeSpacingMeters = 1.0f;

    std::array<ViewpointState, kMaxViewpoints> m_Viewpoints{};
};

}  // namespace GameEngine::Engine::Renderer
