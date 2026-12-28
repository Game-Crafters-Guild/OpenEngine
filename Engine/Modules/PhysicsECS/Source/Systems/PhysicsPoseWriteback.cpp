#include "PhysicsPoseWriteback.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsWritebackRecord.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "Mathematics/MatrixOps.h"
#include "Physics/PhysicsTypes.h"
#include "Physics/PhysicsWorld.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace GameEngine::PhysicsECS
{
namespace
{

// Bit equality: the skip must hold exactly when composing would see the same inputs.
bool SamePose(const Physics::Transform& a, const Physics::Transform& b) noexcept
{
    return std::memcmp(&a.position, &b.position, sizeof(a.position)) == 0 &&
           std::memcmp(&a.rotation.GetGLM(), &b.rotation.GetGLM(), sizeof(a.rotation.GetGLM())) == 0;
}

// Bit equality of two poses: the position doubles and the basis floats (matches kTransformPoseBytes).
bool SamePoseBytes(const Mathematics::WorldPosition& position, const Mathematics::Matrix3x3& basis,
                   const Mathematics::WorldPosition& otherPosition, const Mathematics::Matrix3x3& otherBasis) noexcept
{
    return std::memcmp(&position, &otherPosition, sizeof(position)) == 0 &&
           std::memcmp(&basis.GetGLM(), &otherBasis.GetGLM(), sizeof(basis.GetGLM())) == 0;
}

bool SameMatrixBytes(const Mathematics::Matrix3x3& a, const Mathematics::Matrix3x3& b) noexcept
{
    return std::memcmp(&a.GetGLM(), &b.GetGLM(), sizeof(a.GetGLM())) == 0;
}

bool SameTransformComponentPose(const Components::Transform& a, const Components::Transform& b) noexcept
{
    return std::memcmp(&a, &b, Components::kTransformPoseBytes) == 0;
}

bool SameWorldAndTransformPose(const Components::WorldTransform& wt, const Components::Transform& xf) noexcept
{
    return std::memcmp(&wt, &xf, Components::kTransformPoseBytes) == 0;
}

Mathematics::Vector3 ScaleOfBasis(const Mathematics::Matrix3x3& basis)
{
    Components::Transform tmp{};
    tmp.Basis = basis;
    return tmp.GetScale();
}

bool HasParentedLocalTransform(const ECS::World& world,
                               ECS::EntityHandle entity,
                               const Components::Transform* localTransform)
{
    if (localTransform == nullptr)
        return false;
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    return parent != nullptr && parent->Entity.IsValid();
}

Physics::Transform BlendPose(const Physics::Transform& from, const Physics::Transform& to, float32 alpha)
{
    Physics::Transform pose = to;
    pose.position = Mathematics::WorldPosition::Lerp(from.position, to.position, alpha);
    pose.rotation = Physics::Quaternion::Slerp(from.rotation, to.rotation, alpha);
    return pose;
}

// True for a length that went out of a basis and into another one, but for the rounding.
bool IsSameLength(float32 length, float32 recorded)
{
    constexpr float32 kRounding = 2.0e-6f;
    return std::abs(length - recorded) <= kRounding * std::abs(recorded);
}

bool IsSameScale(const Mathematics::Vector3& scale, const Mathematics::Vector3& recorded)
{
    return IsSameLength(scale.x, recorded.x) && IsSameLength(scale.y, recorded.y) && IsSameLength(scale.z, recorded.z);
}

// True when a parent only turned. Under another stretched thing, a turn changes the lengths of its axes, but not its volume.
bool IsSameVolume(const Mathematics::Matrix3x3& basis, const Mathematics::Matrix3x3& recorded)
{
    constexpr float64 kRounding = 1.0e-5;
    const glm::dmat3 now(basis.GetGLM());
    const glm::dmat3 before(recorded.GetGLM());
    const float64 ofABox = glm::length(before[0]) * glm::length(before[1]) * glm::length(before[2]);
    return std::abs(glm::determinant(now) - glm::determinant(before)) <= kRounding * ofABox;
}

Components::Transform ComposeWorldFromPhysics(const Physics::Transform& current,
                                              const Physics::Transform* interpolateFrom,
                                              float32 alpha,
                                              const Mathematics::Vector3& worldScale)
{
    const Physics::Transform pose = interpolateFrom ? BlendPose(*interpolateFrom, current, alpha) : current;
    const auto& rotationGlm = pose.rotation.GetGLM();
    const Mathematics::Quaternion rotation{static_cast<float32>(rotationGlm.w),
                                           static_cast<float32>(rotationGlm.x),
                                           static_cast<float32>(rotationGlm.y),
                                           static_cast<float32>(rotationGlm.z)};
    return Components::Transform::FromTRS(pose.position, rotation, worldScale);
}

// The world scale of an entity with a record and a parent, when its Transform is not the one that the writeback wrote.
// Each axis grows in the world as much as somebody made it longer in the Transform, and a turn grows none. A turned axis has
// another length in the world under a stretched parent, so the length there does not tell it.
Mathematics::Vector3 ResolveWrittenScale(const Components::Transform& transform, ECS::EntityHandle parent,
                                         const Components::WorldTransform& parentWorld,
                                         const Components::PhysicsWritebackRecord& record)
{
    Components::WorldTransform placed{};
    Components::ComposeWorldPose(parentWorld, transform, placed);
    // It got another parent and kept its pose in the world, or a turn in the world.
    if (IsSameScale(ScaleOfBasis(placed.Basis), record.CachedWorldScale))
        return record.CachedWorldScale;

    // A game reads the lengths that the writeback wrote. With the same ones, it only turned the entity.
    const Mathematics::Vector3 written = ScaleOfBasis(record.WrittenBasis);
    const Mathematics::Vector3 now = transform.GetScale();
    const bool isSameParent = record.HasParent && record.ParentIndex == parent.Index;
    if (isSameParent && IsSameScale(now, written))
        return record.CachedWorldScale;

    // A new scale counts under the parent of now. Under another parent, or one that a game scaled in the same frame, the
    // recorded pose has other lengths than the written ones.
    const bool isParentAsBefore = isSameParent && IsSameVolume(parentWorld.Basis, record.ParentWorldBasis);
    const Components::WorldTransform recorded{record.WrittenWorldPosition, record.WrittenWorldBasis};
    const Mathematics::Vector3 before =
        isParentAsBefore ? written : Components::LocalTransformUnder(recorded, &parentWorld).GetScale();
    // An axis without a length has no direction, so its length comes from the turn that the physics gives it.
    const Components::Transform one =
        ComposeWorldFromPhysics(record.AppliedPose, nullptr, 1.0f, Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    const Mathematics::Vector3 ofOne = Components::LocalTransformUnder({one.Position, one.Basis}, &parentWorld).GetScale();
    const auto grow = [](float32 recordedLength, float32 length, float32 lengthBefore, float32 lengthOfOne)
    {
        if (IsSameLength(length, lengthBefore))
            return recordedLength;
        return lengthBefore > 0.0f ? recordedLength * (length / lengthBefore) : length / lengthOfOne;
    };
    return Mathematics::Vector3(grow(record.CachedWorldScale.x, now.x, before.x, ofOne.x),
                                grow(record.CachedWorldScale.y, now.y, before.y, ofOne.y),
                                grow(record.CachedWorldScale.z, now.z, before.z, ofOne.z));
}

// `parentWorld` is the pose of `parent`, and null without one.
Mathematics::Vector3 ResolveWorldScale(const Components::Transform& transform,
                                       const Components::WorldTransform& worldTransform,
                                       ECS::EntityHandle parent,
                                       const Components::WorldTransform* parentWorld,
                                       const Components::PhysicsWritebackRecord& record,
                                       bool allowWorldTransformScale = true)
{
    if (parentWorld == nullptr)
        return transform.GetScale();
    // Preserve the body's un-sheared world scale when TransformHierarchySystem recomposes
    // WorldTransform under a rotating parent with a non-uniformly scaled ancestor.
    if (record.HasCachedWorldScale && SameMatrixBytes(transform.Basis, record.WrittenBasis))
        return record.CachedWorldScale;
    if (record.HasCachedWorldScale)
        return ResolveWrittenScale(transform, parent, *parentWorld, record);
    if (allowWorldTransformScale && worldTransform.HoldsPose(true))
        return ScaleOfBasis(worldTransform.Basis);
    // Composes from local Transform when spawned parented.
    Components::WorldTransform initialWorld{};
    Components::ComposeWorldPose(*parentWorld, transform, initialWorld);
    return ScaleOfBasis(initialWorld.Basis);
}

constexpr size_t kNoHierarchyAnchor = static_cast<size_t>(-1);

// No member initializers: a walk declares kMaxHierarchyDepth nodes and writes only those that it visits.
struct HierarchyChainNode
{
    uint64 Bits;
    const Components::Transform* LocalTransform;
    const Components::WorldTransform* WorldTransform;
    // Null for an entity that the physics does not simulate.
    const Components::PhysicsWritebackRecord* Record;

    ECS::EntityHandle Entity() const { return ECS::EntityHandle::FromBits(Bits); }
};
static_assert(std::is_trivially_default_constructible_v<HierarchyChainNode>);

bool ContainsChainBit(const std::array<HierarchyChainNode, Components::kMaxHierarchyDepth>& chain,
                      size_t count,
                      uint64 bits)
{
    for (size_t index = 0u; index < count; ++index)
    {
        if (chain[index].Bits == bits)
            return true;
    }
    return false;
}

bool HasSelfContainedPhysicsScale(const ECS::World& world,
                                  ECS::EntityHandle entity,
                                  const Components::Transform* localTransform,
                                  const Components::WorldTransform* worldTransform,
                                  const Components::PhysicsWritebackRecord& record)
{
    if (localTransform == nullptr)
        return true;
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    if (!HasLiveParentWorldTransform(world, entity, parent))
        return true;
    if (record.HasCachedWorldScale && SameMatrixBytes(localTransform->Basis, record.WrittenBasis))
        return true;
    return worldTransform != nullptr && worldTransform->HoldsPose(true) && !record.HasCachedWorldScale;
}

Mathematics::Vector3 ResolveSelfContainedPhysicsScale(const ECS::World& world,
                                                      ECS::EntityHandle entity,
                                                      const Components::Transform* localTransform,
                                                      const Components::WorldTransform* worldTransform,
                                                      const Components::PhysicsWritebackRecord& record)
{
    if (localTransform == nullptr)
    {
        return (worldTransform != nullptr) ? ScaleOfBasis(worldTransform->Basis)
                                           : Mathematics::Vector3(1.0f, 1.0f, 1.0f);
    }
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    if (!HasLiveParentWorldTransform(world, entity, parent))
        return localTransform->GetScale();
    if (record.HasCachedWorldScale && SameMatrixBytes(localTransform->Basis, record.WrittenBasis))
        return record.CachedWorldScale;
    if (worldTransform != nullptr && worldTransform->HoldsPose(true) && !record.HasCachedWorldScale)
        return ScaleOfBasis(worldTransform->Basis);
    return localTransform->GetScale();
}

const Components::PhysicsWritebackRecord* FindLiveSimulatedPhysicsRecord(const ECS::World& world,
                                                                         const Physics::PhysicsWorld* physics,
                                                                         ECS::EntityHandle entity,
                                                                         bool& outHasPhysicsComponent)
{
    if (const auto* body = world.GetComponent<Components::PhysicsBody>(entity); body != nullptr)
    {
        outHasPhysicsComponent = true;
        if (physics != nullptr && body->initialized &&
            body->motionType != Physics::MotionType::Kinematic &&
            physics->IsBodyValid(body->body))
        {
            return &body->WritebackRecord;
        }
    }
    if (const auto* controller = world.GetComponent<Components::CharacterController>(entity); controller != nullptr)
    {
        outHasPhysicsComponent = true;
        if (physics != nullptr && controller->initialized && physics->IsCharacterValid(controller->character))
            return &controller->WritebackRecord;
    }
    return nullptr;
}

// Composes `entity`'s current interpolated world pose from `physics` with an already-resolved `worldScale`.
Components::WorldTransform ComposeLivePhysicsWorldPose(const ECS::World& world,
                                                       const Physics::PhysicsWorld* physics,
                                                       float32 alpha,
                                                       ECS::EntityHandle entity,
                                                       const Components::WorldTransform* existingWorld,
                                                       const Mathematics::Vector3& worldScale)
{
    Components::WorldTransform result{};
    const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
    if (body != nullptr && physics != nullptr && body->initialized &&
        body->motionType != Physics::MotionType::Kinematic && physics->IsBodyValid(body->body))
    {
        const Physics::Transform currentPose = physics->GetBodyTransform(body->body);
        const Physics::Transform* interpolateFrom =
            (body->hasPrevPhysicsTransform && alpha < 1.0f) ? &body->prevPhysicsTransform : nullptr;
        const Components::Transform composed = ComposeWorldFromPhysics(currentPose, interpolateFrom, alpha, worldScale);
        result.Position = composed.Position;
        result.Basis = composed.Basis;
        result.Version = (existingWorld != nullptr && existingWorld->Version > 0u) ? existingWorld->Version : 1u;
        return result;
    }

    const auto* controller = world.GetComponent<Components::CharacterController>(entity);
    const Physics::Transform currentPose = physics->GetCharacterTransform(controller->character);
    const Physics::Transform* interpolateFrom =
        (controller->HasPreviousPhysicsTransform && alpha < 1.0f) ? &controller->PreviousPhysicsTransform : nullptr;
    const Components::Transform composed = ComposeWorldFromPhysics(currentPose, interpolateFrom, alpha, worldScale);
    result.Position = composed.Position;
    result.Basis = composed.Basis;
    result.Version = (existingWorld != nullptr && existingWorld->Version > 0u) ? existingWorld->Version : 1u;
    return result;
}

// The world pose of `chain[lowest]`, composed down from the top node, `chain[count - 1]`.
Components::WorldTransform ComposeOrdinaryChain(
    const std::array<HierarchyChainNode, Components::kMaxHierarchyDepth>& chain, size_t lowest, size_t count)
{
    Components::WorldTransform pose{};
    for (size_t index = count; index > lowest; --index)
    {
        const HierarchyChainNode& node = chain[index - 1u];
        pose = ComposeOrdinaryPose(index == count ? nullptr : &pose, node.LocalTransform, node.WorldTransform);
    }
    return pose;
}

// Walks `parentEntity`'s hierarchy iteratively in one stack frame, breaking cycles and composing
// downward from the highest resolved ancestor so physics poses and world scales are order-independent.
ResolvedParentPoseEntry WalkParentHierarchy(ECS::World& world,
                                            const Physics::PhysicsWorld* physics,
                                            float32 alpha,
                                            ECS::EntityHandle parentEntity,
                                            bool checkForbidden,
                                            uint64 forbiddenEntityBits,
                                            OrdinaryAncestorPoses* ordinaryAncestors)
{
    ResolvedParentPoseEntry entry{};
    if (!parentEntity.IsValid() || !world.IsValid(parentEntity))
        return entry;

    const auto* directParentWorld = world.GetComponent<Components::WorldTransform>(parentEntity);
    if (!directParentWorld)
        return entry;

    const uint64 directBits = parentEntity.Bits();
    if (checkForbidden && directBits == forbiddenEntityBits)
        return entry;

    // Fast path when the direct parent's pose is already self-contained.
    const auto* directParentLocal = world.GetComponent<Components::Transform>(parentEntity);
    bool sawPhysicsComponent = false;
    if (const auto* directRecord = FindLiveSimulatedPhysicsRecord(world, physics, parentEntity, sawPhysicsComponent);
        directRecord != nullptr &&
        HasSelfContainedPhysicsScale(world, parentEntity, directParentLocal, directParentWorld, *directRecord))
    {
        const Mathematics::Vector3 worldScale =
            ResolveSelfContainedPhysicsScale(world, parentEntity, directParentLocal, directParentWorld, *directRecord);
        entry.World = ComposeLivePhysicsWorldPose(world, physics, alpha, parentEntity, directParentWorld, worldScale);
        entry.PhysicsAnchorBits = directBits;
        entry.HasPose = true;
        return entry;
    }

    if (IsInitializedKinematicBody(world, parentEntity) &&
        !HasParentedLocalTransform(world, parentEntity, directParentLocal) &&
        directParentWorld->HoldsPose(directParentLocal != nullptr))
    {
        entry.World = *directParentWorld;
        entry.PhysicsAnchorBits = directBits;
        entry.HasPose = true;
        return entry;
    }

    // Leave uninitialized: `count` bounds every read and avoids zeroing ~8 KB per walk.
    std::array<HierarchyChainNode, Components::kMaxHierarchyDepth> chain;
    size_t count = 0u;
    size_t anchorIndex = kNoHierarchyAnchor;
    size_t highestLivePhysicsIndex = kNoHierarchyAnchor;
    Components::WorldTransform anchorWorld{};
    // The ancestor that ends the chain and places nothing: a dead one, or one with no Transform.
    ECS::EntityHandle chainEnd{};
    const Components::WorldTransform* chainEndWorld = nullptr;

    ECS::EntityHandle cursor = parentEntity;
    while (cursor.IsValid() && world.IsValid(cursor) && count < chain.size())
    {
        const uint64 bits = cursor.Bits();
        if ((checkForbidden && bits == forbiddenEntityBits) || ContainsChainBit(chain, count, bits))
            return entry;

        const auto* cursorLocal = (count == 0u) ? directParentLocal : world.GetComponent<Components::Transform>(cursor);
        const auto* cursorWorld =
            (count == 0u) ? directParentWorld : world.GetComponent<Components::WorldTransform>(cursor);
        // The hierarchy takes the child of an entity with no Transform as a root.
        if (count > 0u && cursorLocal == nullptr)
        {
            chainEnd = cursor;
            chainEndWorld = cursorWorld;
            break;
        }

        HierarchyChainNode& node = chain[count];
        node.Bits = bits;
        node.LocalTransform = cursorLocal;
        node.WorldTransform = cursorWorld;
        node.Record = nullptr;

        if (const auto* record = FindLiveSimulatedPhysicsRecord(world, physics, cursor, sawPhysicsComponent);
            record != nullptr)
        {
            node.Record = record;
            highestLivePhysicsIndex = count;

            const bool atDepthLimit = (count + 1u >= chain.size());
            if (atDepthLimit ||
                HasSelfContainedPhysicsScale(world, cursor, cursorLocal, cursorWorld, *record))
            {
                const Mathematics::Vector3 worldScale =
                    ResolveSelfContainedPhysicsScale(world, cursor, cursorLocal, cursorWorld, *record);
                anchorWorld = ComposeLivePhysicsWorldPose(world, physics, alpha, cursor, cursorWorld, worldScale);
                anchorIndex = count;
                ++count;
                break;
            }
        }
        else if (IsInitializedKinematicBody(world, cursor) && !HasParentedLocalTransform(world, cursor, cursorLocal))
        {
            if (cursorWorld != nullptr && cursorWorld->HoldsPose(cursorLocal != nullptr))
            {
                anchorWorld = *cursorWorld;
                anchorIndex = count;
            }
            ++count;
            break;
        }

        ++count;
        const auto* cursorParent = world.GetComponent<Components::Parent>(cursor);
        if (!cursorLocal || !cursorParent || !cursorParent->Entity.IsValid())
            break;
        if (!world.IsValid(cursorParent->Entity))
        {
            chainEnd = cursorParent->Entity;
            break;
        }
        cursor = cursorParent->Entity;
    }

    if (anchorIndex == kNoHierarchyAnchor && highestLivePhysicsIndex != kNoHierarchyAnchor)
    {
        if (highestLivePhysicsIndex + 1u < count)
        {
            anchorIndex = highestLivePhysicsIndex + 1u;
            anchorWorld = ComposeOrdinaryChain(chain, anchorIndex, count);
        }
        else
        {
            const HierarchyChainNode& topPhysics = chain[highestLivePhysicsIndex];
            const Mathematics::Vector3 fallbackScale =
                (topPhysics.LocalTransform != nullptr) ? topPhysics.LocalTransform->GetScale()
                                                       : Mathematics::Vector3(1.0f, 1.0f, 1.0f);
            anchorWorld = ComposeLivePhysicsWorldPose(world, physics, alpha, topPhysics.Entity(),
                                                      topPhysics.WorldTransform, fallbackScale);
            anchorIndex = highestLivePhysicsIndex;
        }
    }

    if (anchorIndex != kNoHierarchyAnchor)
    {
        Components::WorldTransform composed = anchorWorld;
        const HierarchyChainNode& anchorNode = chain[anchorIndex];
        if (anchorNode.Record != nullptr || IsInitializedKinematicBody(world, anchorNode.Entity()))
            entry.PhysicsAnchorBits = anchorNode.Bits;

        for (size_t index = anchorIndex; index > 0u; --index)
        {
            const HierarchyChainNode& childNode = chain[index - 1u];
            if (childNode.Record != nullptr)
            {
                Mathematics::Vector3 worldScale(1.0f, 1.0f, 1.0f);
                if (childNode.LocalTransform != nullptr)
                {
                    worldScale = ResolveWorldScale(*childNode.LocalTransform, Components::WorldTransform{},
                                                   chain[index].Entity(), &composed, *childNode.Record,
                                                   /*allowWorldTransformScale=*/false);
                }
                composed = ComposeLivePhysicsWorldPose(world, physics, alpha, childNode.Entity(),
                                                       childNode.WorldTransform, worldScale);
                entry.PhysicsAnchorBits = childNode.Bits;
            }
            else
            {
                Components::WorldTransform next{};
                Components::ComposeWorldPose(composed, *childNode.LocalTransform, next);
                composed = next;
            }
        }
        entry.World = composed;
        entry.HasPose = true;
        return entry;
    }

    entry.HasPose = true;
    // A chain with a physics component, or one that the depth limit cut, is walked again on each frame.
    if (ordinaryAncestors == nullptr || sawPhysicsComponent || count == chain.size())
    {
        entry.World = ComposeOrdinaryChain(chain, 0u, count);
        return entry;
    }

    if (chainEnd.IsValid())
    {
        entry.OrdinaryParent =
            ordinaryAncestors->Add(chainEnd, {nullptr, chainEndWorld}, OrdinaryAncestorPoses::kNone);
    }
    for (size_t index = count; index > 0u; --index)
    {
        const HierarchyChainNode& node = chain[index - 1u];
        entry.OrdinaryParent =
            ordinaryAncestors->Add(node.Entity(), {node.LocalTransform, node.WorldTransform}, entry.OrdinaryParent);
    }
    entry.World = ordinaryAncestors->PoseOf(entry.OrdinaryParent);
    return entry;
}

// Resolves the current world pose of `parent`, breaking self-parent and ancestor cycles.
// Recomposes through non-physics intermediates beneath any physics ancestor updated this frame.
bool ResolveParentWorldTransform(ECS::World& world,
                                 float32 alpha,
                                 ECS::EntityHandle entity,
                                 const Components::Parent& parent,
                                 Components::WorldTransform& outParentWorld,
                                 ParentResolutionContext& context)
{
    if (context.KnownParentPose != nullptr)
    {
        outParentWorld = *context.KnownParentPose;
        return true;
    }
    if (!parent.Entity.IsValid() || parent.Entity.Bits() == entity.Bits())
        return false;

    ResolvedParentPoseEntry resolved{};
    if (context.Cache != nullptr && context.IsDynamicPhysicsEntity)
    {
        const auto [cached, added] = context.Cache->Entries.try_emplace(parent.Entity.Bits());
        if (added)
        {
            cached->second = WalkParentHierarchy(world, context.Physics, alpha, parent.Entity,
                                                 /*checkForbidden=*/false, 0u, context.OrdinaryAncestors);
            context.Walked = true;
        }
        resolved = cached->second;
        if (resolved.PhysicsAnchorBits == entity.Bits())
            resolved.HasPose = false;
    }
    else
    {
        resolved = WalkParentHierarchy(world, context.Physics, alpha, parent.Entity,
                                       /*checkForbidden=*/true, entity.Bits(), context.OrdinaryAncestors);
        context.Walked = true;
    }

    context.OrdinaryParent = resolved.OrdinaryParent;
    outParentWorld = resolved.World;
    return resolved.HasPose;
}

bool IsUnchanged(const Physics::Transform& current,
                 const Physics::Transform* interpolateFrom,
                 const Components::Transform& transform,
                 const Components::WorldTransform& worldTransform,
                 const Components::WorldTransform* parentWorld,
                 const Components::PhysicsWritebackRecord& record) noexcept
{
    if (!IsPoseAndTransformUnchanged(current, interpolateFrom, transform, worldTransform, record))
        return false;
    const bool hasParent = parentWorld != nullptr;
    if (record.HasParent != hasParent)
        return false;
    return !hasParent || HoldsRecordedParentPose(*parentWorld, record);
}

bool IsWorldPoseUnchanged(const Physics::Transform& current,
                          const Physics::Transform* interpolateFrom,
                          const Components::Transform& transform,
                          const Components::WorldTransform& worldTransform,
                          const Components::PhysicsWritebackRecord& record) noexcept
{
    return record.Valid &&
           SamePose(current, record.AppliedPose) &&
           (interpolateFrom == nullptr || SamePose(*interpolateFrom, record.AppliedPose)) &&
           SameMatrixBytes(transform.Basis, record.WrittenBasis) &&
           SamePoseBytes(worldTransform.Position, worldTransform.Basis,
                         record.WrittenWorldPosition, record.WrittenWorldBasis);
}

void CommitWritebackRecord(const Physics::Transform& current,
                           const Physics::Transform* interpolateFrom,
                           const Components::Transform& localComposed,
                           const Components::Transform& worldComposed,
                           const Mathematics::Vector3& worldScale,
                           ECS::EntityHandle parent,
                           const Components::WorldTransform* parentWorld,
                           Components::PhysicsWritebackRecord& record) noexcept
{
    record.Valid = interpolateFrom == nullptr || SamePose(*interpolateFrom, current);
    record.AppliedPose = current;
    record.WrittenPosition = localComposed.Position;
    record.WrittenBasis = localComposed.Basis;
    record.WrittenWorldPosition = worldComposed.Position;
    record.WrittenWorldBasis = worldComposed.Basis;
    record.CachedWorldScale = worldScale;
    record.HasCachedWorldScale = true;
    record.HasParent = parentWorld != nullptr;
    if (parentWorld != nullptr)
    {
        record.ParentWorldPosition = parentWorld->Position;
        record.ParentWorldBasis = parentWorld->Basis;
        record.ParentIndex = parent.Index;
    }
}

} // namespace

bool IsInitializedKinematicBody(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
    return body != nullptr && body->initialized && body->motionType == Physics::MotionType::Kinematic &&
           world.GetComponent<Components::KinematicBody>(entity) != nullptr;
}

const Components::WorldTransform* FindSyncedKinematicRootPose(ECS::World& world, ECS::EntityHandle entity)
{
    const ECS::Entity root(&world, entity);
    if (root.Has<Components::Parent>() || !root.IsEnabledInHierarchy() || !root.IsEnabled<Components::PhysicsBody>() ||
        !IsInitializedKinematicBody(world, entity))
    {
        return nullptr;
    }
    const auto* worldTransform = world.GetComponent<Components::WorldTransform>(entity);
    return worldTransform != nullptr && worldTransform->HoldsPose(/*hasTransform=*/true) ? worldTransform : nullptr;
}

bool HasNewerWorldTransform(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetEntityColumnVersion(entity, ECS::GetComponentTypeId<Components::WorldTransform>()) >
           world.GetEntityColumnVersion(entity, ECS::GetComponentTypeId<Components::Transform>());
}

bool ReadSimulatedPose(ECS::World& world,
                       const Physics::PhysicsWorld& physics,
                       ECS::EntityHandle entity,
                       Components::WorldTransform& outPose)
{
    bool hasPhysicsComponent = false;
    const Components::PhysicsWritebackRecord* record =
        FindLiveSimulatedPhysicsRecord(world, &physics, entity, hasPhysicsComponent);
    if (record == nullptr)
        return false;
    // The writeback resolves the scale once per frame. A step can take the parent away or write the basis after that.
    const auto* localTransform = world.GetComponent<Components::Transform>(entity);
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    const bool hasSameParenting = record->HasParent == HasLiveParentWorldTransform(world, entity, parent);
    const bool isCachedScaleCurrent = record->HasCachedWorldScale && localTransform != nullptr && hasSameParenting &&
                                      SameMatrixBytes(localTransform->Basis, record->WrittenBasis);
    Mathematics::Vector3 scale = record->CachedWorldScale;
    if (!isCachedScaleCurrent && localTransform != nullptr && hasSameParenting && record->HasParent)
    {
        const Components::WorldTransform parentPose = Components::ComputeWorldPose(world, parent->Entity);
        scale = ResolveWorldScale(*localTransform, Components::WorldTransform{}, parent->Entity, &parentPose, *record,
                                  /*allowWorldTransformScale=*/false);
    }
    else if (!isCachedScaleCurrent)
    {
        scale = ScaleOfBasis(Components::ComputeWorldPose(world, entity).Basis);
    }
    outPose = ComposeLivePhysicsWorldPose(world, &physics, /*alpha=*/1.0f, entity, nullptr, scale);
    return true;
}

Components::WorldTransform ComputeStepWorldPose(ECS::World& world,
                                                const Physics::PhysicsWorld& physics,
                                                ECS::EntityHandle entity)
{
    std::array<const Components::Transform*, Components::kMaxHierarchyDepth> chain;
    size_t count = 0u;
    Components::WorldTransform pose{};
    ECS::EntityHandle cursor = entity;
    while (count < chain.size() && world.IsValid(cursor))
    {
        const auto* transform = world.GetComponent<Components::Transform>(cursor);
        // The hierarchy takes the child of an entity with no Transform as a root.
        if (transform == nullptr || ReadSimulatedPose(world, physics, cursor, pose))
            break;
        const bool canBeRootPose = cursor != entity && HasNewerWorldTransform(world, cursor);
        if (const auto* rootPose = canBeRootPose ? FindSyncedKinematicRootPose(world, cursor) : nullptr)
        {
            pose = *rootPose;
            break;
        }
        chain[count++] = transform;
        const auto* parent = world.GetComponent<Components::Parent>(cursor);
        cursor = parent ? parent->Entity : ECS::EntityHandle{};
    }
    while (count > 0u)
    {
        const Components::WorldTransform above = pose;
        Components::ComposeWorldPose(above, *chain[--count], pose);
    }
    return pose;
}

bool HoldsWrittenTransform(const Components::Transform& transform,
                           const Components::PhysicsWritebackRecord& record) noexcept
{
    // The first writeback of a body caches its scale; before that the record holds no Transform.
    return record.HasCachedWorldScale &&
           SamePoseBytes(transform.Position, transform.Basis, record.WrittenPosition, record.WrittenBasis);
}

bool HoldsRecordedPose(const Physics::Transform* interpolateFrom,
                       const Components::Transform& transform,
                       const Components::WorldTransform& worldTransform,
                       const Components::PhysicsWritebackRecord& record) noexcept
{
    return record.Valid &&
           (interpolateFrom == nullptr || SamePose(*interpolateFrom, record.AppliedPose)) &&
           HoldsWrittenTransform(transform, record) &&
           SamePoseBytes(worldTransform.Position, worldTransform.Basis,
                         record.WrittenWorldPosition, record.WrittenWorldBasis);
}

bool HoldsRecordedParentPose(const Components::WorldTransform& parentPose,
                             const Components::PhysicsWritebackRecord& record) noexcept
{
    return record.HasParent &&
           SamePoseBytes(parentPose.Position, parentPose.Basis,
                         record.ParentWorldPosition, record.ParentWorldBasis);
}

bool IsPoseAndTransformUnchanged(const Physics::Transform& current,
                                 const Physics::Transform* interpolateFrom,
                                 const Components::Transform& transform,
                                 const Components::WorldTransform& worldTransform,
                                 const Components::PhysicsWritebackRecord& record) noexcept
{
    return HoldsRecordedPose(interpolateFrom, transform, worldTransform, record) &&
           SamePose(current, record.AppliedPose);
}

bool HasLiveParentWorldTransform(const ECS::World& world,
                                 ECS::EntityHandle entity,
                                 const Components::Parent* parent)
{
    if (!parent || !parent->Entity.IsValid() || parent->Entity.Bits() == entity.Bits() ||
        !world.IsValid(parent->Entity))
    {
        return false;
    }
    return world.GetComponent<Components::WorldTransform>(parent->Entity) != nullptr;
}

PhysicsPoseWrite WritePhysicsPose(ECS::World& world,
                                  ECS::EntityHandle entity,
                                  const Physics::Transform& current,
                                  const Physics::Transform* interpolateFrom,
                                  float32 alpha,
                                  Components::Transform& transform,
                                  Components::WorldTransform& worldTransform,
                                  Components::PhysicsWritebackRecord& record,
                                  const Components::Parent* parent,
                                  ParentResolutionContext* resolutionContext)
{
    PhysicsPoseWrite write{};
    Components::WorldTransform resolvedParent{};
    const bool hasParent =
        parent != nullptr &&
        ResolveParentWorldTransform(world, alpha, entity, *parent, resolvedParent, *resolutionContext);
    const Components::WorldTransform* parentWorld = hasParent ? &resolvedParent : nullptr;

    if (IsUnchanged(current, interpolateFrom, transform, worldTransform, parentWorld, record))
        return write;

    const ECS::EntityHandle parentEntity = hasParent ? parent->Entity : ECS::EntityHandle{};
    const Mathematics::Vector3 worldScale =
        ResolveWorldScale(transform, worldTransform, parentEntity, parentWorld, record);
    const Components::Transform worldComposed = ComposeWorldFromPhysics(current, interpolateFrom, alpha, worldScale);
    const Components::WorldTransform placedWorld{worldComposed.Position, worldComposed.Basis};
    const Components::Transform localComposed = Components::LocalTransformUnder(placedWorld, parentWorld);

    // Each target is gated on its own bytes so unchanged components keep their version and dirty feed clean.
    if (!SameTransformComponentPose(transform, localComposed))
    {
        transform = localComposed;
        write.TransformWritten = true;
    }

    if (!SameWorldAndTransformPose(worldTransform, worldComposed))
    {
        worldTransform.Position = worldComposed.Position;
        worldTransform.Basis = worldComposed.Basis;
        // A direct WorldTransform write: bump Version and emit the dirty-feed entry so this frame's
        // consumers (Scene TLAS, motion vectors, GPUScene upload) see the move.
        Components::BumpWorldTransform(world, entity, worldTransform);
        write.WorldTransformWritten = true;
    }

    CommitWritebackRecord(current, interpolateFrom, localComposed, worldComposed, worldScale, parentEntity, parentWorld,
                          record);
    write.Composed = true;
    return write;
}

PhysicsPoseWrite WritePhysicsWorldPoseOnly(ECS::World& world,
                                           ECS::EntityHandle entity,
                                           const Physics::Transform& current,
                                           const Physics::Transform* interpolateFrom,
                                           float32 alpha,
                                           const Components::Transform& transform,
                                           Components::WorldTransform& worldTransform,
                                           const Components::PhysicsWritebackRecord& record,
                                           const Components::Parent& parent,
                                           ParentResolutionContext& resolutionContext)
{
    PhysicsPoseWrite write{};
    if (IsWorldPoseUnchanged(current, interpolateFrom, transform, worldTransform, record))
        return write;

    Mathematics::Vector3 worldScale = record.CachedWorldScale;
    const bool scaleIsRecorded =
        record.HasParent && record.HasCachedWorldScale && SameMatrixBytes(transform.Basis, record.WrittenBasis);
    if (!scaleIsRecorded)
    {
        Components::WorldTransform resolvedParent{};
        const bool hasParent =
            ResolveParentWorldTransform(world, alpha, entity, parent, resolvedParent, resolutionContext);
        worldScale = ResolveWorldScale(transform, worldTransform, parent.Entity, hasParent ? &resolvedParent : nullptr,
                                       record);
    }
    const Components::Transform worldComposed = ComposeWorldFromPhysics(current, interpolateFrom, alpha, worldScale);

    if (!SameWorldAndTransformPose(worldTransform, worldComposed))
    {
        worldTransform.Position = worldComposed.Position;
        worldTransform.Basis = worldComposed.Basis;
        Components::BumpWorldTransform(world, entity, worldTransform);
        write.WorldTransformWritten = true;
    }
    write.Composed = true;
    return write;
}

PhysicsPoseWrite WritePhysicsParentedLocalPose(ECS::World& world,
                                               ECS::EntityHandle entity,
                                               const Physics::Transform& current,
                                               const Physics::Transform* interpolateFrom,
                                               float32 alpha,
                                               Components::Transform& transform,
                                               Components::WorldTransform& worldTransform,
                                               Components::PhysicsWritebackRecord& record,
                                               const Components::Parent& parent,
                                               bool hadWorldPoseBeforePass1,
                                               ParentResolutionContext& resolutionContext)
{
    PhysicsPoseWrite write{};
    Components::WorldTransform resolvedParent{};
    const bool hasParent =
        ResolveParentWorldTransform(world, alpha, entity, parent, resolvedParent, resolutionContext);
    const Components::WorldTransform* parentWorld = hasParent ? &resolvedParent : nullptr;
    if (IsUnchanged(current, interpolateFrom, transform, worldTransform, parentWorld, record))
        return write;

    // Recompute against the fresh parentWorld so WorldTransform matches CachedWorldScale.
    const Mathematics::Vector3 worldScale =
        ResolveWorldScale(transform, worldTransform, parent.Entity, parentWorld, record, hadWorldPoseBeforePass1);
    const Components::Transform worldComposed = ComposeWorldFromPhysics(current, interpolateFrom, alpha, worldScale);
    if (!SameWorldAndTransformPose(worldTransform, worldComposed))
    {
        worldTransform.Position = worldComposed.Position;
        worldTransform.Basis = worldComposed.Basis;
        Components::BumpWorldTransform(world, entity, worldTransform);
        write.WorldTransformWritten = true;
    }

    const Components::WorldTransform placedWorld{worldComposed.Position, worldComposed.Basis};
    const Components::Transform localComposed = Components::LocalTransformUnder(placedWorld, parentWorld);

    if (!SameTransformComponentPose(transform, localComposed))
    {
        transform = localComposed;
        write.TransformWritten = true;
    }

    CommitWritebackRecord(current, interpolateFrom, localComposed, worldComposed, worldScale, parent.Entity, parentWorld,
                          record);
    write.Composed = true;
    return write;
}

bool WriteCharacterGround(const Physics::PhysicsWorld& physics, Components::CharacterController& controller)
{
    const bool grounded = physics.IsCharacterGrounded(controller.character);
    const Physics::Vector3 normal = physics.GetCharacterGroundNormal(controller.character);
    if (grounded == controller.grounded && Mathematics::SameBits(normal.x, controller.groundNormalX) &&
        Mathematics::SameBits(normal.y, controller.groundNormalY) &&
        Mathematics::SameBits(normal.z, controller.groundNormalZ))
    {
        return false;
    }
    controller.grounded = grounded;
    controller.groundNormalX = normal.x;
    controller.groundNormalY = normal.y;
    controller.groundNormalZ = normal.z;
    return true;
}

ECS::EntityHandle FindCharacterGround(const Physics::PhysicsWorld& physics,
                                      const Components::CharacterController& controller)
{
    // PhysicsECS stores the entity of a body as its handle's Bits() in the user data.
    return ECS::EntityHandle::FromBits(physics.GetCharacterGroundUserData(controller.character));
}

} // namespace GameEngine::PhysicsECS
