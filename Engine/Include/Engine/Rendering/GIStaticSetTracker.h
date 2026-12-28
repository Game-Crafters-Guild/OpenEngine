#pragma once

#include "Engine/Rendering/MaterialRegistryStamp.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/FlatMap.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

class MaterialSystem;

/// Axis-aligned world-space change box in double precision, stamped with its emission frame.
struct GIChangeBox
{
    Mathematics::WorldPosition MinWS{};
    Mathematics::WorldPosition MaxWS{};
    uint64_t FrameIndex = 0;

    static GIChangeBox FromSphere(const Mathematics::WorldPosition& centerWS, float radius, uint64_t frameIndex = 0);
    static GIChangeBox Union(const GIChangeBox& a, const GIChangeBox& b, uint64_t frameIndex = 0);

    bool IntersectsBox(const Mathematics::WorldPosition& boxMinWS, const Mathematics::WorldPosition& boxMaxWS) const;

  private:
    friend class GIStaticSetTracker;
    friend struct GIStaticSetTrackerTestAccess;

    bool ContainsPoint(const Mathematics::WorldPosition& pointWS) const;
    bool IntersectsSegment(const Mathematics::WorldPosition& p0, const Mathematics::WorldPosition& p1) const;
};

/// Strict weak ordering over 3D integer cell coordinates for FlatMap storage.
struct GIGenerationCellLess
{
    bool operator()(const Mathematics::Vector3Int& a, const Mathematics::Vector3Int& b) const noexcept
    {
        if (a.x != b.x)
            return a.x < b.x;
        if (a.y != b.y)
            return a.y < b.y;
        return a.z < b.z;
    }
};

/// Standalone GI static-set classifier, change-box ring, and 32 m streaming generation grid.
/// Driven directly from GPUScene and MaterialSystem; visits O(changed + movers) per steady frame.
class GIStaticSetTracker
{
  public:
    /// Consecutive still frames required before a Mover promotes back to Static.
    static constexpr uint32_t kMoverStillFrames = 30u;
    /// Maximum change boxes recorded in one frame; overflow escalates to the 32 m grid.
    static constexpr uint32_t kMaxChangeBoxesPerFrame = 64u;
    /// Frames a change box remains in the ring before eviction.
    static constexpr uint32_t kChangeBoxRetentionFrames = 256u;
    /// Edge length in meters of one streaming generation-grid cell.
    static constexpr float kGenerationGridCellMeters = 32.0f;
    /// Maximum per-bump cell volume before escalating to the global generation counter.
    static constexpr uint32_t kMaxGenerationCellsPerBump = 512u;
    /// Maximum per-cell entries held in the generation grid before global escalation clears it.
    static constexpr size_t kMaxGenerationGridCells = 4096u;

    enum class Class : uint8_t
    {
        Unknown = 0,
        Static,
        Mover,
        Skinned,
        SubProbeMover,
    };

    /// Advances classification for `frameIndex`; the first call establishes the baseline static set.
    /// Steady frames visit only GPUScene's changed slots and active rigid movers (O(changed + movers)).
    void Update(uint64_t frameIndex, const Rendering::GPUScene& scene, float finestProbeSpacingMeters,
                const MaterialSystem* materials = nullptr);

    /// Resets tracked slot state, retained change boxes, counters, and generation cells.
    void Reset();

    bool HasUpdated() const { return m_HasUpdated; }
    uint64_t LastUpdatedFrameIndex() const { return m_LastUpdatedFrameIndex; }

    /// True when `slotIndex` is a non-skinned dynamic mover (rigid Mover or SubProbeMover).
    bool IsMoverSlot(uint32_t slotIndex) const;

    /// Packed 1-bit-per-GPUScene-slot mask with bit=1 for Mover, SubProbeMover, and Skinned slots.
    std::span<const uint32_t> GetNonStaticBitset() const { return m_NonStaticBitset; }

    /// True when `gpuSceneMaterialIndex` uses MaterialAlphaMode::Mask.
    bool IsFoliageMaterial(uint32_t gpuSceneMaterialIndex) const;

    /// Monotonic epoch bumped whenever any slot's GI TLAS visibility mask category changes.
    uint64_t GetMaskEpoch() const { return m_MaskEpoch; }

    /// True when any retained change box with `FrameIndex > sinceFrame` overlaps `[boxMinWS, boxMaxWS]`.
    bool HasChangeBoxIntersecting(const Mathematics::WorldPosition& boxMinWS,
                                  const Mathematics::WorldPosition& boxMaxWS, uint64_t sinceFrame) const;

    /// Deterministic signature of global and 32 m generation-grid entries overlapping `[boxMinWS, boxMaxWS]`.
    uint64_t ComputeRegionGenerationSignature(const Mathematics::WorldPosition& boxMinWS,
                                              const Mathematics::WorldPosition& boxMaxWS) const;

    size_t RetainedChangeBoxCount() const { return m_ChangeBoxes.size(); }
    std::span<const GIChangeBox> GetRetainedChangeBoxes() const { return m_ChangeBoxes; }
    uint32_t GlobalGeneration() const { return m_GlobalGeneration; }
    const FlatMap<Mathematics::Vector3Int, uint32_t, GIGenerationCellLess>& GetGenerationGrid() const
    {
        return m_GenerationGrid;
    }
    uint32_t StaticInstanceCount() const { return m_StaticCount; }
    uint32_t MoverInstanceCount() const { return m_MoverCount + m_SkinnedCount + m_SubProbeMoverCount; }
    uint32_t FoliageInstanceCount() const { return m_FoliageCount; }

