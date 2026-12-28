#include "PhysicsECS/Systems/PhysicsStepSystem.h"

#include "GroundHold.h"
#include "KinematicParentPoses.h"
#include "PhysicsPoseWriteback.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "Physics/PhysicsWorld.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <limits>

namespace GameEngine::PhysicsECS
{
namespace
{
bool BitEqual(const Physics::Transform& a, const Physics::Transform& b)
{
    return std::memcmp(&a.position, &b.position, sizeof(a.position)) == 0 &&
           std::memcmp(&a.rotation.GetGLM(), &b.rotation.GetGLM(), sizeof(a.rotation.GetGLM())) == 0;
}

bool SameWorldPoseBytes(const GameEngine::Components::WorldTransform& a,
                        const GameEngine::Components::WorldTransform& b)
{
    return std::memcmp(&a, &b, GameEngine::Components::kTransformPoseBytes) == 0;
}

// Stores the pose of each live character of one chunk whose stored pose differs. Returns true when it wrote a row.
// The rows are written under a read binding; the caller's batch stamp grants a changed chunk.
bool KeepChunkCharacterPoses(const Physics::PhysicsWorld& physics,
                             const GameEngine::Components::CharacterController* controllers, std::size_t count)
{
    bool changed = false;
    for (std::size_t index = 0u; index < count; ++index)
    {
        const GameEngine::Components::CharacterController& controller = controllers[index];
        if (!controller.initialized || !physics.IsCharacterValid(controller.character))
            continue;
        const Physics::Transform pose = physics.GetCharacterTransform(controller.character);
        if (controller.HasPreviousPhysicsTransform && BitEqual(controller.PreviousPhysicsTransform, pose))
            continue;
        auto& written = const_cast<GameEngine::Components::CharacterController&>(controller);
        written.PreviousPhysicsTransform = pose;
        written.HasPreviousPhysicsTransform = true;
        changed = true;
    }
    return changed;
}

// Copies the ground state of each live character of one chunk into its controller. Returns true when it changed a row.
// The rows are written under a read binding; the caller's batch stamp grants a changed chunk.
bool WriteChunkCharacterGround(const Physics::PhysicsWorld& physics,
                               const GameEngine::Components::CharacterController* controllers, std::size_t count)
{
    bool changed = false;
    for (std::size_t index = 0u; index < count; ++index)
    {
        auto& controller = const_cast<GameEngine::Components::CharacterController&>(controllers[index]);
        if (controller.initialized && physics.IsCharacterValid(controller.character))
            changed |= WriteCharacterGround(physics, controller);
    }
    return changed;
}

// Copies the entity under each character of one chunk into its StandsOn, and no entity for a controller that has no
// character. Returns true when it changed a row. The rows are written under a read binding; the caller's batch stamp
// grants a changed chunk.
bool WriteChunkStandsOn(const Physics::PhysicsWorld& physics,
                        const GameEngine::Components::CharacterController* controllers,
                        const GameEngine::Components::StandsOn* standsOn, std::size_t count)
{
    bool changed = false;
    for (std::size_t index = 0u; index < count; ++index)
    {
        const ECS::EntityHandle ground = FindCharacterGround(physics, controllers[index]);
        if (ground == standsOn[index].Ground)
            continue;
        const_cast<GameEngine::Components::StandsOn&>(standsOn[index]).Ground = ground;
        changed = true;
    }
    return changed;
}

Physics::Transform PoseOf(const GameEngine::Components::WorldTransform& worldTransform)
{
    GameEngine::Components::Transform worldPose{};
    worldPose.Basis = worldTransform.Basis;
    const auto rotation = worldPose.GetRotation().GetGLM();
    Physics::Transform pose{};
    pose.position = worldTransform.Position;
    pose.rotation = Physics::Quaternion(rotation.w, rotation.x, rotation.y, rotation.z);
    return pose;
}

// The version of the newest change of a Transform or a Parent that places `entity`: its own and those of its ancestors.
// An ancestor that is dead or has no Transform counts as the newest change, because its end left no version.
uint64 FindNewestPlacementVersion(const ECS::World& world, ECS::EntityHandle entity)
{
    uint64 newest = 0u;
    for (std::size_t depth = 0u; depth < GameEngine::Components::kMaxHierarchyDepth && entity.IsValid(); ++depth)
    {
        if (world.GetComponent<GameEngine::Components::Transform>(entity) == nullptr)
            return std::numeric_limits<uint64>::max();
        constexpr ECS::ComponentTypeId transformType = ECS::GetComponentTypeId<GameEngine::Components::Transform>();
        constexpr ECS::ComponentTypeId parentType = ECS::GetComponentTypeId<GameEngine::Components::Parent>();
        newest = std::max({newest, world.GetEntityColumnVersion(entity, transformType),
                           world.GetEntityColumnVersion(entity, parentType)});
        const auto* parent = world.GetComponent<GameEngine::Components::Parent>(entity);
        entity = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return newest;
}

template <typename QueryType>
void SelectKinematicBodies(QueryType& query, bool withParent)
{
    if (withParent)
        query.template With<GameEngine::Components::KinematicBody, GameEngine::Components::Parent>();
    else
        query.template With<GameEngine::Components::KinematicBody>().template Without<GameEngine::Components::Parent>();
}

bool HandleLess(const Physics::BodyHandle& a, const Physics::BodyHandle& b)
{
    return a.Value() < b.Value();
}

void StopBodyAtPose(Physics::PhysicsWorld& physics, Physics::BodyHandle handle, const Physics::Transform& target)
{
    if (!physics.IsBodyValid(handle))
        return;
    const Physics::Vector3 zero(0.0f, 0.0f, 0.0f);
    physics.SetBodyTransform(handle, target, Physics::ActivationMode::DontActivate);
    physics.SetLinearVelocity(handle, zero);
    physics.SetAngularVelocity(handle, zero);
}
} // namespace

PhysicsStepSystem::PhysicsStepSystem()
    : m_ParentPoses(MakeUnique<KinematicParentPoses>()), m_GroundHold(MakeUnique<GroundHold>())
{
}
PhysicsStepSystem::~PhysicsStepSystem() = default;

void PhysicsStepSystem::ResetTrackingIfWorldChanged(const ECS::World& world)
{
    const std::uint64_t generation = PhysicsWorldService::GetWorldGeneration();
    if (world.GetWorldId() != m_WorldId || generation != m_PhysicsWorldGeneration)
    {
        m_Moving.clear();
        m_LastObservedLocal.clear();
        m_ParentPoses->Reset();
        m_TransformGate = {};
        m_LocalTransformGate = {};
        m_WorldId = world.GetWorldId();
        m_PhysicsWorldGeneration = generation;
    }
}

// The sync sends a body to its WorldTransform when that holds another pose, but these bodies are at their Transforms.
void PhysicsStepSystem::ObserveBuiltBodies(ECS::World& world, const Physics::PhysicsWorld& physics,
                                           std::span<const ECS::EntityHandle> builtBodies)
{
    for (const ECS::EntityHandle entity : builtBodies)
    {
        const Physics::BodyHandle body = world.GetComponent<Components::PhysicsBody>(entity)->body;
        m_LastObservedLocal[body.Value()] =
            ObservedLocalPose{body, ComputeStepWorldPose(world, physics, entity),
                              *world.GetComponent<Components::WorldTransform>(entity), /*IsAheadOfWorldTransform=*/true};
    }
}

PhysicsStepSystem::MovingBody* PhysicsStepSystem::FindMovingBody(Physics::BodyHandle body)
{
    const auto it = std::lower_bound(m_Moving.begin(), m_Moving.end(), body,
                                     [](const MovingBody& moving, const Physics::BodyHandle& handle)
                                     { return HandleLess(moving.body, handle); });
    return (it != m_Moving.end() && it->body.Value() == body.Value()) ? &*it : nullptr;
}

void PhysicsStepSystem::RecordKinematicMove(Physics::PhysicsWorld& physics,
                                            Physics::BodyHandle handle,
                                            MovingBody* existing,
                                            const Physics::Transform& pose,
                                            float32 duration,
                                            bool stepScoped,
                                            bool updateExistingInPlace)
{
    physics.MoveKinematic(handle, pose, duration);
    if (existing && updateExistingInPlace)
    {
        existing->target = pose;
        existing->moved = true;
        existing->stepScoped = stepScoped;
    }
    else
    {
        if (existing)
            existing->moved = true;
        m_NextMoving.push_back({handle, pose, false, stepScoped});
    }
}

void PhysicsStepSystem::SyncChangedWorldTransform(const KinematicSync& sync,
                                                  ECS::EntityHandle entity,
                                                  const Components::WorldTransform& worldTransform,
                                                  const Components::PhysicsBody& body,
                                                  const Components::Transform* localTransform,
                                                  const Components::Parent* parent)
{
    ECS::World& world = sync.World;
    Physics::PhysicsWorld& physics = sync.Physics;
    if (!body.initialized || !physics.IsBodyValid(body.body))
        return;

    const KinematicParentPose parentPose =
        parent ? m_ParentPoses->Find(parent->Entity) : KinematicParentPose{};
    const uint64 handleKey = body.body.Value();
    const auto observedIt = m_LastObservedLocal.find(handleKey);
    // Pass B places these bodies by their Transforms. Under a simulated ancestor the WorldTransform holds a blend of
    // two steps, and the hierarchy has not placed a body yet that a step spawned.
    if (localTransform != nullptr && (parentPose.IsSimulated || !worldTransform.HoldsPose(true)))
    {
        if (observedIt != m_LastObservedLocal.end())
        {
            observedIt->second.WorldPose = worldTransform;
            observedIt->second.IsAheadOfWorldTransform = true;
        }
        return;
    }

    if (observedIt != m_LastObservedLocal.end() && observedIt->second.IsAheadOfWorldTransform)
    {
        ObservedLocalPose& observed = observedIt->second;
        if (SameWorldPoseBytes(observed.WorldPose, worldTransform))
            return;
        observed.IsAheadOfWorldTransform = false;
        if (SameWorldPoseBytes(observed.ComposedFromTransform, worldTransform))
        {
            observed.WorldPose = worldTransform;
            return;
        }
    }

    const Physics::Transform worldPose = PoseOf(worldTransform);
    MovingBody* moving = FindMovingBody(body.body);
    const Physics::Transform prevPose = moving ? moving->target : physics.GetBodyTransform(body.body);
    constexpr ECS::ComponentTypeId worldType = ECS::GetComponentTypeId<GameEngine::Components::WorldTransform>();

    if (BitEqual(worldPose, prevPose))
    {
        if (localTransform != nullptr)
        {
            const auto composed = ComposeOrdinaryPose(parentPose.World, localTransform, nullptr);
            if (observedIt == m_LastObservedLocal.end())
            {
                if (SameWorldPoseBytes(composed, worldTransform))
                    m_LastObservedLocal.emplace(handleKey, ObservedLocalPose{body.body, composed, worldTransform});
            }
            else if (!SameWorldPoseBytes(observedIt->second.WorldPose, worldTransform) &&
                     world.GetEntityColumnVersion(entity, worldType) > FindNewestPlacementVersion(world, entity))
            {
                observedIt->second.ComposedFromTransform = composed;
                observedIt->second.WorldPose = worldTransform;
            }
        }
        return;
    }

    if (localTransform != nullptr)
    {
        const auto composed = ComposeOrdinaryPose(parentPose.World, localTransform, nullptr);
        if (!SameWorldPoseBytes(composed, worldTransform))
        {
            const bool placedAfterWorldTransform =
                FindNewestPlacementVersion(world, entity) >= world.GetEntityColumnVersion(entity, worldType);
            const bool placementChanged =
                observedIt != m_LastObservedLocal.end()
                    ? !SameWorldPoseBytes(observedIt->second.ComposedFromTransform, composed)
                    : placedAfterWorldTransform;
            // Defer to Pass B when a Transform of the chain moved after WorldTransform on step 1.
            if (sync.IsFirstStepOfFrame && placementChanged && placedAfterWorldTransform &&
                !BitEqual(PoseOf(composed), prevPose))
            {
                return;
            }
        }
        m_LastObservedLocal[handleKey] = ObservedLocalPose{body.body, composed, worldTransform};
    }

    RecordKinematicMove(physics, body.body, moving, worldPose, sync.WorldMoveDuration,
                        /*stepScoped=*/!sync.IsFirstStepOfFrame, /*updateExistingInPlace=*/!sync.IsFirstStepOfFrame);
    m_HandledThisPass.insert(handleKey);
}

void PhysicsStepSystem::SyncChangedLocalTransform(const KinematicSync& sync,
                                                  ECS::EntityHandle entity,
                                                  const Components::Transform& localTransform,
                                                  const Components::WorldTransform& worldTransform,
                                                  const Components::PhysicsBody& body,
                                                  const KinematicParentPose& parentPose,
                                                  bool writeWorldTransform)
{
    Physics::PhysicsWorld& physics = sync.Physics;
    if (!body.initialized || !physics.IsBodyValid(body.body))
        return;

    const uint64 handleKey = body.body.Value();
    if (m_HandledThisPass.contains(handleKey))
        return;

    const auto composed = ComposeOrdinaryPose(parentPose.World, &localTransform, nullptr);
    const auto observedIt = m_LastObservedLocal.find(handleKey);
    const bool isObserved = observedIt != m_LastObservedLocal.end();
    const bool isAhead = isObserved && observedIt->second.IsAheadOfWorldTransform;
    // The hierarchy writes the first pose of a WorldTransform; until then its bytes say nothing about the body.
    const bool isResolved = worldTransform.HoldsPose(true);
    if (isResolved && !isAhead && !parentPose.IsSimulated && SameWorldPoseBytes(composed, worldTransform))
    {
        m_LastObservedLocal[handleKey] = ObservedLocalPose{body.body, composed, worldTransform};
        return;
    }
    const bool isSent = isObserved && SameWorldPoseBytes(observedIt->second.ComposedFromTransform, composed);
    // A body that lost its parent while it is ahead gets its WorldTransform now: its children are placed by it.
    if (isSent && !(isAhead && parentPose.World == nullptr))
        return;

    writeWorldTransform = writeWorldTransform && isResolved;
    if (writeWorldTransform)
    {
        auto& mutableWt = const_cast<GameEngine::Components::WorldTransform&>(worldTransform);
        mutableWt.Position = composed.Position;
        mutableWt.Basis = composed.Basis;
        GameEngine::Components::BumpWorldTransform(sync.World, entity, mutableWt);
        m_SyncedWorldTransforms.push_back(entity);
    }
    m_LastObservedLocal[handleKey] =
        ObservedLocalPose{body.body, composed, worldTransform, /*IsAheadOfWorldTransform=*/!writeWorldTransform};
    if (isSent)
        return;

    const Physics::Transform pose = PoseOf(composed);
    MovingBody* moving = FindMovingBody(body.body);
    if (moving ? BitEqual(moving->target, pose) : BitEqual(physics.GetBodyTransform(body.body), pose))
        return;

    RecordKinematicMove(physics, body.body, moving, pose, sync.StepDuration, /*stepScoped=*/true,
                        /*updateExistingInPlace=*/!sync.IsFirstStepOfFrame);
}

// Pass A: WorldTransform updates (Frame-cadence hierarchy results and direct WorldTransform writes).
void PhysicsStepSystem::SyncWorldTransforms(const KinematicSync& sync, KinematicBodies bodies)
{
    auto query = sync.World.Query<ECS::Read<GameEngine::Components::WorldTransform>,
                                  ECS::Read<GameEngine::Components::PhysicsBody>,
                                  ECS::Optional<GameEngine::Components::Transform>,
                                  ECS::Optional<GameEngine::Components::Parent>>();
    SelectKinematicBodies(query, bodies == KinematicBodies::WithParent);
    query.Changed<GameEngine::Components::WorldTransform>(m_TransformGate);

    query.Each(
        [this, &sync](ECS::EntityHandle entity,
                      const GameEngine::Components::WorldTransform& worldTransform,
                      const GameEngine::Components::PhysicsBody& body,
                      const GameEngine::Components::Transform* localTransform,
                      const GameEngine::Components::Parent* parent)
        { SyncChangedWorldTransform(sync, entity, worldTransform, body, localTransform, parent); });
}

// Pass B: Simulation-cadence canonical Transform updates written after TransformHierarchySystem.
void PhysicsStepSystem::SyncLocalTransforms(const KinematicSync& sync, KinematicBodies bodies)
{
    auto query = sync.World.Query<ECS::Read<GameEngine::Components::Transform>,
                                  ECS::Read<GameEngine::Components::WorldTransform>,
                                  ECS::Read<GameEngine::Components::PhysicsBody>,
                                  ECS::Optional<GameEngine::Components::Parent>>();
    SelectKinematicBodies(query, bodies == KinematicBodies::WithParent);
    query.Changed<GameEngine::Components::Transform>(m_LocalTransformGate);

    query.Each(
        [this, &sync](ECS::EntityHandle entity,
                      const GameEngine::Components::Transform& localTransform,
                      const GameEngine::Components::WorldTransform& worldTransform,
                      const GameEngine::Components::PhysicsBody& body,
                      const GameEngine::Components::Parent* parent)
        {
            SyncChangedLocalTransform(sync, entity, localTransform, worldTransform, body,
                                      parent ? m_ParentPoses->Find(parent->Entity) : KinematicParentPose{},
                                      /*writeWorldTransform=*/true);
        });
}

// Sends each body under an ancestor that moved to its new pose over one step. The hierarchy stays the writer of the
// WorldTransform, so a body is drawn with its parent, which the step pose blend can draw behind its Transform.
void PhysicsStepSystem::SyncBodiesUnderMovedAncestors(const KinematicSync& sync)
{
    sync.World.Query<ECS::Read<GameEngine::Components::Transform>,
                     ECS::Read<GameEngine::Components::WorldTransform>,
                     ECS::Read<GameEngine::Components::PhysicsBody>,
                     ECS::Read<GameEngine::Components::Parent>>()
        .With<GameEngine::Components::KinematicBody>()
        .Each(
            [this, &sync](ECS::EntityHandle entity,
                          const GameEngine::Components::Transform& localTransform,
                          const GameEngine::Components::WorldTransform& worldTransform,
                          const GameEngine::Components::PhysicsBody& body,
                          const GameEngine::Components::Parent& parent)
            {
                const KinematicParentPose parentPose = m_ParentPoses->Find(parent.Entity);
                if (!parentPose.Changed)
                    return;
                ++m_KinematicParentChecks;
                SyncChangedLocalTransform(sync, entity, localTransform, worldTransform, body, parentPose,
                                          /*writeWorldTransform=*/false);
            });
}

// Syncs the bodies without a Parent, then the poses of the ancestors, then the bodies under them, each in two passes:
// Pass A consumes changed WorldTransforms, Pass B changed Transforms whose composed pose is not the last observed one.
// Change gates resample after StampComponentWriteBatch so synced writes do not self-trigger.
void PhysicsStepSystem::SyncKinematicBodies(const KinematicSync& sync)
{
    if (sync.WorldMoveDuration <= 0.0f)
        return;

    ECS::World& world = sync.World;
    Physics::PhysicsWorld& physics = sync.Physics;

    for (auto it = m_LastObservedLocal.begin(); it != m_LastObservedLocal.end();)
    {
        if (!physics.IsBodyValid(it->second.Body))
            it = m_LastObservedLocal.erase(it);
        else
            ++it;
    }

    if (!sync.IsFirstStepOfFrame)
    {
        for (MovingBody& entry : m_Moving)
            entry.moved = false;
    }

    const uint64 entryVersion = world.GetGlobalSystemVersion();

    m_NextMoving.clear();
    m_HandledThisPass.clear();
    m_SyncedWorldTransforms.clear();

    SyncWorldTransforms(sync, KinematicBodies::WithoutParent);
    if (sync.StepDuration > 0.0f)
        SyncLocalTransforms(sync, KinematicBodies::WithoutParent);

    m_ParentPoses->Refresh(world, physics);
    m_KinematicParentChecks = m_ParentPoses->GetComparedCount();
    if (m_ParentPoses->HasBodies())
    {
        SyncWorldTransforms(sync, KinematicBodies::WithParent);
        if (sync.StepDuration > 0.0f)
        {
            if (m_ParentPoses->AnyChanged())
                SyncBodiesUnderMovedAncestors(sync);
            SyncLocalTransforms(sync, KinematicBodies::WithParent);
        }
    }

    if (!m_SyncedWorldTransforms.empty())
    {
        world.StampComponentWriteBatch(m_SyncedWorldTransforms.data(), m_SyncedWorldTransforms.size(),
                                       ECS::GetComponentTypeId<GameEngine::Components::WorldTransform>());
    }

    // StampComponentWriteBatch advances GlobalSystemVersion; resample after our own exclusive write
    // so our synced WorldTransforms do not false-open m_TransformGate on the next step/frame.
    const uint64 gateVersion = m_SyncedWorldTransforms.empty() ? entryVersion : world.GetGlobalSystemVersion();
    m_TransformGate.LastRunVersion = gateVersion;
    m_LocalTransformGate.LastRunVersion = gateVersion;

    if (sync.IsFirstStepOfFrame)
    {
        StopArrivedBodies(physics);
        std::sort(m_NextMoving.begin(), m_NextMoving.end(),
                  [](const MovingBody& a, const MovingBody& b) { return HandleLess(a.body, b.body); });
        m_Moving.swap(m_NextMoving);
    }
    else
    {
        // Stop idle step-scoped bodies so single-step velocities do not overshoot later steps.
        // Remaining entries clear moved for the next frame's StopArrivedBodies pass.
        size_t writeIndex = 0u;
        for (size_t index = 0u; index < m_Moving.size(); ++index)
        {
            MovingBody& entry = m_Moving[index];
            if (entry.stepScoped && !entry.moved)
            {
                StopBodyAtPose(physics, entry.body, entry.target);
                continue;
            }
            entry.moved = false;
            if (writeIndex != index)
                m_Moving[writeIndex] = entry;
            ++writeIndex;
        }
        m_Moving.resize(writeIndex);

        if (!m_NextMoving.empty())
        {
            m_Moving.insert(m_Moving.end(), m_NextMoving.begin(), m_NextMoving.end());
            std::sort(m_Moving.begin(), m_Moving.end(),
                      [](const MovingBody& a, const MovingBody& b) { return HandleLess(a.body, b.body); });
        }
    }

    PhysicsWorldService::SetLastKinematicBodiesMoving(static_cast<uint32>(m_Moving.size()));
}

// A body that reached its pose keeps the velocity of its last move, and its integrated pose is off the
// target by rounding. It is placed on the exact pose with no velocity, so it stops, stays put and can sleep.
void PhysicsStepSystem::StopArrivedBodies(Physics::PhysicsWorld& physics)
{
    for (const MovingBody& arrived : m_Moving)
    {
        if (!arrived.moved)
            StopBodyAtPose(physics, arrived.body, arrived.target);
    }
}

// Stores each body's pose before the step (prevPhysicsTransform). Through the Changed<PhysicsBody> gate it visits the
// awake and moved bodies (one locked read that takes the record of moves), the bodies moving before the last step and
// new bodies; a sleeping or static body that no call moved keeps its pose. It writes and stamps only a changed row.
void PhysicsStepSystem::KeepPosesBeforeStep(ECS::World& world, Physics::PhysicsWorld& physics)
{
    const std::uint64_t generation = PhysicsWorldService::GetWorldGeneration();
    if (world.GetWorldId() != m_PoseWorldId || generation != m_PosePhysicsWorldGeneration)
    {
        m_PoseGate = {};
        m_PoseWorldId = world.GetWorldId();
        m_PosePhysicsWorldGeneration = generation;
    }

    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const uint64 lastStepGate = m_PoseGate.LastRunVersion;
    m_AwakeAndMoved.Refresh(world, physics, Physics::MovedBodyRecord::Clear);
    const uint64 stepVersion = world.NextGlobalSystemVersion();

    m_PoseWrites.clear();
    uint32 posesRead = 0u;
    auto query = world.Query<ECS::Read<GameEngine::Components::PhysicsBody>>();
    query.Changed<GameEngine::Components::PhysicsBody>(m_PoseGate);
    query.Each(
        [this, &physics, lastStepGate, stepVersion, &posesRead](
            ECS::EntityHandle entity, const GameEngine::Components::PhysicsBody& body)
        {
            if (!body.initialized || !physics.IsBodyValid(body.body))
                return;
            const Physics::Transform* movingPose = m_AwakeAndMoved.Find(entity);
            const bool movingBeforeLastStep = body.MovingStepVersion > lastStepGate;
            if (!movingPose && !movingBeforeLastStep && body.hasPrevPhysicsTransform)
                return;
            const Physics::Transform pose = movingPose ? *movingPose : physics.GetBodyTransform(body.body);
            ++posesRead;
            const bool poseChanged = !body.hasPrevPhysicsTransform || !BitEqual(body.prevPhysicsTransform, pose);
            if (!poseChanged && !movingPose)
                return;
            // The row is written only here, under a read binding; the batch stamp below grants the write.
            auto& written = const_cast<GameEngine::Components::PhysicsBody&>(body);
            written.prevPhysicsTransform = pose;
            written.hasPrevPhysicsTransform = true;
            if (movingPose)
                written.MovingStepVersion = stepVersion;
            m_PoseWrites.push_back(entity);
        });
    world.StampComponentWriteBatch(m_PoseWrites.data(), m_PoseWrites.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::PhysicsBody>());
    m_PoseGate.LastRunVersion = entryVersion;
    PhysicsWorldService::SetLastStepPosesRead(posesRead);
}

// Stores each live character's pose before the step (PreviousPhysicsTransform). It writes only a controller whose
// stored pose differs and marks each chunk it changed once, so characters that stand still are not marked changed.
void PhysicsStepSystem::KeepCharacterPosesBeforeStep(ECS::World& world, Physics::PhysicsWorld& physics)
{
    m_CharacterPoseChunks.clear();
    world.Query<ECS::Read<GameEngine::Components::CharacterController>>().BatchEach(
        [this, &physics](const ECS::EntityHandle* entities,
                         const GameEngine::Components::CharacterController* controllers,
                         std::size_t count)
        {
            // Any row of a chunk stands for the chunk in the batch stamp.
            if (KeepChunkCharacterPoses(physics, controllers, count))
                m_CharacterPoseChunks.push_back(entities[0]);
        });
    world.StampComponentWriteBatch(m_CharacterPoseChunks.data(), m_CharacterPoseChunks.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::CharacterController>());
}

// Copies the grounded state, the ground normal and the ground of each live character after the step, so the systems of
// the next step of the frame read fresh ground. It marks only the chunks that it changed.
void PhysicsStepSystem::RefreshCharacterGround(ECS::World& world, Physics::PhysicsWorld& physics)
{
    m_CharacterGroundChunks.clear();
    m_StandsOnChunks.clear();
    world.Query<ECS::Read<GameEngine::Components::CharacterController>,
                ECS::Optional<GameEngine::Components::StandsOn>>().BatchEach(
        [this, &physics](const ECS::EntityHandle* entities,
                         const GameEngine::Components::CharacterController* controllers,
                         const GameEngine::Components::StandsOn* standsOn,
                         std::size_t count)
        {
            // Any row of a chunk stands for the chunk in the batch stamp.
            if (WriteChunkCharacterGround(physics, controllers, count))
                m_CharacterGroundChunks.push_back(entities[0]);
            if (standsOn != nullptr && WriteChunkStandsOn(physics, controllers, standsOn, count))
                m_StandsOnChunks.push_back(entities[0]);
        });
    world.StampComponentWriteBatch(m_CharacterGroundChunks.data(), m_CharacterGroundChunks.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::CharacterController>());
    world.StampComponentWriteBatch(m_StandsOnChunks.data(), m_StandsOnChunks.size(),
                                   ECS::GetComponentTypeId<GameEngine::Components::StandsOn>());
}

void PhysicsStepSystem::Update(ECS::World& world, float32 deltaTime)
{
    auto* physics = PhysicsWorldService::TryGet();
    if (!physics)
        return;

    // Time the step so the editor Monitors panel can chart the physics cost of a frame.
    const auto stepStart = std::chrono::steady_clock::now();

    // Build the bodies that earlier systems of this step spawned, so they take part in it.
    if (!m_StepInitializer)
        m_StepInitializer = MakeUnique<PhysicsInitSystem>();
    ResetTrackingIfWorldChanged(world);
    ObserveBuiltBodies(world, *physics, m_StepInitializer->InitializePendingStepBodies(world));

    const auto& settings = PhysicsWorldService::GetSettings();
    const int32 collisionSteps = (settings.collisionSteps > 0) ? settings.collisionSteps : 1;

    // A call outside SystemManager::Update sees step 0 and counts as a frame of one step.
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    const uint32 stepInFrame = clock.GetStepInFrame();
    const bool firstStepOfFrame = stepInFrame <= 1u;
    {
        GE_CPU_PROFILE_SCOPE("Physics.MoveKinematic");
        if (firstStepOfFrame)
        {
            const uint32 stepsThisFrame = (stepInFrame == 0u) ? 1u : clock.GetStepsThisFrame();
            SyncKinematicBodies({world, *physics, static_cast<float32>(stepsThisFrame) * deltaTime, deltaTime,
                                 /*IsFirstStepOfFrame=*/true});
        }
        else
        {
            SyncKinematicBodies({world, *physics, deltaTime, deltaTime, /*IsFirstStepOfFrame=*/false});
        }
    }

    {
        GE_CPU_PROFILE_SCOPE("Physics.KeepPoses");
        KeepPosesBeforeStep(world, *physics);
        KeepCharacterPosesBeforeStep(world, *physics);
    }
    CharacterControllerSystem::TurnCharactersForStep(world, *physics);
    m_GroundHold->KeepBodies(world, *physics);

    {
        GE_CPU_PROFILE_SCOPE("Physics.Solve");
        physics->Step(deltaTime, collisionSteps);
    }

    m_GroundHold->TakeBackFalls(world, *physics, deltaTime);
    RefreshCharacterGround(world, *physics);

    const auto stepEnd = std::chrono::steady_clock::now();
    const float32 stepMs = static_cast<float32>(std::chrono::duration<double, std::milli>(stepEnd - stepStart).count());
    PhysicsWorldService::AddStepMs(stepMs);
}
} // namespace GameEngine::PhysicsECS
