#pragma once

#include "Physics/PhysicsConstraints.h"
#include "Physics/PhysicsEvents.h"
#include "Physics/PhysicsQuery.h"
#include "Physics/PhysicsShapes.h"
#include "Physics/PhysicsTypes.h"

#include <span>
#include <utility>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::Physics
{
class IPhysicsBackend
{
public:
    virtual ~IPhysicsBackend() = default;

    // `pool` may be null; see PhysicsWorld's constructor.
    virtual bool Initialize(const PhysicsWorldSettings& settings, JobSystem::WorkStealingThreadPool* pool) = 0;
    virtual void Shutdown() = 0;

    virtual void Step(float32 deltaTime, int32 collisionSteps) = 0;
    virtual void OptimizeBroadphase() = 0;

    // Shapes
    virtual ShapeHandle CreateShape(const ShapeDefinition& definition, const Vector3& bakedScale) = 0;
    // The heightfield build a job runs off the frame thread (a 1025^2 build is tens of
    // milliseconds); CreateShape(PreparedHeightFieldShapeDef) registers its result. Never null.
    virtual HeightFieldShapeBuilder GetHeightFieldShapeBuilder() const = 0;
    virtual void DestroyShape(ShapeHandle shape) = 0;
    virtual bool IsShapeValid(ShapeHandle shape) const = 0;

    // In-place heightfield region update. allSamples is the FULL sample grid
    // (gridN x gridN, row-major) — the backend widens the region to block
    // boundaries and needs neighboring samples. Region is [x, x+sizeX) x
    // [z, z+sizeZ) in sample space. Takes the body because after mutating the
    // shape in place the backend must refresh the body's broadphase entry —
    // without it, raised terrain is invisible to collision until a full
    // rebuild. Returns false when the backend cannot update in place
    // (encode-range exceeded, unsupported) — caller falls back to
    // destroy+recreate.
    virtual bool UpdateHeightFieldRegion(BodyHandle body, ShapeHandle shape,
                                         const float32* allSamples, uint32 gridN,
                                         uint32 x, uint32 z,
                                         uint32 sizeX, uint32 sizeZ) = 0;

    // Wakes every dynamic and kinematic body whose bounding box meets the box, faces included; the test
    // is exact at any distance from the world origin. Required after ANY heightfield geometry change:
    // statics are not island members, so sleeping bodies never notice the ground moving.
    virtual void ActivateBodiesInAABB(const WorldBox& worldBox) = 0;

    // The dynamic bodies, asleep or awake, whose bounding box meets the box (the bodies
    // ActivateBodiesInAABB wakes, without the kinematic ones), each with its exact world-space bounds.
    // Clears outBodies first.
    virtual void GetDynamicBodiesInAABB(const WorldBox& worldBox, std::vector<BodyBounds>& outBodies) const = 0;

    // See PhysicsWorld::GetMovingBodyPoses. SetBodyTransform records each body it moves for it.
    virtual uint32 GetMovingBodyPoses(std::vector<BodyPose>& outBodies, MovedBodyRecord record) = 0;

    // The distance in meters at which two bodies start a contact. A body placed this far
    // above a surface comes to rest on it.
    virtual float32 GetContactDistance() const = 0;

    // Bodies
    virtual BodyHandle CreateBody(const BodySettings& settings) = 0;
    virtual void DestroyBody(BodyHandle body) = 0;
    virtual bool IsBodyValid(BodyHandle body) const = 0;

    virtual Transform GetBodyTransform(BodyHandle body) const = 0;
    virtual WorldBox GetBodyBounds(BodyHandle body) const = 0;
    virtual void SetBodyTransform(BodyHandle body, const Transform& transform, ActivationMode activation) = 0;
    virtual void MoveKinematic(BodyHandle body, const Transform& target, float32 deltaTime) = 0;

    virtual Vector3 GetLinearVelocity(BodyHandle body) const = 0;
    virtual void SetLinearVelocity(BodyHandle body, const Vector3& velocity) = 0;
    // The linear velocities of many bodies in one read, one entry per body: zero for a handle that names
    // no body. outVelocities.size() equals bodies.size().
    virtual void GetLinearVelocities(std::span<const BodyHandle> bodies, std::span<Vector3> outVelocities) const = 0;

    virtual Vector3 GetAngularVelocity(BodyHandle body) const = 0;
    virtual void SetAngularVelocity(BodyHandle body, const Vector3& velocity) = 0;

    // Continuous forces/torques accumulate and apply during the next Step;
    // impulses change velocity immediately. The "AtPosition" variants apply at
    // a world-space point, producing torque (used for buoyancy at probe points).
    virtual void AddForce(BodyHandle body, const Vector3& force) = 0;
    virtual void AddForceAtPosition(BodyHandle body, const Vector3& force, const WorldPosition& worldPosition) = 0;
    virtual void AddTorque(BodyHandle body, const Vector3& torque) = 0;
    virtual void AddImpulse(BodyHandle body, const Vector3& impulse) = 0;
    virtual void AddImpulseAtPosition(BodyHandle body, const Vector3& impulse, const WorldPosition& worldPosition) = 0;

    // Characters. Capsule is created by the backend from CharacterSettings;
    // there is no separate shape handle. Motor selects kinematic vs dynamic.
    virtual CharacterHandle CreateCharacter(const CharacterSettings& settings) = 0;
    virtual void DestroyCharacter(CharacterHandle character) = 0;
    virtual bool IsCharacterValid(CharacterHandle character) const = 0;

    virtual Transform GetCharacterTransform(CharacterHandle character) const = 0;
    virtual void SetCharacterPosition(CharacterHandle character, const WorldPosition& position) = 0;
    virtual void SetCharacterRotation(CharacterHandle character, const Quaternion& rotation) = 0;

    virtual Vector3 GetCharacterLinearVelocity(CharacterHandle character) const = 0;
    virtual void SetCharacterLinearVelocity(CharacterHandle character, const Vector3& velocity) = 0;

    virtual bool IsCharacterGrounded(CharacterHandle character) const = 0;
    virtual Vector3 GetCharacterGroundNormal(CharacterHandle character) const = 0;
    virtual Vector3 GetCharacterGroundVelocity(CharacterHandle character) const = 0;
    virtual uint64 GetCharacterGroundUserData(CharacterHandle character) const = 0;

    // Queries
    virtual bool RayCast(const RayCastQuery& query, RayCastResult& outResult) const = 0;
    virtual bool RayCastAll(const RayCastQuery& query, std::vector<RayCastResult>& outResults, uint32 maxResults) const = 0;
    virtual bool BoxOverlap(const BoxOverlapQuery& query, std::vector<OverlapResult>& outResults, uint32 maxResults) const = 0;

    // Events (backend should buffer events and dispatch when asked)
    using ContactCallback = GameEngine::Function<void(const ContactEvent&)>;
    using TriggerCallback = GameEngine::Function<void(const TriggerEvent&)>;

    virtual void SetContactCallback(ContactCallback callback) = 0;
    virtual void SetTriggerCallback(TriggerCallback callback) = 0;
    virtual void ProcessEvents() = 0;
};

} // namespace GameEngine::Physics

