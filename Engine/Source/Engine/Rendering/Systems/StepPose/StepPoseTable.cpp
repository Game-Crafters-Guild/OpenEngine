#include "Engine/Rendering/Systems/StepPose/StepPoseTable.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Geometry.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>

namespace GameEngine::Engine::Renderer
{

using Components::Parent;
using Components::Transform;
using Components::WorldTransform;

namespace
{

constexpr uint32 kNoRow = 0xFFFF'FFFFu;
constexpr uint32 kNotMoved = 0xFFFF'FFFFu;
// A row at rest that no step visits for this many steps leaves the table.
constexpr uint32 kEvictAfterSteps = 600;
// Under this dot product of the two rotations the blend takes Slerp; else a normalized lerp.
constexpr float32 kSlerpBelowDot = 0.95f;
// A basis whose column cosines are above this is sheared, and the blend takes its pose after the step.
constexpr float64 kShearLimit = 1.0e-4;
// Moved rows of one blend range: one job and one dirty-feed batch.
constexpr size_t kRowsPerRange = 512;

bool SamePose(const Mathematics::WorldPosition& positionA, const Mathematics::Matrix3x3& basisA,
              const Mathematics::WorldPosition& positionB, const Mathematics::Matrix3x3& basisB)
{
    return std::memcmp(&positionA, &positionB, sizeof(Mathematics::WorldPosition)) == 0 &&
           std::memcmp(&basisA, &basisB, sizeof(Mathematics::Matrix3x3)) == 0;
}

// True for a rotation times a positive scale: no mirror and no shear.
bool IsRotationTimesPositiveScale(const Mathematics::Matrix3x3& basis)
{
    const glm::dmat3 columns(basis.GetGLM());
    if (glm::determinant(columns) <= 0.0)
        return false;
    for (int column = 0; column < 3; ++column)
    {
        const int next = (column + 1) % 3;
        if (std::abs(glm::dot(columns[column], columns[next])) >
            kShearLimit * glm::length(columns[column]) * glm::length(columns[next]))
            return false;
    }
    return true;
}

// The basis a fraction `alpha` of the way from `previous` to `current`: the rotation on the shortest arc and
// the scale by lerp. A basis that is not a rotation times a positive scale gives `current`.
Mathematics::Matrix3x3 BlendBasis(const Mathematics::Matrix3x3& previous, const Mathematics::Matrix3x3& current,
                                  float32 alpha)
{
    if (std::memcmp(&previous, &current, sizeof(Mathematics::Matrix3x3)) == 0 ||
        !IsRotationTimesPositiveScale(previous) || !IsRotationTimesPositiveScale(current))
        return current;
    Transform from;
    from.Basis = previous;
    Transform to;
    to.Basis = current;
    const glm::quat a = from.GetRotation().GetGLM();
    glm::quat b = to.GetRotation().GetGLM();
    float32 dot = glm::dot(a, b);
    if (dot < 0.0f)
    {
        b = -b;
        dot = -dot;
    }
    const Mathematics::Quaternion rotation = dot < kSlerpBelowDot
                                                 ? Mathematics::Quaternion::Slerp(a, b, alpha)
                                                 : Mathematics::Quaternion(glm::normalize(a * (1.0f - alpha) + b * alpha));
    const Vector3 scale = Mathematics::Lerp(from.GetScale(), to.GetScale(), alpha);
    return Transform::FromTRS({}, rotation, scale).Basis;
}

// The world pose of `local` under the pose `parent`, or `local` itself for a root.
WorldTransform ComposeUnder(const WorldTransform* parent, const Transform& local)
{
    WorldTransform pose{};
    if (!parent)
    {
        pose.Position = local.Position;
        pose.Basis = local.Basis;
        return pose;
    }
    Components::ComposeWorldPose(*parent, local, pose);
    return pose;
}

ECS::EntityHandle ParentOf(ECS::World& world, ECS::EntityHandle entity)
{
    const Parent* parent = world.GetComponent<Parent>(entity);
    return parent ? parent->Entity : ECS::EntityHandle{};
}

// True for an entity whose WorldTransform a snap must not write, because physics takes a new one as a move. An agent
// gets the write, also with a body: it tells navigation of the move (NavigationAgentState::DrawnPosition).
bool IsPlacedByPhysicsAlone(const ECS::World& world, ECS::EntityHandle entity)
{
    return (world.HasComponent<Components::PhysicsBody>(entity) ||
            world.HasComponent<Components::CharacterController>(entity)) &&
           !world.HasComponent<Components::NavigationAgentState>(entity);
}

// True while the clock draws between steps; the hooks do nothing while it does not.
bool DrawsBetweenSteps(const ECS::World& world)
{
    return world.GetSimulationClock().GetDrawBetweenSteps();
}

} // namespace

StepPoseTable* StepPoseTable::Find(ECS::World& world)
{
    const ECS::World::StepHooks& hooks = world.GetStepHooks();
    return hooks.EndStep == &EndStepHook ? static_cast<StepPoseTable*>(hooks.Context.get()) : nullptr;
}

StepPoseTable* StepPoseTable::Install(ECS::World& world)
{
    auto table = std::make_shared<StepPoseTable>();
    StepPoseTable* installed = table.get();
    installed->m_LastTick = world.GetSimulationClock().GetTick();
    installed->m_FrameWriteGate.LastRunVersion = world.GetGlobalSystemVersion();
    return world.SetStepHooks({std::move(table), &BeginRunHook, &BeginStepHook, &EndStepHook, kOwner}) ? installed
                                                                                                      : nullptr;
}

void StepPoseTable::Uninstall(ECS::World& world)
{
    StepPoseTable* table = Find(world);
    if (!table)
        return;
    if (!table->m_Entity.empty())
    {
        table->DropAllRows(world);
        table->m_PlacedChildrenComplete = true;
        return;
    }
    world.SetStepHooks({});
}

void StepPoseTable::QueueSnap(ECS::EntityHandle entity)
{
    if (!m_IsInStep)
        return;
    std::lock_guard lock(m_QueuedSnapsMutex);
    m_QueuedSnaps.push_back(entity);
    m_HasQueuedSnaps.store(true, std::memory_order_release);
}

void StepPoseTable::BeginRunHook(ECS::World& world, void* context)
{
    auto* table = static_cast<StepPoseTable*>(context);
    if (DrawsBetweenSteps(world))
    {
        table->BeginRun(world);
        return;
    }
    // The frame that turns the dial off keeps the table until its blend: its steps read each moved root at its
    // Transform too.
    if (table->m_Moved.empty() || world.GetSimulationClock().GetStepInFrame() != 0)
        return;
    table->m_StampScratch.clear();
    table->DrawMovedRootsAtTheirSteps(world);
    table->StampWrittenRoots(world);
}

void StepPoseTable::BeginStepHook(ECS::World& world, void* context)
{
    if (!DrawsBetweenSteps(world))
        return;
    auto* table = static_cast<StepPoseTable*>(context);
    table->m_StepGate.LastRunVersion = world.GetGlobalSystemVersion();
    ++table->m_StepInRun;
    table->m_IsInStep = true;
}

void StepPoseTable::EndStepHook(ECS::World& world, void* context)
{
    auto* table = static_cast<StepPoseTable*>(context);
    table->m_IsInStep = false;
    if (DrawsBetweenSteps(world))
        table->EndStep(world);
}

void StepPoseTable::BeginRun(ECS::World& world)
{
    m_StepInRun = 0;
    DropRowsIfTheClockRestarted(world);
    if (m_Entity.empty())
        return;
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    m_StampScratch.clear();
    VisitChanged(world, m_FrameWriteGate,
                 [this, &world](ECS::EntityHandle entity, const Transform& local, const WorldTransform& drawn,
                                ECS::EntityHandle parent) { SnapFrameWrite(world, entity, local, drawn, parent); });
    if (world.GetSimulationClock().GetStepInFrame() == 0)
        DrawMovedRootsAtTheirSteps(world);
    StampWrittenRoots(world);
    m_FrameWriteGate.LastRunVersion = entryVersion;
}

void StepPoseTable::DrawMovedRootsAtTheirSteps(ECS::World& world)
{
    // One batch read under the world's shared lock reads every moved row. The hierarchy places a moved child row.
    m_BatchEntities.clear();
    for (const uint32 row : m_Moved)
        m_BatchEntities.push_back(m_Entity[row]);
    m_StepReads.resize(m_BatchEntities.size());
    world.GetComponentsBatch<Transform, WorldTransform, Parent>(m_BatchEntities, std::span{m_StepReads});
    for (size_t index = 0; index < m_BatchEntities.size(); ++index)
    {
        const auto [local, drawn, parent] = m_StepReads[index];
        if (local && drawn && !(parent && parent->Entity.IsValid()))
            DrawAtRest(m_BatchEntities[index], *local, *drawn, {});
    }
}

void StepPoseTable::EndStep(ECS::World& world)
{
    const uint64 tick = world.GetSimulationClock().GetTick();
    ApplyQueuedSnaps(world);
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    VisitChanged(world, m_StepGate,
                 [this, &world, tick](ECS::EntityHandle entity, const Transform& local, const WorldTransform& drawn,
                                      ECS::EntityHandle parent) { CaptureRow(world, entity, local, drawn, parent, tick); });
    Sweep(world, tick);
    m_LastTick = tick;
    m_FrameWriteGate.LastRunVersion = entryVersion;
}

template <typename Visit>
void StepPoseTable::VisitChanged(ECS::World& world, const ECS::ChangeGate& gate, Visit&& visit)
{
    using namespace GameEngine::ECS;
    auto query = world.Query<Read<Transform>, Read<WorldTransform>, Optional<Parent>>();
    query.IncludeDisabled();
    query.Without<Components::PhysicsBody, Components::CharacterController, Components::NavigationAgentState>();
    query.Changed<Transform>(gate);
    query.BatchEach(
        [&visit](const EntityHandle* entities, const Transform* locals, const WorldTransform* drawn,
                 const Parent* parents, std::size_t count)
        {
            for (std::size_t row = 0; row < count; ++row)
                visit(entities[row], locals[row], drawn[row], parents ? parents[row].Entity : EntityHandle{});
        });
}

void StepPoseTable::CaptureRow(ECS::World& world, ECS::EntityHandle entity, const Transform& local,
                               const WorldTransform& drawn, ECS::EntityHandle parent, uint64 tick)
{
    uint32 row = FindRow(entity);
    if (row == kNoRow)
    {
        row = AddRow(entity, local, parent, tick);
        // A placed root that a run's first step moves blends from the pose drawn before the steps.
        const bool placedRoot = !parent.IsValid() && drawn.Version != 0u && m_StepInRun == 1;
        if (placedRoot && !SamePose(drawn.Position, drawn.Basis, local.Position, local.Basis))
        {
            m_PreviousPosition[row] = drawn.Position;
            m_PreviousBasis[row] = drawn.Basis;
            AddMoved(row);
        }
        return;
    }
    m_LastSeenTick[row] = static_cast<uint32>(tick);
    if (m_Parent[row] != parent)
    {
        RestRow(row, local, parent, tick);
        DrawAt(world, entity, local, parent);
        return;
    }
    if (HoldsCurrent(row, local))
        return;
    // A second run that steps the same tick again moves Current only, so each row keeps one pose before
    // and one pose after the frame's last step.
    if (m_CurrentTick[row] < tick)
    {
        m_PreviousPosition[row] = m_CurrentPosition[row];
        m_PreviousBasis[row] = m_CurrentBasis[row];
        m_CurrentTick[row] = tick;
        AddMoved(row);
    }
    m_CurrentPosition[row] = local.Position;
    m_CurrentBasis[row] = local.Basis;
}

void StepPoseTable::SnapFrameWrite(ECS::World& world, ECS::EntityHandle entity, const Transform& local,
                                   const WorldTransform& drawn, ECS::EntityHandle parent)
{
    const uint32 row = FindRow(entity);
    if (row == kNoRow || (HoldsCurrent(row, local) && m_Parent[row] == parent))
        return;
    RestRow(row, local, parent, world.GetSimulationClock().GetTick());
    // A child's steps read the pose composed under its parent now; a root is written in place.
    if (parent.IsValid())
        DrawAt(world, entity, local, parent);
    else
        DrawAtRest(entity, local, drawn, parent);
}

void StepPoseTable::ApplyQueuedSnaps(ECS::World& world)
{
    // No system runs now, so no snap can be queued between this test and the swap.
    if (!m_HasQueuedSnaps.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard lock(m_QueuedSnapsMutex);
        m_ApplyingSnaps.swap(m_QueuedSnaps);
        m_HasQueuedSnaps.store(false, std::memory_order_relaxed);
    }
    const uint64 tick = world.GetSimulationClock().GetTick();
    for (const ECS::EntityHandle entity : m_ApplyingSnaps)
    {
        const Transform* local = world.IsValid(entity) ? world.GetComponent<Transform>(entity) : nullptr;
        if (!local || IsPlacedByPhysicsAlone(world, entity))
            continue;
        const ECS::EntityHandle parent = ParentOf(world, entity);
        if (const uint32 row = FindRow(entity); row != kNoRow)
            RestRow(row, *local, parent, tick);
        DrawAt(world, entity, *local, parent);
    }
    m_ApplyingSnaps.clear();
}

void StepPoseTable::Sweep(ECS::World& world, uint64 tick)
{
    const uint32 now = static_cast<uint32>(tick);
    size_t budget = (m_Entity.size() + kEvictAfterSteps - 1) / kEvictAfterSteps;
    for (; budget > 0 && !m_Entity.empty(); --budget)
    {
        if (m_SweepCursor >= m_Entity.size())
            m_SweepCursor = 0;
        const uint32 row = m_SweepCursor;
        const bool idle = !IsMovedRow(row) && now - m_LastSeenTick[row] > kEvictAfterSteps;
        if (idle || !world.IsValid(m_Entity[row]))
            RemoveRow(row);
        else
            ++m_SweepCursor;
    }
}

void StepPoseTable::DropRowsIfTheClockRestarted(ECS::World& world)
{
    const uint64 tick = world.GetSimulationClock().GetTick();
    if (tick == m_LastTick)
        return;
    DropAllRows(world);
    m_LastTick = tick;
}

void StepPoseTable::DropAllRows(ECS::World& world)
{
    for (const uint32 row : m_Moved)
    {
        const ECS::EntityHandle entity = m_Entity[row];
        const Transform* local = world.IsValid(entity) ? world.GetComponent<Transform>(entity) : nullptr;
        if (local)
            DrawAt(world, entity, *local, ParentOf(world, entity));
    }
    for (const ECS::EntityHandle entity : m_Entity)
        if (uint32* slot = FindSlot(entity))
            *slot = kNoRow;
    m_Entity.clear();
    m_PreviousPosition.clear();
    m_CurrentPosition.clear();
    m_PreviousBasis.clear();
    m_CurrentBasis.clear();
    m_Parent.clear();
    m_CurrentTick.clear();
    m_LastSeenTick.clear();
    m_MovedSlot.clear();
    m_DrawnLocal.clear();
    m_Moved.clear();
    m_SweepCursor = 0;
    std::lock_guard lock(m_QueuedSnapsMutex);
    m_QueuedSnaps.clear();
    m_HasQueuedSnaps.store(false, std::memory_order_relaxed);
}

void StepPoseTable::DrawFrame(ECS::World& world)
{
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    if (m_PlacedChildrenComplete)
    {
        m_PlacedChildren.clear();
        m_PlacedChildrenComplete = false;
    }
    DropRowsIfTheClockRestarted(world);
    const bool frameRanSteps = clock.GetStepsThisFrame() > 0;
    Settle(world, frameRanSteps, clock.GetTick());
    if (!m_Moved.empty())
        Blend(world, clock.GetAlpha(), !frameRanSteps && clock.GetAlpha() == m_LastAlpha);
    m_LastAlpha = clock.GetAlpha();
    m_PlacedChildrenComplete = true;
}

void StepPoseTable::Settle(ECS::World& world, bool frameRanSteps, uint64 lastTick)
{
    // One batch read under the world's shared lock reads every moved row.
    m_BatchEntities.clear();
    for (const uint32 row : m_Moved)
        m_BatchEntities.push_back(m_Entity[row]);
    m_SettleReads.resize(m_BatchEntities.size());
    world.GetComponentsBatch<Transform, WorldTransform, Parent, Components::PhysicsBody, Components::CharacterController,
                             Components::NavigationAgentState>(m_BatchEntities, std::span{m_SettleReads});
    m_StampScratch.clear();
    // Back to front: a removal moves the last entry, which is visited already, into the visited slot.
    for (size_t index = m_Moved.size(); index-- > 0;)
    {
        const uint32 row = m_Moved[index];
        const auto [local, drawn, parentComponent, body, character, agent] = m_SettleReads[index];
        if (!local || !drawn)
        {
            RemoveRow(row);
        }
        else
        {
            const bool hasOwnBlend = body || character || agent;
            if (!hasOwnBlend && (!frameRanSteps || m_CurrentTick[row] >= lastTick))
                continue;
            // A stopped entity or one that now uses its module's blend draws the exact Transform.
            const ECS::EntityHandle parent = parentComponent ? parentComponent->Entity : ECS::EntityHandle{};
            DrawAtRest(m_Entity[row], *local, *drawn, parent);
            if (hasOwnBlend)
                RemoveRow(row);
            else
                RestRow(row, *local, parent, m_CurrentTick[row]);
        }

        // RemoveMoved fills this slot with the last mover. Keep its handle and reads together for Blend.
        const size_t oldLast = m_Moved.size();
        if (index != oldLast)
        {
            m_BatchEntities[index] = m_BatchEntities[oldLast];
            m_SettleReads[index] = m_SettleReads[oldLast];
        }
    }
    StampWrittenRoots(world);
}

void StepPoseTable::DrawAtRest(ECS::EntityHandle entity, const Transform& local, const WorldTransform& drawn,
                                ECS::EntityHandle parent)
{
    // The late pass composes a child from its Transform.
    if (parent.IsValid())
    {
        RecordPlacedChild(entity);
        return;
    }
    if (std::memcmp(&drawn, &local, Components::kTransformPoseBytes) == 0)
        return;
    // The stamp after the settle grants this write.
    auto* target = const_cast<WorldTransform*>(&drawn);
    target->Position = local.Position;
    target->Basis = local.Basis;
    ++target->Version;
    m_StampScratch.push_back(entity);
}

void StepPoseTable::StampWrittenRoots(ECS::World& world)
{
    if (m_StampScratch.empty())
        return;
    const ECS::ComponentTypeId worldTransformType = ECS::GetComponentTypeId<WorldTransform>();
    world.EmitComponentDirtyBatch(worldTransformType, m_StampScratch.data(), m_StampScratch.size());
    world.StampComponentWriteBatch(m_StampScratch.data(), m_StampScratch.size(), worldTransformType);
    m_StampScratch.clear();
}

void StepPoseTable::Blend(ECS::World& world, float32 alpha, bool posesHeld)
{
    JobSystem::WorkStealingThreadPool* jobs = world.GetJobSystem();
    m_StampScratch.clear();
    m_FrameWrittenScratch.clear();
    // No structural change can move component storage between Settle and the joined blend ranges.
    const size_t moved = m_Moved.size();
    const size_t ranges = (moved + kRowsPerRange - 1) / kRowsPerRange;
    if (m_RangeWritten.size() < ranges)
    {
        m_RangeWritten.resize(ranges);
        m_RangeFrameWrites.resize(ranges);
    }
    // A range reads no other row's pose: a child is composed later, by the hierarchy's late pass.
    const auto blendRange = [this, &world, alpha, posesHeld, moved](size_t range)
    {
        const size_t first = range * kRowsPerRange;
        BlendRange(world, alpha, posesHeld, first, std::min(moved, first + kRowsPerRange), range);
    };
    if (jobs && ranges > 1)
        JobSystem::ParallelFor(jobs, ranges, blendRange);
    else
        for (size_t range = 0; range < ranges; ++range)
            blendRange(range);
    for (size_t range = 0; range < ranges; ++range)
    {
        m_StampScratch.insert(m_StampScratch.end(), m_RangeWritten[range].begin(), m_RangeWritten[range].end());
        m_FrameWrittenScratch.insert(m_FrameWrittenScratch.end(), m_RangeFrameWrites[range].begin(),
                                     m_RangeFrameWrites[range].end());
    }
    for (size_t index = 0; index < moved; ++index)
        if (const Parent* parent = std::get<const Parent*>(m_SettleReads[index]); parent && parent->Entity.IsValid())
            RecordPlacedChild(m_BatchEntities[index]);
    // The writes went through pointers that no write grant covers.
    world.StampComponentWriteBatch(m_StampScratch.data(), m_StampScratch.size(),
                                   ECS::GetComponentTypeId<WorldTransform>());
    // A frame system moved these rows: the frame drew their Transform, so they rest there. Each is at the
    // index of the batch that read it; the rows leave the moved list only now.
    const uint64 tick = world.GetSimulationClock().GetTick();
    for (const uint32 index : m_FrameWrittenScratch)
    {
        const auto& [local, drawn, parent, body, character, agent] = m_SettleReads[index];
        const uint32 row = FindRow(m_BatchEntities[index]);
        if (row != kNoRow)
            RestRow(row, *local, parent ? parent->Entity : ECS::EntityHandle{}, tick);
    }
}

void StepPoseTable::BlendRange(ECS::World& world, float32 alpha, bool posesHeld, size_t begin, size_t end,
                               size_t range)
{
    std::vector<ECS::EntityHandle>& written = m_RangeWritten[range];
    std::vector<uint32>& frameWrites = m_RangeFrameWrites[range];
    written.clear();
    frameWrites.clear();
    for (size_t index = begin; index < end; ++index)
    {
        const uint32 row = m_Moved[index];
        const ECS::EntityHandle entity = m_Entity[row];
        const auto& [local, drawn, parentComponent, body, character, agent] = m_SettleReads[index];
        if (!local || !drawn)
            continue;
        const ECS::EntityHandle parent = parentComponent ? parentComponent->Entity : ECS::EntityHandle{};
        Transform pose;
        if (!HoldsCurrent(row, *local) || parent != m_Parent[row])
        {
            frameWrites.push_back(static_cast<uint32>(index));
            pose = *local;
        }
        else if (posesHeld)
        {
            continue;
        }
        else
        {
            pose.Position = Mathematics::WorldPosition::Lerp(m_PreviousPosition[row], m_CurrentPosition[row], alpha);
            pose.Basis = BlendBasis(m_PreviousBasis[row], m_CurrentBasis[row], alpha);
        }
        m_DrawnLocal[row] = pose;
        // The late pass composes a child under its parent's drawn pose.
        if (parent.IsValid())
            continue;
        const WorldTransform next = ComposeUnder(nullptr, pose);
        if (std::memcmp(drawn, &next, Components::kTransformPoseBytes) == 0)
            continue;
        // Only this range writes this row, and the stamp after the blend grants the write.
        auto* target = const_cast<WorldTransform*>(drawn);
        target->Position = next.Position;
        target->Basis = next.Basis;
        ++target->Version;
        written.push_back(entity);
    }
    if (!written.empty())
        world.EmitComponentDirtyBatch(ECS::GetComponentTypeId<WorldTransform>(), written.data(), written.size());
}

void StepPoseTable::DrawAt(ECS::World& world, ECS::EntityHandle entity, const Transform& local,
                           ECS::EntityHandle parent)
{
    if (parent.IsValid())
        RecordPlacedChild(entity);
    const WorldTransform* drawn = world.GetComponent<WorldTransform>(entity);
    if (!drawn)
        return;
    const WorldTransform* parentPose = parent.IsValid() ? world.GetComponent<WorldTransform>(parent) : nullptr;
    const WorldTransform next = ComposeUnder(parentPose, local);
    if (std::memcmp(drawn, &next, Components::kTransformPoseBytes) == 0)
        return;
    WorldTransform* written = world.GetComponentForWrite<WorldTransform>(entity);
    written->Position = next.Position;
    written->Basis = next.Basis;
    Components::BumpWorldTransform(world, entity, *written);
}

void StepPoseTable::RecordPlacedChild(ECS::EntityHandle entity)
{
    if (m_PlacedChildrenComplete)
    {
        m_PlacedChildren.clear();
        m_PlacedChildrenComplete = false;
    }
    m_PlacedChildren.push_back(entity);
}

const Transform* StepPoseTable::FindDrawnLocal(ECS::EntityHandle entity) const
{
    const uint32 row = FindRow(entity);
    return row != kNoRow && IsMovedRow(row) ? &m_DrawnLocal[row] : nullptr;
}

bool StepPoseTable::IsMoved(ECS::EntityHandle entity) const
{
    const uint32 row = FindRow(entity);
    return row != kNoRow && IsMovedRow(row);
}

bool StepPoseTable::IsMovedRow(uint32 row) const
{
    return m_MovedSlot[row] != kNotMoved;
}

uint32 StepPoseTable::FindRow(ECS::EntityHandle entity) const
{
    const uint32 page = entity.Index >> kPageShift;
    if (page >= m_Pages.size() || !m_Pages[page])
        return kNoRow;
    const uint32 row = (*m_Pages[page])[entity.Index & kPageMask];
    return row < m_Entity.size() && m_Entity[row] == entity ? row : kNoRow;
}

uint32* StepPoseTable::FindSlot(ECS::EntityHandle entity)
{
    const uint32 page = entity.Index >> kPageShift;
    if (page >= m_Pages.size() || !m_Pages[page])
        return nullptr;
    return &(*m_Pages[page])[entity.Index & kPageMask];
}

uint32 StepPoseTable::AddRow(ECS::EntityHandle entity, const Transform& local, ECS::EntityHandle parent,
                             uint64 tick)
{
    const uint32 page = entity.Index >> kPageShift;
    if (page >= m_Pages.size())
        m_Pages.resize(static_cast<size_t>(page) + 1);
    if (!m_Pages[page])
    {
        m_Pages[page] = std::make_unique<std::array<uint32, kPageSize>>();
        m_Pages[page]->fill(kNoRow);
    }
    const auto row = static_cast<uint32>(m_Entity.size());
    (*m_Pages[page])[entity.Index & kPageMask] = row;
    m_Entity.push_back(entity);
    m_PreviousPosition.push_back(local.Position);
    m_CurrentPosition.push_back(local.Position);
    m_PreviousBasis.push_back(local.Basis);
    m_CurrentBasis.push_back(local.Basis);
    m_Parent.push_back(parent);
    m_CurrentTick.push_back(tick);
    m_LastSeenTick.push_back(static_cast<uint32>(tick));
    m_MovedSlot.push_back(kNotMoved);
    m_DrawnLocal.push_back(local);
    return row;
}

void StepPoseTable::RemoveRow(uint32 row)
{
    RemoveMoved(row);
    if (uint32* slot = FindSlot(m_Entity[row]); slot && *slot == row)
        *slot = kNoRow;
    const auto last = static_cast<uint32>(m_Entity.size() - 1);
    if (row != last)
    {
        m_Entity[row] = m_Entity[last];
        m_PreviousPosition[row] = m_PreviousPosition[last];
        m_CurrentPosition[row] = m_CurrentPosition[last];
        m_PreviousBasis[row] = m_PreviousBasis[last];
        m_CurrentBasis[row] = m_CurrentBasis[last];
        m_Parent[row] = m_Parent[last];
        m_CurrentTick[row] = m_CurrentTick[last];
        m_LastSeenTick[row] = m_LastSeenTick[last];
        m_MovedSlot[row] = m_MovedSlot[last];
        m_DrawnLocal[row] = m_DrawnLocal[last];
        if (uint32* slot = FindSlot(m_Entity[row]); slot && *slot == last)
            *slot = row;
        if (m_MovedSlot[row] != kNotMoved)
            m_Moved[m_MovedSlot[row]] = row;
    }
    m_Entity.pop_back();
    m_PreviousPosition.pop_back();
    m_CurrentPosition.pop_back();
    m_PreviousBasis.pop_back();
    m_CurrentBasis.pop_back();
    m_Parent.pop_back();
    m_CurrentTick.pop_back();
    m_LastSeenTick.pop_back();
    m_MovedSlot.pop_back();
    m_DrawnLocal.pop_back();
}

void StepPoseTable::AddMoved(uint32 row)
{
    if (IsMovedRow(row))
        return;
    m_MovedSlot[row] = static_cast<uint32>(m_Moved.size());
    m_Moved.push_back(row);
}

void StepPoseTable::RemoveMoved(uint32 row)
{
    if (!IsMovedRow(row))
        return;
    const uint32 index = m_MovedSlot[row];
    const uint32 lastRow = m_Moved.back();
    m_Moved[index] = lastRow;
    m_MovedSlot[lastRow] = index;
    m_Moved.pop_back();
    m_MovedSlot[row] = kNotMoved;
}

void StepPoseTable::RestRow(uint32 row, const Transform& local, ECS::EntityHandle parent, uint64 tick)
{
    m_PreviousPosition[row] = local.Position;
    m_CurrentPosition[row] = local.Position;
    m_PreviousBasis[row] = local.Basis;
    m_CurrentBasis[row] = local.Basis;
    m_Parent[row] = parent;
    m_CurrentTick[row] = tick;
    RemoveMoved(row);
}

bool StepPoseTable::HoldsCurrent(uint32 row, const Transform& local) const
{
    return SamePose(local.Position, local.Basis, m_CurrentPosition[row], m_CurrentBasis[row]);
}

} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Components
{

void SnapDrawnPose(ECS::World& world, ECS::EntityHandle entity)
{
    if (Engine::Renderer::StepPoseTable* table = Engine::Renderer::StepPoseTable::Find(world))
        table->QueueSnap(entity);
}

} // namespace GameEngine::Components
