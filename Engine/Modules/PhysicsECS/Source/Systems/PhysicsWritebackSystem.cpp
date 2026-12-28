#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"

#include "OrdinaryAncestorPoses.h"
#include "PhysicsPoseWriteback.h"

#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "Physics/PhysicsWorld.h"

#include <span>
#include <utility>

namespace GameEngine::PhysicsECS
{

PhysicsWritebackSystem::PhysicsWritebackSystem()
    : m_OrdinaryAncestors(MakeUnique<OrdinaryAncestorPoses>()), m_ResolvedParents(MakeUnique<ParentWorldCache>())
{
}

PhysicsWritebackSystem::~PhysicsWritebackSystem() = default;

uint32 PhysicsWritebackSystem::FindParentEntry(ECS::EntityHandle entity,
                                               const GameEngine::Components::Parent& parent) const
{
    if (entity.Index >= m_ParentEntries.size())
        return OrdinaryAncestorPoses::kNone;
    const uint32 entry = m_ParentEntries[entity.Index];
    // The end of a chain can be a dead entity. It has an entry, and it is the parent of nothing.
    const bool isLiveParent =
        m_OrdinaryAncestors->Holds(entry, parent.Entity) && m_OrdinaryAncestors->HasWorldTransform(entry);
    return isLiveParent ? entry : OrdinaryAncestorPoses::kNone;
}

const GameEngine::Components::WorldTransform* PhysicsWritebackSystem::FindOrdinaryParentPose(
    ECS::EntityHandle entity, const GameEngine::Components::Parent& parent) const
{
    const uint32 entry = FindParentEntry(entity, parent);
    return entry != OrdinaryAncestorPoses::kNone ? &m_OrdinaryAncestors->PoseOf(entry) : nullptr;
}

void PhysicsWritebackSystem::InvalidateRecord(ECS::EntityHandle entity,
                                              const GameEngine::Components::PhysicsBody& physicsBody)
{
    if (!physicsBody.WritebackRecord.Valid)
        return;
    const_cast<GameEngine::Components::PhysicsBody&>(physicsBody).WritebackRecord.Valid = false;
    m_ComposedRows.push_back(entity);
}

void PhysicsWritebackSystem::AddWrittenRow(ECS::EntityHandle entity,
                                           const PhysicsPoseWrite& written,
                                           Pass1State& state)
{
    if (!written.Composed)
        return;
    ++state.Composed;
    m_ComposedRows.push_back(entity);
    if (written.TransformWritten)
        m_ChangedTransforms.push_back(entity);
    if (written.WorldTransformWritten)
        m_ChangedWorldTransforms.push_back(entity);
}

void PhysicsWritebackSystem::ProcessUnparentedBodyPass1(ECS::World& world,
                                                        ECS::EntityHandle entity,
                                                        const GameEngine::Components::Transform& transform,
                                                        const GameEngine::Components::WorldTransform& worldTransform,
                                                        const GameEngine::Components::PhysicsBody& physicsBody,
                                                        Pass1State& state)
{
    ++state.BodiesChecked;
    if (!physicsBody.initialized || !state.Physics->IsBodyValid(physicsBody.body))
    {
        InvalidateRecord(entity, physicsBody);
        return;
    }

    const Physics::Transform* interpolateFrom =
        (physicsBody.hasPrevPhysicsTransform && state.Alpha < 1.0f) ? &physicsBody.prevPhysicsTransform : nullptr;
    const Physics::Transform* movingPose = m_AwakeAndMoved.Find(entity);
    const bool movedInAStep = physicsBody.MovingStepVersion > state.LastWritebackGate;
    if (!movingPose && !movedInAStep && !physicsBody.WritebackRecord.HasParent &&
        HoldsRecordedPose(interpolateFrom, transform, worldTransform, physicsBody.WritebackRecord))
    {
        return;
    }

    // The rows are written only here, under read bindings; the batch stamps below grant the writes.
    ++state.BodiesRead;
    const Physics::Transform currentPose =
        movingPose ? *movingPose : state.Physics->GetBodyTransform(physicsBody.body);
    auto& mutableTransform = const_cast<GameEngine::Components::Transform&>(transform);
    auto& mutableWorldTransform = const_cast<GameEngine::Components::WorldTransform&>(worldTransform);
    auto& mutableRecord = const_cast<GameEngine::Components::PhysicsBody&>(physicsBody).WritebackRecord;
    AddWrittenRow(entity,
                  WritePhysicsPose(world, entity, currentPose, interpolateFrom, state.Alpha,
                                   mutableTransform, mutableWorldTransform, mutableRecord),
                  state);
}

void PhysicsWritebackSystem::ProcessParentedBodyPass1(ECS::World& world,
                                                      ECS::EntityHandle entity,
                                                      const GameEngine::Components::Transform& transform,
                                                      const GameEngine::Components::WorldTransform& worldTransform,
                                                      const GameEngine::Components::PhysicsBody& physicsBody,
                                                      const GameEngine::Components::Parent& parent,
                                                      Pass1State& state)
{
    ++state.BodiesChecked;
    state.SawAnyParentedBody = true;
    if (entity.Index >= m_ParentEntries.size())
    {
        m_ParentEntries.resize(static_cast<std::size_t>(entity.Index) + 1u, OrdinaryAncestorPoses::kNone);
        m_LastVisits.resize(m_ParentEntries.size(), 0u);
    }
    m_LastVisits[entity.Index] = m_UpdateNumber;
    if (!physicsBody.initialized || !state.Physics->IsBodyValid(physicsBody.body))
    {
        InvalidateRecord(entity, physicsBody);
        return;
    }

    const Physics::Transform* interpolateFrom =
        (physicsBody.hasPrevPhysicsTransform && state.Alpha < 1.0f) ? &physicsBody.prevPhysicsTransform : nullptr;
    const Physics::Transform* movingPose = m_AwakeAndMoved.Find(entity);
    const bool movedInAStep = physicsBody.MovingStepVersion > state.LastWritebackGate;
    const bool backendPoseKnownUnchanged =
        !movingPose && !movedInAStep &&
        HoldsRecordedPose(interpolateFrom, transform, worldTransform, physicsBody.WritebackRecord);

    const GameEngine::Components::WorldTransform* parentPose = FindOrdinaryParentPose(entity, parent);
    const bool hasLiveParent = parentPose != nullptr || HasLiveParentWorldTransform(world, entity, &parent);
    // An empty Parent names no entity that could come.
    if (!hasLiveParent && parent.Entity.IsValid())
        m_WalkedBodies.push_back(entity);
    const bool parentUnchanged = parentPose != nullptr
                                     ? HoldsRecordedParentPose(*parentPose, physicsBody.WritebackRecord)
                                     : !hasLiveParent && !physicsBody.WritebackRecord.HasParent;
    if (backendPoseKnownUnchanged && parentUnchanged)
        return;

    Physics::Transform currentPose = physicsBody.WritebackRecord.AppliedPose;
    if (!backendPoseKnownUnchanged)
    {
        ++state.BodiesRead;
        currentPose = movingPose ? *movingPose : state.Physics->GetBodyTransform(physicsBody.body);
        if (parentUnchanged && IsPoseAndTransformUnchanged(currentPose, interpolateFrom, transform, worldTransform,
                                                           physicsBody.WritebackRecord))
        {
            return;
        }
    }

    // The rows are written only here and in Pass 2, under read bindings; batch stamps below grant the writes.
    auto& mutableTransform = const_cast<GameEngine::Components::Transform&>(transform);
    auto& mutableWorldTransform = const_cast<GameEngine::Components::WorldTransform&>(worldTransform);
    auto& mutableBody = const_cast<GameEngine::Components::PhysicsBody&>(physicsBody);

    if (hasLiveParent)
    {
        const bool hadWorldPose = worldTransform.HoldsPose(true);
        ParentResolutionContext resolutionContext{};
        resolutionContext.Physics = state.Physics;
        resolutionContext.KnownParentPose = parentPose;
        const PhysicsPoseWrite worldResult =
            WritePhysicsWorldPoseOnly(world, entity, currentPose, interpolateFrom, state.Alpha, transform,
                                      mutableWorldTransform, physicsBody.WritebackRecord, parent, resolutionContext);
        m_ParentPosesComposed += resolutionContext.Walked ? 1u : 0u;
        if (worldResult.WorldTransformWritten)
            m_ChangedWorldTransforms.push_back(entity);
        m_ParentedScratch.push_back(ParentedWritebackEntry{
            entity,
            &mutableTransform,
            &mutableWorldTransform,
            &mutableBody,
            &parent,
            currentPose,
            interpolateFrom ? *interpolateFrom : Physics::Transform{},
            interpolateFrom != nullptr,
            worldResult.Composed,
            worldResult.WorldTransformWritten,
            hadWorldPose,
        });
        return;
    }

    AddWrittenRow(entity,
                  WritePhysicsPose(world, entity, currentPose, interpolateFrom, state.Alpha,
                                   mutableTransform, mutableWorldTransform, mutableBody.WritebackRecord),
                  state);
}

bool PhysicsWritebackSystem::HasChangedParent(ECS::EntityHandle entity,
                                              const GameEngine::Components::Parent& parent,
                                              Pass1State& state) const
{
    const uint32 entry = FindParentEntry(entity, parent);
    if (entry == OrdinaryAncestorPoses::kNone)
        return true;
    const bool hasMoved = m_OrdinaryAncestors->HasMoved(entry);
    state.SawBodyUnderMovedParent |= hasMoved;
    return hasMoved;
}

void PhysicsWritebackSystem::VisitParentedBodies(ECS::World& world, ParentedBodies which, Pass1State& state)
{
    auto query = world.Query<ECS::Read<GameEngine::Components::Transform>,
                             ECS::Read<GameEngine::Components::WorldTransform>,
                             ECS::Read<GameEngine::Components::PhysicsBody>,
                             ECS::Read<GameEngine::Components::Parent>>();
    query.Without<GameEngine::Components::KinematicBody>();
    if (which == ParentedBodies::InChangedChunks)
    {
        query.Changed<GameEngine::Components::Transform,
                      GameEngine::Components::WorldTransform,
                      GameEngine::Components::PhysicsBody>(m_Gate);
    }
    query.Each([this, which, &world, &state](ECS::EntityHandle entity,
                                             const GameEngine::Components::Transform& transform,
                                             const GameEngine::Components::WorldTransform& worldTransform,
                                             const GameEngine::Components::PhysicsBody& physicsBody,
                                             const GameEngine::Components::Parent& parent) {
        if (which == ParentedBodies::OfChangedParents &&
            (!HasChangedParent(entity, parent, state) || IsVisited(entity)))
            return;
        ProcessParentedBodyPass1(world, entity, transform, worldTransform, physicsBody, parent, state);
    });
}

void PhysicsWritebackSystem::VisitWalkedBodies(ECS::World& world, Pass1State& state)
{
    const std::size_t count = m_WalkedBefore.size();
    m_WalkedRows.resize(count);
    world.GetComponentsBatch<GameEngine::Components::Transform,
                             GameEngine::Components::WorldTransform,
                             GameEngine::Components::PhysicsBody,
                             GameEngine::Components::Parent>(
        std::span<const ECS::EntityHandle>(m_WalkedBefore.data(), count), std::span(m_WalkedRows.data(), count));
    for (std::size_t index = 0u; index < count; ++index)
    {
        const ECS::EntityHandle entity = m_WalkedBefore[index];
        const auto& [transform, worldTransform, physicsBody, parent] = m_WalkedRows[index];
        // A child that goes off, or gets or loses a component, marks its Parent column, and then this list is not
        // read. So a body of the list has its four components here, or it left the world or its parent.
        if (parent == nullptr || IsVisited(entity))
            continue;
        ProcessParentedBodyPass1(world, entity, *transform, *worldTransform, *physicsBody, *parent, state);
    }
}

// Pass 2: writes the local Transform of each parented body under its parent's current world pose.
void PhysicsWritebackSystem::InvertParentedBodies(ECS::World& world, Pass1State& state)
{
    m_ResolvedParents->Clear();
    for (const ParentedWritebackEntry& entry : m_ParentedScratch)
    {
        const Physics::Transform* interpolateFrom = entry.HasPrevPose ? &entry.PrevPose : nullptr;
        ParentResolutionContext resolutionContext{};
        resolutionContext.Physics = state.Physics;
        // The first body that walks a chain gives its parent an entry, and the others find it here.
        uint32& parentEntry = m_ParentEntries[entry.Entity.Index];
        if (!m_OrdinaryAncestors->Holds(parentEntry, entry.Parent->Entity))
            parentEntry = m_OrdinaryAncestors->FindEntry(entry.Parent->Entity);
        resolutionContext.KnownParentPose = FindOrdinaryParentPose(entry.Entity, *entry.Parent);
        resolutionContext.Cache = m_ResolvedParents.get();
        resolutionContext.OrdinaryAncestors = m_OrdinaryAncestors.get();
        resolutionContext.IsDynamicPhysicsEntity = (entry.PhysicsBody->motionType == Physics::MotionType::Dynamic);

        const PhysicsPoseWrite localResult =
            WritePhysicsParentedLocalPose(world, entry.Entity, entry.CurrentPose, interpolateFrom, state.Alpha,
                                          *entry.Transform, *entry.WorldTransform,
                                          entry.PhysicsBody->WritebackRecord, *entry.Parent,
                                          entry.HadWorldPoseBeforePass1, resolutionContext);
        m_ParentPosesComposed += resolutionContext.Walked ? 1u : 0u;
        if (resolutionContext.KnownParentPose == nullptr)
        {
            parentEntry = resolutionContext.OrdinaryParent;
            if (resolutionContext.OrdinaryParent == OrdinaryAncestorPoses::kNone)
                m_WalkedBodies.push_back(entry.Entity);
        }

        if (entry.WorldComposed || localResult.Composed)
            ++state.Composed;
        if (localResult.Composed)
            m_ComposedRows.push_back(entry.Entity);
        if (localResult.TransformWritten)
            m_ChangedTransforms.push_back(entry.Entity);
        if (!entry.WorldTransformWritten && localResult.WorldTransformWritten)
            m_ChangedWorldTransforms.push_back(entry.Entity);
        if (localResult.WorldTransformWritten ||
            (localResult.TransformWritten && !resolutionContext.IsDynamicPhysicsEntity))
        {
            m_ResolvedParents->Clear();
        }
    }
}

void PhysicsWritebackSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    auto* physics = PhysicsWorldService::TryGet();
    if (!physics)
        return;

