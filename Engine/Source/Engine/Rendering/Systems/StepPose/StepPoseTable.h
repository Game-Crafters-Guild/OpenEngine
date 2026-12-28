#pragma once

#include "Components/Transform.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECS.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <tuple>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Components
{
struct CharacterController;
struct NavigationAgentState;
struct Parent;
struct PhysicsBody;
} // namespace GameEngine::Components

namespace GameEngine::Engine::Renderer
{

/// The poses before and after the last step of each entity that a simulation step moves, for one world
/// (design "Draw between steps"). The step hooks (World::StepHooks) fill it; StepPoseBlendSystem draws it.
/// It skips every PhysicsBody, CharacterController and NavigationAgentState row: their blends draw them.
class StepPoseTable
{
public:
    /// The table of `world`, or null when the world does not draw between steps.
    static StepPoseTable* Find(ECS::World& world);
    /// Puts a new, empty table into the step hooks of `world` and returns it, or returns null when another
    /// owner holds them (World::SetStepHooks).
    static StepPoseTable* Install(ECS::World& world);
    /// Draws each row at its Transform and empties the table. A table that is empty already leaves the step
    /// hooks of `world`, so the late pass of the frame of the drop still places the rows' children.
    static void Uninstall(ECS::World& world);

    /// Queues a snap (Components::SnapDrawnPose) for the end of the current step. Does nothing outside a step: the
    /// table draws a frame's write at once. Safe on any thread.
    void QueueSnap(ECS::EntityHandle entity);

    /// Once a frame after the frame's last run: ends the rows that did not move in the last step (each is
    /// drawn at its pose after the step, exactly), then draws each moved row between its two poses by the
    /// clock's alpha: a root into its WorldTransform, a child into its drawn local pose (FindDrawnLocal),
    /// which the hierarchy's late pass composes under the parent.
    void DrawFrame(ECS::World& world);

    /// True while `entity` is a moved row: DrawFrame draws it, so the hierarchy does not compose it from its
    /// Transform. The hierarchy never runs beside the step hooks or DrawFrame.
    bool IsMoved(ECS::EntityHandle entity) const;
    bool HasMovedRows() const { return !m_Moved.empty(); }
    /// Calls `visit` with each moved row's entity.
    template <typename Visit>
    void VisitMovedEntities(Visit&& visit) const
    {
        for (const uint32 row : m_Moved)
            visit(m_Entity[row]);
    }
    /// The local pose that the last DrawFrame drew for the moved row `entity`, or null when `entity` is not a
    /// moved row.
    const Components::Transform* FindDrawnLocal(ECS::EntityHandle entity) const;
    /// Each entity with a Parent whose pose the table wrote or drew since the frame's first write. The
    /// hierarchy's late pass composes each one and its subtree in the same frame.
    std::span<const ECS::EntityHandle> GetPlacedChildren() const { return m_PlacedChildren; }

private:
    // The owner's name in the step hooks.
    static constexpr const char* kOwner = "StepPoseBlend";
    static constexpr uint32 kPageShift = 10;
    static constexpr uint32 kPageSize = 1u << kPageShift;
    static constexpr uint32 kPageMask = kPageSize - 1u;

    // The hooks and DrawFrame run on the step driver's thread while no other system runs.
    static void BeginRunHook(ECS::World& world, void* context);
    static void BeginStepHook(ECS::World& world, void* context);
    static void EndStepHook(ECS::World& world, void* context);

    void BeginRun(ECS::World& world);
    // Before the first run of a frame with a step: writes each moved root's WorldTransform from its Transform,
    // so a step reads the simulated pose. Queues the writes for StampWrittenRoots.
    void DrawMovedRootsAtTheirSteps(ECS::World& world);
    void EndStep(ECS::World& world);

    // Visits the tracked entities of the chunks whose Transform a write granted after `gate`.
    template <typename Visit>
    void VisitChanged(ECS::World& world, const ECS::ChangeGate& gate, Visit&& visit);
    // One entity of a chunk that the step `tick` stamped: the rules of the capture.
    void CaptureRow(ECS::World& world, ECS::EntityHandle entity, const Components::Transform& local,
                    const Components::WorldTransform& drawn, ECS::EntityHandle parent, uint64 tick);
    // One entity of a chunk that a frame system stamped: a row whose Transform or parent left the row's
    // record is snapped.
    void SnapFrameWrite(ECS::World& world, ECS::EntityHandle entity, const Components::Transform& local,
                        const Components::WorldTransform& drawn, ECS::EntityHandle parent);
    void ApplyQueuedSnaps(ECS::World& world);
    // Removes up to 1/kEvictAfterSteps of the rows: the rows of entities that are gone, and the rows at rest
    // that no step visited for kEvictAfterSteps steps.
    void Sweep(ECS::World& world, uint64 tick);
    // Draws the moved rows at their Transform and empties the table when the clock started again.
    void DropRowsIfTheClockRestarted(ECS::World& world);
    void DropAllRows(ECS::World& world);

