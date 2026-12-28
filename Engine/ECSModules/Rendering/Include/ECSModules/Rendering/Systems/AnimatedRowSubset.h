#pragma once

#include "ECS/ChangeFilter.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Engine::Renderer
{

/// The renderers that hold a component of ForEachRefreshedEachFrameComponent. A fast-lane run reads a member that a
/// lane marked, whose skeleton, runtime or pose state changed, or that was destroyed; it poses each other animated
/// member from what its last read kept. Every call is serial. A morph weight change marks no read.
class AnimatedRowSubset
{
  public:
    /// What the last read of a member kept: the inputs of the runs that pose it.
    struct Member
    {
        uint32 InstanceIndex = 0;
        uint64 MeshGpuHandleId = 0;
        uint32 SkeletonId = 0;
        uint32 RuntimeId = 0;
        /// The skin palette offset of the row after the read (MeshGPUData::LastSkinPaletteOffset).
        uint32 SkinPaletteOffset = 0;
        /// AnimatorRef::HasComputedPose of the member.
        bool HasComputedPose = false;
    };

    /// A pose uses the kept inputs, a move also reads the transform and row, and a full read checks all inputs.
    enum class VisitKind : uint8 { Pose, Motion, Read };
    struct Visit
    {
        uint32 Position = 0;
        VisitKind Kind = VisitKind::Pose;
    };

    /// Makes the members the renderers of `world` that hold a component of ForEachRefreshedEachFrameComponent, and
    /// marks each for a read at the next run. `entryVersion` is the world's system version sampled before the reads
    /// of the run that rebuilds.
    void Rebuild(ECS::World& world, uint64 entryVersion);

    /// Makes `entity` a member, when it is none, and marks it for a read. The other members keep their positions. It
    /// takes the position of a destroyed member that had the same entity index.
    void Add(ECS::EntityHandle entity);

    bool Contains(ECS::EntityHandle entity) const
    {
        return entity.Index < m_Slots.size() && m_Slots[entity.Index].Entity == entity;
    }
    std::size_t Size() const { return m_Members.size(); }
    bool Empty() const { return m_Members.empty(); }
    ECS::EntityHandle Entity(uint32 position) const { return m_Members[position]; }
    const Member& Kept(uint32 position) const { return m_Kept[position]; }

    /// Marks a member for a read and returns whether it was a member. A full read overrides any motion mark.
    bool MarkForRead(ECS::EntityHandle entity, VisitKind kind = VisitKind::Read);
    /// Marks `entity` for a read at the next run, when it is a member.
    void MarkForNextRun(ECS::EntityHandle entity);

    /// This run's visits in member order: the marked members, the members whose skeleton, runtime or pose state
    /// changed, the animated members to pose and, after a structural change, each animated member that is not valid.
    /// `entryVersion` is the world's system version ahead of the run's reads. The caller can turn a pose into a read.
    std::span<Visit> CollectVisits(ECS::World& world, uint64 entryVersion);

    /// Keeps what a read found for the member at `position`. Without `kept`, the member has no row to pose.
    void Keep(uint32 position, const Member* kept);

  private:
    struct Slot
    {
        ECS::EntityHandle Entity{};
        uint32 Position = 0;
    };

    void Mark(uint32 position, VisitKind kind = VisitKind::Read);
    template <typename C>
    void MarkChangedMembers(ECS::World& world, const ECS::ChangeGate& gate, bool (*keptDiffers)(const Member&, const C&));
    void MarkLostAnimated(ECS::World& world);

    std::vector<ECS::EntityHandle> m_Members; // by position
    std::vector<Member> m_Kept;               // by position
    std::vector<uint8> m_Animated;            // by position: the member is in m_AnimatedPositions
    std::vector<VisitKind> m_Marked;          // by position: Motion and Read are in m_Reads
    std::vector<uint8> m_MarkedForNextRun;    // by position: the member is in m_NextReads
    std::vector<uint32> m_AnimatedPositions;  // sorted
    std::vector<uint32> m_Reads;              // this run's reads, in mark order
    std::vector<uint32> m_NextReads;          // the next run's reads
    std::vector<Visit> m_Visits;
    // By entity index up to the highest member's. A rebuild clears only the slots of the last members.
    std::vector<Slot> m_Slots;
    ECS::ChangeGate m_SkinnedGate;
    ECS::ChangeGate m_SkeletonGate;
    ECS::ChangeGate m_AnimatorGate;
    std::size_t m_StructuralVersion = 0;
};

} // namespace GameEngine::Engine::Renderer