    const uint64 worldId = world.GetWorldId();
    const std::uint64_t physicsGeneration = PhysicsWorldService::GetWorldGeneration();
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    if (worldId != m_LastWorldId || physicsGeneration != m_PhysicsWorldGeneration ||
        resetGeneration != m_LastResetGeneration)
    {
        m_Gate = {};
        m_HadParentedBody = false;
        // The next scene can give their handles to other entities.
        m_WalkedBodies.clear();
        m_OrdinaryAncestors->Clear();
        m_LastWorldId = worldId;
        m_PhysicsWorldGeneration = physicsGeneration;
        m_LastResetGeneration = resetGeneration;
        m_LastStructuralVersion = 0u;
    }

    // Sample entryVersion before refreshing awake/moved bodies and reading Parent column versions
    // (ECS ChangeGate contract): any write stamped after entryVersion stays visible on the next frame.
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const uint64 lastWritebackGate = m_Gate.LastRunVersion;
    // Headless hosts publish unblended current-step poses so server transforms are never one tick stale.
    const float32 alpha = world.IsHeadless() ? 1.0f : world.GetSimulationClock().GetAlpha();
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();

    ++m_UpdateNumber;
    m_ParentPosesComposed = 0u;
    // A spawn, a destroy or another parent costs only the chains that it changed: the other bodies keep the entries of
    // their parents. A world with no parented body skips the scan of the Parent columns; its first one is in a changed
    // chunk.
    bool parentsChanged = false;
    if (m_HadParentedBody)
    {
        parentsChanged = world.Query<ECS::Read<GameEngine::Components::Parent>>()
                             .IncludeDisabled()
                             .ColumnChangedSince<GameEngine::Components::Parent>(m_Gate);
        if (parentsChanged || m_LastStructuralVersion != structuralVersion)
        {
            parentsChanged |= !m_OrdinaryAncestors->DropChangedChains(world);
            m_OrdinaryAncestors->CloseGaps(m_ParentEntries);
        }
        m_ParentPosesComposed = m_OrdinaryAncestors->Refresh();
        parentsChanged |= m_ParentPosesComposed > 0u;
    }

