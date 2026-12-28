#pragma once

#include "Physics/PhysicsConstraints.h"
#include "Physics/PhysicsEvents.h"
#include "Physics/PhysicsQuery.h"
#include "Physics/PhysicsShapes.h"
#include "Physics/PhysicsTypes.h"

#include <memory>
#include <span>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::Physics
{
class IPhysicsBackend;

// Backend-agnostic physics world façade. Implementation is delegated to a backend
// (e.g. Jolt) selected at build time.
class PhysicsWorld
{
public:
    using ListenerId = uint64;

    // A step runs its jobs on `pool` (see PhysicsWorldSettings::numThreads). With a null pool, a step
    // runs on the stepping thread only. The pool must outlive the world.
    PhysicsWorld(const PhysicsWorldSettings& settings, JobSystem::WorkStealingThreadPool* pool);
    ~PhysicsWorld();

    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;
    PhysicsWorld(PhysicsWorld&&) noexcept;
    PhysicsWorld& operator=(PhysicsWorld&&) noexcept;

    // ---------------------------------------------------------------------
    // Simulation
    // ---------------------------------------------------------------------
    void Step(float32 deltaTime, int32 collisionSteps = 1);
    void OptimizeBroadphase();

    // ---------------------------------------------------------------------
    // Shapes
    // ---------------------------------------------------------------------
    ShapeHandle CreateShape(const ShapeDefinition& definition, const Vector3& bakedScale = Vector3(1, 1, 1));
    // The heightfield build a job runs for CreateShape(PreparedHeightFieldShapeDef); see IPhysicsBackend.
    // Never null: a world without a backend (moved from) hands out a builder that fails every build.
    HeightFieldShapeBuilder GetHeightFieldShapeBuilder() const;
    void DestroyShape(ShapeHandle shape);
    bool IsShapeValid(ShapeHandle shape) const;

    // In-place heightfield region update; see IPhysicsBackend for contract.
    // Returns false when the backend cannot update in place — caller falls
    // back to the destroy+recreate path.
    bool UpdateHeightFieldRegion(BodyHandle body, ShapeHandle shape,
                                 const float32* allSamples, uint32 gridN,
                                 uint32 x, uint32 z,
                                 uint32 sizeX, uint32 sizeZ);

    /// Wakes every dynamic and kinematic body whose bounding box meets `worldBox`, faces included. The test
    /// is exact at any distance from the world origin. Call it after a heightfield's geometry changes: a
    /// sleeping body does not notice that the ground moved.
    void ActivateBodiesInAABB(const WorldBox& worldBox);

    /// The dynamic bodies, asleep or awake, whose bounding box meets `worldBox` (the bodies
    /// ActivateBodiesInAABB wakes, without the kinematic ones), each with its exact world-space bounds.
    /// Clears `outBodies` first.
    void GetDynamicBodiesInAABB(const WorldBox& worldBox, std::vector<BodyBounds>& outBodies) const;

    /// The pose and user data of each awake body, dynamic and kinematic, then of each body that SetBodyTransform
    /// moved since the record of moves was last cleared, asleep or static included; a body can be in both parts.
    /// Returns the count of the awake part. One pass locks each body mutex once; MovedBodyRecord::Clear also empties
    /// the record. Call it outside a step. It clears `outBodies` first and allocates only when it grows.
    uint32 GetMovingBodyPoses(std::vector<BodyPose>& outBodies, MovedBodyRecord record);

    /// The distance in meters at which two bodies start a contact. A body placed this far above a
    /// surface comes to rest on it.
    float32 GetContactDistance() const;

    // ---------------------------------------------------------------------
    // Bodies
    // ---------------------------------------------------------------------
    BodyHandle CreateBody(const BodySettings& settings);
    /// Removes the body. The next step wakes the bodies that sleep in contact with it, so they fall. A trigger wakes
    /// nothing, and neither does a body on a layer that does not collide with the sleeper.
    void DestroyBody(BodyHandle body);
    bool IsBodyValid(BodyHandle body) const;

    Transform GetBodyTransform(BodyHandle body) const;
    /// The exact world-space bounds of the body, or an empty box at the origin when the handle names no body.
    WorldBox GetBodyBounds(BodyHandle body) const;
    /// Teleports the body. The world records the body until GetMovingBodyPoses clears the record, so the physics
    /// systems draw the new pose in the frame of the move, also for a static body or a body left asleep. Safe
    /// beside other body edits on other threads: the body's own mutex guards the move and its record. It does not
    /// wake the bodies that sleep on it. MoveKinematic does, or call ActivateBodiesInAABB for the place it leaves, with
    /// a box a few centimeters larger than the body on each side.
    void SetBodyTransform(BodyHandle body, const Transform& transform, ActivationMode activation = ActivationMode::Activate);
    /// Moves a kinematic body to `target` over `deltaTime` seconds of steps by giving it the velocity that
    /// reaches the pose, so the dynamic bodies it touches are pushed and carried. SetBodyTransform teleports.
    /// The velocity stays until the next call: a move to the pose the body is at stops it.
    void MoveKinematic(BodyHandle body, const Transform& target, float32 deltaTime);

    Vector3 GetLinearVelocity(BodyHandle body) const;
    void SetLinearVelocity(BodyHandle body, const Vector3& velocity);
    /// The linear velocities of `bodies` in meters a second, one entry per body: GetLinearVelocity for a
    /// reader of many bodies, in one read that locks each body mutex once, not each body. A handle that
    /// names no body reads zero. `outVelocities` has the size of `bodies`.
    void GetLinearVelocities(std::span<const BodyHandle> bodies, std::span<Vector3> outVelocities) const;

    Vector3 GetAngularVelocity(BodyHandle body) const;
    void SetAngularVelocity(BodyHandle body, const Vector3& velocity);

    // Forces/torques accumulate and apply during the next Step(); impulses
    // change velocity immediately. The "AtPosition" variants apply at a
    // world-space point (producing torque) — used for buoyancy at probe points.
    void AddForce(BodyHandle body, const Vector3& force);
    void AddForceAtPosition(BodyHandle body, const Vector3& force, const WorldPosition& worldPosition);
    void AddTorque(BodyHandle body, const Vector3& torque);
    void AddImpulse(BodyHandle body, const Vector3& impulse);
    void AddImpulseAtPosition(BodyHandle body, const Vector3& impulse, const WorldPosition& worldPosition);

    // ---------------------------------------------------------------------
    // Characters
    // ---------------------------------------------------------------------
    CharacterHandle CreateCharacter(const CharacterSettings& settings);
    void DestroyCharacter(CharacterHandle character);
    bool IsCharacterValid(CharacterHandle character) const;

    Transform GetCharacterTransform(CharacterHandle character) const;
    // Moves the character to `position` at once (a teleport or a respawn) and finds its ground there, so
    // IsCharacterGrounded tells the new place before the next step. The velocity stays, but the velocity of the old
    // ground does not, and the move that the ground at the new place is making, or makes before the next step, does not
    // move the character. So a ground and a character that are put elsewhere together arrive together. Game code moves an
    // entity's character with PhysicsECS::Script::SetCharacterPosition, which also writes its Transform. Like
    // SetBodyTransform, it does not wake a body that sleeps on the character.
    void SetCharacterPosition(CharacterHandle character, const WorldPosition& position);
    // Turns the character to `rotation` at once, in place. The writeback of its controller draws the new turn.
    void SetCharacterRotation(CharacterHandle character, const Quaternion& rotation);

    // Relative to the ground. A step moves the character by this velocity and by the way of its ground. In the air, the
    // character keeps the speed of the ground that it left, until it lands.
    Vector3 GetCharacterLinearVelocity(CharacterHandle character) const;
    void SetCharacterLinearVelocity(CharacterHandle character, const Vector3& velocity);

    bool IsCharacterGrounded(CharacterHandle character) const;
    Vector3 GetCharacterGroundNormal(CharacterHandle character) const;
    // The velocity that the ground gave the character in the last step. In the air, the velocity of the ground that it
    // left, less the part that a wall stopped. With GetCharacterLinearVelocity it is the velocity in the world.
    Vector3 GetCharacterGroundVelocity(CharacterHandle character) const;
    // BodySettings::userData of the body that the character stands on, or 0 in the air.
    uint64 GetCharacterGroundUserData(CharacterHandle character) const;

    // ---------------------------------------------------------------------
    // Queries
    // ---------------------------------------------------------------------
    /// The nearest body along `query.ray` within `query.maxDistance` that `query.filter` sees.
    /// False, with an empty result, when there is none.
    bool RayCast(const RayCastQuery& query, RayCastResult& outResult) const;
    /// Every body along the ray that `query.filter` sees, nearest first (bodies at the same
    /// distance in a fixed order, by body), each once at its nearest hit (a mesh the ray crosses
    /// several times is one result), at most `maxResults` of them.
    /// `maxResults` 0 asks for none: false with an empty list, as BoxOverlap. True when any is hit.
    bool RayCastAll(const RayCastQuery& query, std::vector<RayCastResult>& outResults, uint32 maxResults = 64) const;
    bool BoxOverlap(const BoxOverlapQuery& query, std::vector<OverlapResult>& outResults, uint32 maxResults = 64) const;

    // ---------------------------------------------------------------------
    // Events
    // ---------------------------------------------------------------------
    using ContactCallback = GameEngine::Function<void(const ContactEvent&)>;
    using TriggerCallback = GameEngine::Function<void(const TriggerEvent&)>;

    // Add/remove listeners. Multiple listeners can be registered; they are invoked in registration order.
    // If no listeners exist, the backend will not generate/dispatch events.
    ListenerId AddContactListener(ContactCallback callback);
    ListenerId AddTriggerListener(TriggerCallback callback);
    void RemoveContactListener(ListenerId id);
    void RemoveTriggerListener(ListenerId id);
    void ClearContactListeners();
    void ClearTriggerListeners();

    // Convenience (back-compat): replaces all listeners with a single callback.
    void SetContactCallback(ContactCallback callback);
    void SetTriggerCallback(TriggerCallback callback);
    void ProcessEvents();

    // Diagnostic counters for the Monitors panel.
    uint32 GetBodyCount() const { return m_BodyCount; }
    uint32 GetContactPairCount() const { return m_LastContactPairCount; }

private:
    void UpdateBackendEventCallbacks();

    std::unique_ptr<IPhysicsBackend> m_Backend;
    std::vector<std::pair<ListenerId, ContactCallback>> m_ContactListeners;
    std::vector<std::pair<ListenerId, TriggerCallback>> m_TriggerListeners;
    ListenerId m_NextListenerId = 1;

    uint32 m_BodyCount = 0;
    uint32 m_LastContactPairCount = 0;
    uint32 m_AccumContactPairs = 0;
};

} // namespace GameEngine::Physics