    // Removes the rows of entities that are gone. After a frame with steps, also ends the rows that did not
    // move in the frame's last step.
    void Settle(ECS::World& world, bool frameRanSteps, uint64 lastTick);
    // Draws a row that rests at `local`: a root into `drawn`, queued for StampWrittenRoots; a child is
    // recorded for the late pass, which composes it from its Transform.
    void DrawAtRest(ECS::EntityHandle entity, const Components::Transform& local,
                     const Components::WorldTransform& drawn, ECS::EntityHandle parent);
    // Stamps and feeds the roots that m_StampScratch holds, in one batch each.
    void StampWrittenRoots(ECS::World& world);
    // With `posesHeld`, no step ran and the alpha did not change: only a frame write is drawn.
    void Blend(ECS::World& world, float32 alpha, bool posesHeld);
    // The moved rows [begin, end), on the buffers of `range`. Runs on a worker.
    void BlendRange(ECS::World& world, float32 alpha, bool posesHeld, size_t begin, size_t end, size_t range);
    // Writes `local` under the WorldTransform of `parent` into the WorldTransform of `entity` when the bytes
    // change, and records a child for the late pass. Step driver thread only.
    void DrawAt(ECS::World& world, ECS::EntityHandle entity, const Components::Transform& local,
                ECS::EntityHandle parent);
    // Adds `entity` to the placed children; the first record after a DrawFrame starts the list again.
    void RecordPlacedChild(ECS::EntityHandle entity);

    bool IsMovedRow(uint32 row) const;
    uint32 FindRow(ECS::EntityHandle entity) const;
    uint32* FindSlot(ECS::EntityHandle entity);
    uint32 AddRow(ECS::EntityHandle entity, const Components::Transform& local, ECS::EntityHandle parent,
                  uint64 tick);
    void RemoveRow(uint32 row);
    void AddMoved(uint32 row);
    void RemoveMoved(uint32 row);
    // Sets both poses of `row` to `local` and takes it out of the moved list.
    void RestRow(uint32 row, const Components::Transform& local, ECS::EntityHandle parent, uint64 tick);
    bool HoldsCurrent(uint32 row, const Components::Transform& local) const;

    // SoA columns, one row per tracked entity. Poses are local: a child's pose is relative to its parent.
    // All storage grows only past its capacity and is never given back, so a warm frame asks the heap for nothing.
    std::vector<ECS::EntityHandle> m_Entity;
    std::vector<Mathematics::WorldPosition> m_PreviousPosition;
    std::vector<Mathematics::WorldPosition> m_CurrentPosition;
    std::vector<Mathematics::Matrix3x3> m_PreviousBasis;
    std::vector<Mathematics::Matrix3x3> m_CurrentBasis;
    // The parent at the last capture; invalid for a root.
    std::vector<ECS::EntityHandle> m_Parent;
    // The tick after which Current holds.
    std::vector<uint64> m_CurrentTick;
    // The low 32 bits of the last tick whose capture visited the row.
    std::vector<uint32> m_LastSeenTick;
    // The row's index in m_Moved, or kNotMoved.
    std::vector<uint32> m_MovedSlot;
    // The local pose that the last DrawFrame drew for a moved row.
    std::vector<Components::Transform> m_DrawnLocal;

    // Entity index to row: pages of kPageSize slots, made at the first row in their range and kept.
    std::vector<std::unique_ptr<std::array<uint32, kPageSize>>> m_Pages;
    // The moved list: row indices.
    std::vector<uint32> m_Moved;
    std::vector<ECS::EntityHandle> m_PlacedChildren;
    // True after DrawFrame: the next record starts the list of the next frame.
    bool m_PlacedChildrenComplete = false;
    // BeginRun reads the roots at their steps. Settle reads the moved rows once for itself and the blend.
    std::vector<ECS::EntityHandle> m_BatchEntities;
    std::vector<std::tuple<const Components::Transform*, const Components::WorldTransform*, const Components::Parent*,
                           const Components::PhysicsBody*, const Components::CharacterController*,
                           const Components::NavigationAgentState*>>
        m_SettleReads;
    std::vector<std::tuple<const Components::Transform*, const Components::WorldTransform*, const Components::Parent*>>
        m_StepReads;
    // For each blend range: the entities whose WorldTransform it wrote, and the batch indices of the rows that a
    // frame system moved.
    std::vector<std::vector<ECS::EntityHandle>> m_RangeWritten;
    std::vector<std::vector<uint32>> m_RangeFrameWrites;
    std::vector<ECS::EntityHandle> m_StampScratch;
    std::vector<uint32> m_FrameWrittenScratch;

    std::mutex m_QueuedSnapsMutex;
    std::vector<ECS::EntityHandle> m_QueuedSnaps;
    // True while m_QueuedSnaps holds a snap, so a step with no snap takes no lock.
    std::atomic<bool> m_HasQueuedSnaps = false;
    std::vector<ECS::EntityHandle> m_ApplyingSnaps;

    // Frame writes since the end of the last captured step, and the writes of the current step.
    ECS::ChangeGate m_FrameWriteGate;
    ECS::ChangeGate m_StepGate;
    // The clock's tick at the end of the last captured step. Another tick before the next step means that
    // the clock started again (SimulationClock::Reset or Restore). A Restore to this tick keeps the rows.
    uint64 m_LastTick = 0;
    // The alpha of the last blend: with no step since, an equal alpha draws the same poses.
    float32 m_LastAlpha = -1.0f;
    uint32 m_StepInRun = 0;
    // True between the hooks of a step. The step driver writes it while no system runs.
    bool m_IsInStep = false;
    uint32 m_SweepCursor = 0;
};

} // namespace GameEngine::Engine::Renderer