    // The step takes the record of moves, so the moves since the last step stay in it for each writeback until then.
    m_AwakeAndMoved.Refresh(world, *physics, Physics::MovedBodyRecord::Keep);

    m_ComposedRows.clear();
    m_ChangedTransforms.clear();
    m_ChangedWorldTransforms.clear();
    m_ParentedScratch.clear();

    Pass1State pass1{};
    pass1.Physics = physics;
    pass1.Alpha = alpha;
    pass1.LastWritebackGate = lastWritebackGate;

    // Pass 1A: unparented bodies follow the Changed<Transform, WorldTransform, PhysicsBody> gate so
    // static and sleeping unparented bodies cost zero visits and zero backend reads.
    {
        auto unparentedQuery = world.Query<
            ECS::Read<GameEngine::Components::Transform>,
            ECS::Read<GameEngine::Components::WorldTransform>,
            ECS::Read<GameEngine::Components::PhysicsBody>>();
        unparentedQuery.Without<GameEngine::Components::KinematicBody, GameEngine::Components::Parent>();
        unparentedQuery.Changed<GameEngine::Components::Transform,
                                GameEngine::Components::WorldTransform,
                                GameEngine::Components::PhysicsBody>(m_Gate);
        unparentedQuery.Each([this, &world, &pass1](ECS::EntityHandle entity,
                                                    const GameEngine::Components::Transform& transform,
                                                    const GameEngine::Components::WorldTransform& worldTransform,
                                                    const GameEngine::Components::PhysicsBody& physicsBody) {
            ProcessUnparentedBodyPass1(world, entity, transform, worldTransform, physicsBody, pass1);
        });
    }