  private:
    friend struct GIStaticSetTrackerTestAccess;

    struct SlotState
    {
        uint64_t LastTransformHash = 0;
        uint64_t LastEmissiveHash = 0;
        uint64_t LastMovedFrame = 0;
        Mathematics::WorldPosition LastCenterWS{};
        float LastRadius = 0.0f;
        uint32_t LastContinuityStamp = 0;
        uint32_t LastVisitSerial = 0;
        uint32_t LastMaterialIndex = 0;
        Class MobilityClass = Class::Unknown;
        bool Live = false;
        bool InActiveMovers = false;
        bool IsFoliage = false;
    };

    Class GetSlotClass(uint32_t slotIndex) const;
    std::vector<GIChangeBox> GetRecentChangeBoxes(uint64_t sinceFrame) const;
    bool SegmentCrossesNewerBox(const Mathematics::WorldPosition& p0, const Mathematics::WorldPosition& p1,
                                uint64_t sinceFrame) const;
    bool PointInsideNewerBox(const Mathematics::WorldPosition& pointWS, uint64_t sinceFrame) const;
    uint32_t GetCellGeneration(const Mathematics::WorldPosition& posWS) const;
    bool IsRegionStale(const Mathematics::WorldPosition& posWS, uint32_t recordedGeneration) const;
    void BumpRegion(const GIChangeBox& boundsWS);
    void OnHeightPageArrived(const GIChangeBox& pageBoundsWS);
    static Mathematics::Vector3Int WorldToGenerationCell(const Mathematics::WorldPosition& posWS);
    static uint32_t CountAffectedProbes(const GIChangeBox& changeBox, const Mathematics::WorldPosition& gridMinWS,
                                        const Mathematics::Vector3& gridSpacing,
                                        const Mathematics::Vector3Int& probeCount);

    void ProcessSlot(uint32_t slotIndex, const Rendering::GPUInstance& inst, const Rendering::GPUScene& scene,
                     uint64_t frameIndex, float subProbeThreshold, bool isInitialBaseline, bool releaseLogOverflowed);
    bool RefreshMaterialMetadata(const MaterialSystem* materials);
    uint64_t EmissiveHashForMaterial(uint32_t gpuSceneMaterialIndex) const;
    void EmitChangeBox(const GIChangeBox& box, uint64_t frameIndex);
    void AddToClassCount(Class mobilityClass);
    void RemoveFromClassCount(Class mobilityClass);
    void ResizeNonStaticBitset(size_t slotCount);
    void SetNonStaticBit(uint32_t slotIndex, bool nonStatic);
    void UpdateSlotFoliage(SlotState& slot, uint32_t materialIndex);
    void AddActiveMover(uint32_t slotIndex);
    void ClearSlot(uint32_t slotIndex, bool emitStaticDepartureBox, bool escalateToGrid, uint64_t frameIndex,
                   const GIChangeBox* overrideDepartureBounds = nullptr);
    void CompactActiveMovers();

    std::vector<SlotState> m_Slots;
    std::vector<uint32_t> m_NonStaticBitset;
    std::vector<uint32_t> m_ActiveMovers;
    std::vector<uint32_t> m_ChangedSlotScratch;
    std::vector<uint32_t> m_ReleasedSlotScratch;
    std::vector<Rendering::GPUInstance> m_ReleasedInstanceScratch;
    std::vector<GIChangeBox> m_ChangeBoxes;
    FlatMap<Mathematics::Vector3Int, uint32_t, GIGenerationCellLess> m_GenerationGrid;
    uint32_t m_GlobalGeneration = 0;

    std::vector<uint64_t> m_EmissiveHashByMaterialSlot;
    std::vector<uint8_t> m_IsFoliageByMaterialSlot;
    MaterialRegistryStamp m_LastMaterialStamp{};
    bool m_HaveMaterialStamp = false;

    uint64_t m_ChangeCursor = 0;
    uint64_t m_ReleaseCursor = 0;
    uint64_t m_LastUpdatedFrameIndex = 0;
    float m_LastFinestProbeSpacingMeters = 0.0f;
    uint32_t m_VisitSerial = 0;
    bool m_HasUpdated = false;

    uint64_t m_MaskEpoch = 0;
    uint64_t m_TotalChangeBoxesEmitted = 0;
    uint32_t m_FrameChangeBoxCount = 0;
    uint64_t m_StreamingGridBumps = 0;
    uint64_t m_FastPathTickCount = 0;
    uint64_t m_UpdateCount = 0;
    uint32_t m_LastTickVisitedSlotCount = 0;

    uint32_t m_StaticCount = 0;
    uint32_t m_MoverCount = 0;
    uint32_t m_SkinnedCount = 0;
    uint32_t m_SubProbeMoverCount = 0;
    uint32_t m_FoliageCount = 0;
};

}  // namespace GameEngine::Engine::Renderer