    // Pass 1B: parented bodies check both backend motion and parent motion. They follow the gate of Pass 1A, and the
    // changes of their parents. Pointers captured into m_ParentedScratch stay valid through Pass 2 because no
    // structural ECS edits occur.
    std::swap(m_WalkedBodies, m_WalkedBefore);
    m_WalkedBodies.clear();
    VisitParentedBodies(world, ParentedBodies::InChangedChunks, pass1);
    if (parentsChanged)
    {
        VisitParentedBodies(world, ParentedBodies::OfChangedParents, pass1);
        if (!pass1.SawBodyUnderMovedParent)
            m_OrdinaryAncestors->DropMoved();
    }
    else
    {
        VisitWalkedBodies(world, pass1);
    }

    InvertParentedBodies(world, pass1);

    world.StampComponentWriteBatch(m_ComposedRows.data(), m_ComposedRows.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::PhysicsBody>());
    world.StampComponentWriteBatch(m_ChangedTransforms.data(), m_ChangedTransforms.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::Transform>());
    world.StampComponentWriteBatch(m_ChangedWorldTransforms.data(), m_ChangedWorldTransforms.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::WorldTransform>());

    m_LastStructuralVersion = structuralVersion;
    m_Gate.LastRunVersion = entryVersion;
    m_HadParentedBody |= pass1.SawAnyParentedBody;

    PhysicsWorldService::SetLastBodiesComposed(pass1.Composed);
    PhysicsWorldService::SetLastWritebackReads(m_AwakeAndMoved.AwakeCount(), pass1.BodiesRead, pass1.BodiesChecked);
}

} // namespace GameEngine::PhysicsECS
