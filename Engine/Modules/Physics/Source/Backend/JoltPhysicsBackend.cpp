#include "Physics/Backend/JoltPhysicsBackend.h"

#include "JoltPoolJobSystem/JoltPoolJobSystem.h"
#include "SleepersToWake.h"
#include "CharacterGroundListener.h"
#include "DynamicCharacterContacts.h"
#include "JobSystem/ConcurrentQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>

#include <Jolt/Jolt.h>
#include <Jolt/RegisterTypes.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>

#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/MotionType.h>
#include <Jolt/Physics/EActivation.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>

#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/Collision/Shape/PlaneShape.h>
#include <Jolt/Physics/Collision/Shape/ScaledShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Character/Character.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Collision/ShapeFilter.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseQuery.h>
#include <Jolt/Physics/Body/BodyLock.h>

#include "GenerationalVector/GenerationalVector.h"

namespace GameEngine::Physics
{
namespace
{
// The encode range pad of a heightfield, as a fraction of its sample span on each end: an edit inside it
// goes in place, and a larger pad makes the 16-bit height step coarser. A flat grid has no span and takes
// HeightFieldShapeDef's height band instead.
constexpr float32 kHeightFieldRangeHeadroom = 0.25f;

// A grounded character that moves up from the ground faster than this, in m/s, keeps its
// vertical velocity (a jump). A slower one takes the ground's vertical velocity.
constexpr float32 kJumpSpeedThreshold = 0.1f;
// A move of a kinematic body puts the body elsewhere, and takes no character along, when it changes the velocity by more
// than both of these. The first, in m/s, is a jump of 0.33 m from rest at 60 steps in a second. The second is a multiple
// of the speed before. A script that moves a body once in each frame gives it up to 3.75 times its speed (0.25 s in four
// steps), and this must not throw its characters off. So a body with 10 m/s takes them along on a jump of up to 0.5 m.
constexpr float kPutElsewhereSpeedChange = 20.0f;
constexpr float kPutElsewhereSpeedRatio = 3.0f;
// In the air, a character that is slower than asked by more than this, in m/s, has met a wall.
constexpr float kLostAtWallSpeed = 0.1f;

// Broadphase layers (keep minimal for initial integration).
namespace BroadPhaseLayers
{
static constexpr JPH::BroadPhaseLayer Static{0};
static constexpr JPH::BroadPhaseLayer Dynamic{1};
static constexpr uint32 kNum = 2;
} // namespace BroadPhaseLayers

class GE_BroadPhaseLayerInterface final : public JPH::BroadPhaseLayerInterface
{
public:
    uint32 GetNumBroadPhaseLayers() const override { return BroadPhaseLayers::kNum; }

    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer inLayer) const override
    {
        // Simple mapping: treat layer 0 as static, everything else dynamic for now.
        return (inLayer == 0) ? BroadPhaseLayers::Static : BroadPhaseLayers::Dynamic;
    }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer inLayer) const override
    {
        switch (inLayer.GetValue())
        {
        case 0:
            return "Static";
        case 1:
            return "Dynamic";
        default:
            return "Unknown";
        }
    }
#endif
};

class GE_ObjectVsBroadPhaseLayerFilter final : public JPH::ObjectVsBroadPhaseLayerFilter
{
public:
    void SetMasks(const uint32* masks) { m_Masks = masks; }

    bool ShouldCollide(JPH::ObjectLayer inLayer1, JPH::BroadPhaseLayer inLayer2) const override
    {
        if (!m_Masks)
            return true;

        const uint32 l = static_cast<uint32>(inLayer1);
        if (l >= kMaxCollisionLayers)
            return false;

        const uint32 row = m_Masks[l];

        // With our current broadphase mapping:
        // - object layer 0 => BroadPhaseLayers::Static
        // - everything else => BroadPhaseLayers::Dynamic
        if (inLayer2 == BroadPhaseLayers::Static)
        {
            return (row & (1u << static_cast<uint32>(Layers::Static))) != 0u;
        }

        // Dynamic broadphase: collide with any non-static layer.
        const uint32 nonStaticMask = row & ~1u;
        return nonStaticMask != 0u;
    }

private:
    const uint32* m_Masks = nullptr;
};

class GE_ObjectLayerPairFilter final : public JPH::ObjectLayerPairFilter
{
public:
    void SetMasks(const uint32* masks) { m_Masks = masks; }

    bool ShouldCollide(JPH::ObjectLayer inObject1, JPH::ObjectLayer inObject2) const override
    {
        if (!m_Masks)
            return true;

        const uint32 a = static_cast<uint32>(inObject1);
        const uint32 b = static_cast<uint32>(inObject2);
        if (a >= kMaxCollisionLayers || b >= kMaxCollisionLayers)
            return false;

        const uint32 bitB = (1u << b);
        const uint32 bitA = (1u << a);
        return ((m_Masks[a] & bitB) != 0u) && ((m_Masks[b] & bitA) != 0u);
    }

private:
    const uint32* m_Masks = nullptr;
};

// Builds a Jolt heightfield from samples, with the encode range padded so in-place edits
// (UpdateHeightFieldRegion) can raise or lower past the initial min/max without a full rebuild.
// Touches no world state, so any thread may call it.
static_assert(kHeightFieldNoCollision == JPH::HeightFieldShapeConstants::cNoCollisionValue,
              "a hole sample of a HeightFieldShapeDef is Jolt's no-collision value");

JPH::ShapeRefC BuildHeightFieldShape(const HeightFieldShapeDef& d)
{
    if (d.Samples.empty() || d.SampleCount == 0)
        return {};

    // Jolt HeightFieldShapeSettings expects a flat float array of NxN samples.
    // The offset and scale map from sample-space to world-space.
    JPH::HeightFieldShapeSettings settings(
        d.Samples.data(),
        JPH::Vec3(d.Offset.x, d.Offset.y, d.Offset.z),
        JPH::Vec3(d.Scale.x, d.Scale.y, d.Scale.z),
        d.SampleCount);

    float32 rawMin = std::numeric_limits<float32>::max();
    float32 rawMax = std::numeric_limits<float32>::lowest();
    for (const float32 s : d.Samples)
    {
        if (s == JPH::HeightFieldShapeConstants::cNoCollisionValue)
            continue;
        rawMin = std::min(rawMin, s);
        rawMax = std::max(rawMax, s);
    }
    if (rawMin == rawMax && d.HeightBandMin < d.HeightBandMax)
    {
        // A flat grid has no span to pad: it takes the band its source declares.
        settings.mMinHeightValue = std::min(rawMin, d.HeightBandMin);
        settings.mMaxHeightValue = std::max(rawMax, d.HeightBandMax);
    }
    else if (rawMin <= rawMax)
    {
        const float32 pad = (rawMax - rawMin) * kHeightFieldRangeHeadroom;
        settings.mMinHeightValue = rawMin - pad;
        settings.mMaxHeightValue = rawMax + pad;
    }

    JPH::ShapeSettings::ShapeResult res = settings.Create();
    if (res.HasError())
    {
        Logger::Log::Error("[Physics] Failed to create heightfield shape: {}", res.GetError().c_str());
        return {};
    }
    JPH::ShapeRefC shape = res.Get();
    const JPH::AABox bounds = shape->GetLocalBounds();
    Logger::Log::Info("[Physics] Heightfield shape created: bounds min=[{:.1f},{:.1f},{:.1f}] max=[{:.1f},{:.1f},{:.1f}]",
        bounds.mMin.GetX(), bounds.mMin.GetY(), bounds.mMin.GetZ(),
        bounds.mMax.GetX(), bounds.mMax.GetY(), bounds.mMax.GetZ());
    return shape;
}

// A heightfield built by PrepareJoltHeightFieldShape, with the mapping UpdateHeightFieldRegion needs.
class JoltPreparedHeightFieldShape final : public PreparedHeightFieldShape
{
public:
    JPH::ShapeRefC Shape;
    float32 OffsetY = 0.0f;
    float32 ScaleY = 1.0f;
};

// The backend's HeightFieldShapeBuilder: Jolt's factory and allocators are process-wide and
// outlive every backend, so a job may run this after its world shut down.
std::shared_ptr<const PreparedHeightFieldShape> PrepareJoltHeightFieldShape(const HeightFieldShapeDef& definition)
{
    JPH::ShapeRefC shape = BuildHeightFieldShape(definition);
    if (!shape)
        return nullptr;
    auto prepared = std::make_shared<JoltPreparedHeightFieldShape>();
    prepared->Shape = std::move(shape);
    prepared->OffsetY = definition.Offset.y;
    prepared->ScaleY = definition.Scale.y;
    return prepared;
}

JPH::RVec3 ToJoltPos(const WorldPosition& p)
{
    return JPH::RVec3(p.X, p.Y, p.Z);
}

WorldPosition FromJoltPos(JPH::RVec3Arg p)
{
    return WorldPosition{p.GetX(), p.GetY(), p.GetZ()};
}

Vector3 FromJoltVec3(JPH::Vec3Arg v)
{
    return Vector3(static_cast<float32>(v.GetX()),
                   static_cast<float32>(v.GetY()),
                   static_cast<float32>(v.GetZ()));
}

Transform FromJoltPose(JPH::RVec3Arg position, JPH::QuatArg rotation)
{
    Transform out{};
    out.position = FromJoltPos(position);
    out.rotation = Quaternion(static_cast<float32>(rotation.GetW()), static_cast<float32>(rotation.GetX()),
                              static_cast<float32>(rotation.GetY()), static_cast<float32>(rotation.GetZ()));
    return out;
}

// A body that FindBodiesInBox gives: its id, its exact world bounds and whether it is dynamic.
struct BodyInBox
{
    JPH::BodyID Id{};
    WorldBox Bounds{};
    bool IsDynamic = false;
};

// The exact world bounds of `body`: the shape's box about the center of mass, from the rotation alone,
// at the center of mass in double. The bounds that the body stores are 32-bit world values, rounded outward.
WorldBox ExactBodyBounds(const JPH::Body& body)
{
    const JPH::AABox aboutCenterOfMass =
        body.GetShape()->GetWorldSpaceBounds(JPH::Mat44::sRotation(body.GetRotation()), JPH::Vec3::sOne());
    return WorldBox{FromJoltPos(body.GetCenterOfMassPosition() + aboutCenterOfMass.GetCenter()),
                    FromJoltVec3(aboutCenterOfMass.GetExtent())};
}

// True when the two boxes share a point, faces included. Each axis compares in double.
bool BoxesMeet(const WorldBox& a, const WorldBox& b)
{
    return std::abs(a.Center.X - b.Center.X) <= static_cast<double>(a.HalfExtents.x) + b.HalfExtents.x &&
           std::abs(a.Center.Y - b.Center.Y) <= static_cast<double>(a.HalfExtents.y) + b.HalfExtents.y &&
           std::abs(a.Center.Z - b.Center.Z) <= static_cast<double>(a.HalfExtents.z) + b.HalfExtents.z;
}

// The dynamic and kinematic bodies whose exact bounds meet `box`. The broad phase holds 32-bit boxes:
// it takes `box` with each face rounded outward, and each body that it gives is tested again in double.
std::vector<BodyInBox> FindBodiesInBox(const JPH::PhysicsSystem& physicsSystem, const WorldBox& box)
{
    const JPH::RVec3 center = ToJoltPos(box.Center);
    const JPH::Vec3 halfExtents(box.HalfExtents.x, box.HalfExtents.y, box.HalfExtents.z);
    const JPH::AABox roundedOutward(center - halfExtents, center + halfExtents);
    JPH::AllHitCollisionCollector<JPH::CollideShapeBodyCollector> collector;
    // Static bodies cannot wake: only the dynamic broad-phase layer is read.
    physicsSystem.GetBroadPhaseQuery().CollideAABox(roundedOutward, collector,
                                                    JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::Dynamic),
                                                    JPH::ObjectLayerFilter{});
    std::vector<BodyInBox> found;
    found.reserve(collector.mHits.size());
    for (const JPH::BodyID id : collector.mHits)
    {
        const JPH::BodyLockRead lock(physicsSystem.GetBodyLockInterface(), id);
        if (!lock.Succeeded())
            continue;
        const JPH::Body& body = lock.GetBody();
        const WorldBox bounds = ExactBodyBounds(body);
        if (BoxesMeet(box, bounds))
            found.push_back({id, bounds, body.IsDynamic()});
    }
    return found;
}

} // namespace

struct JoltPhysicsBackend::Impl
{
    enum class RawEventType : uint8
    {
        ContactAdded,
        ContactPersisted,
        ContactRemoved,
    };

    struct RawEvent
    {
        RawEventType type = RawEventType::ContactPersisted;
        JPH::SubShapeIDPair pair{};
        JPH::BodyID body1{};
        JPH::BodyID body2{};
        uint64 userData1 = 0;
        uint64 userData2 = 0;
        bool isSensor = false;
        bool body1IsSensor = false;
        bool body2IsSensor = false;
        WorldPosition point{};
        Vector3 normal{0.0f, 1.0f, 0.0f};
    };

    struct CachedPair
    {
        JPH::BodyID body1{};
        JPH::BodyID body2{};
        BodyHandle handle1{};
        BodyHandle handle2{};
        uint64 userData1 = 0;
        uint64 userData2 = 0;
        bool isSensor = false;
        bool body1IsSensor = false;
        bool body2IsSensor = false;
        WorldPosition lastPoint{};
        Vector3 lastNormal{0.0f, 1.0f, 0.0f};
    };

    class GE_ContactListener final : public JPH::ContactListener
    {
    public:
        explicit GE_ContactListener(Impl& impl)
            : m_Impl(impl)
        {
        }

        void OnContactAdded(const JPH::Body& inBody1,
                            const JPH::Body& inBody2,
                            const JPH::ContactManifold& inManifold,
                            JPH::ContactSettings& ioSettings) override
        {
            m_Impl.KeepCharacterFromDrivingItsGround(inBody1, inBody2, inManifold, ioSettings);
            m_Impl.KeepGroundFromPressingCharacter(inBody1, inBody2, inManifold, ioSettings);
            m_Impl.OnContact(inBody1, inBody2, inManifold, ioSettings, RawEventType::ContactAdded);
        }

        void OnContactPersisted(const JPH::Body& inBody1,
                                const JPH::Body& inBody2,
                                const JPH::ContactManifold& inManifold,
                                JPH::ContactSettings& ioSettings) override
        {
            m_Impl.KeepCharacterFromDrivingItsGround(inBody1, inBody2, inManifold, ioSettings);
            m_Impl.KeepGroundFromPressingCharacter(inBody1, inBody2, inManifold, ioSettings);
            m_Impl.OnContact(inBody1, inBody2, inManifold, ioSettings, RawEventType::ContactPersisted);
        }

        void OnContactRemoved(const JPH::SubShapeIDPair& inSubShapePair) override
        {
            if (!m_Impl.HasAnyEventCallbacks())
                return;
            RawEvent e{};
            e.type = RawEventType::ContactRemoved;
            e.pair = inSubShapePair;
            e.body1 = inSubShapePair.GetBody1ID();
            e.body2 = inSubShapePair.GetBody2ID();
            m_Impl.rawEvents.enqueue(e);
        }

    private:
        Impl& m_Impl;
    };

    bool initialized = false;

    // Debug contract: in-place shape mutation (UpdateHeightFieldRegion) is
    // only safe while no query runs concurrently (Jolt documents the race).
    // Today's scheduler guarantees it (queries run in earlier waves; waves
    // are sequential); these counters make a future violation trip an assert
    // instead of producing torn reads. Relaxed atomics — negligible cost.
    mutable std::atomic<int32_t> activeQueryCount{0};

    // Jolt global init (Factory/Types)
    bool typesRegistered = false;

    // Runtime allocators/jobs
    std::unique_ptr<JPH::TempAllocatorImpl> tempAllocator;
    // jobSystem points at the one owner that is set: jobs on the engine pool, or on the stepping thread.
    JPH::Ref<JoltPoolJobSystem> poolJobSystem;
    std::unique_ptr<JPH::JobSystemSingleThreaded> steppingThreadJobSystem;
    JPH::JobSystem* jobSystem = nullptr;

    struct CharacterSlot
    {
        CharacterMotor motor = CharacterMotor::Kinematic;
        JPH::Ref<JPH::CharacterVirtual> kinematic;
        JPH::Ref<JPH::Character> dynamicChar;
        float32 maxStepHeight = 0.4f;
        float32 gravityScale = 1.0f;
        float32 radius = 0.4f;
        JPH::ObjectLayer layer = 2;
        // The part of the velocity that the ground gives. In the air it stays, until the character lands. The velocity
        // that callers read and write is without it.
        JPH::Vec3 carry = JPH::Vec3::sZero();
        // The body that the character stands on, and in the air the one that it left.
        JPH::BodyID lastGround;
        // The value of stepCount at the spawn or the last teleport.
        uint32 placedAtStep = 0u;
        // A caller gave a dynamic character a speed away from its ground, and it has not landed since.
        bool hasJumped = false;
        // The velocity of a dynamic character before the step.
        JPH::Vec3 askedVelocity = JPH::Vec3::sZero();
        // The velocity that gravity gives to a dynamic character in one step.
        JPH::Vec3 fallOfStep = JPH::Vec3::sZero();
        // The highest speed up, in m/s, that a dynamic character keeps after the step.
        float mostUpSpeed = std::numeric_limits<float>::max();
        // The part of the velocity of its ground that a wall or a roof keeps from a dynamic character. It stays while this
        // ground is in reach: a ground that crushes the character can be too deep in it to count as ground.
        JPH::Vec3 carryTakenBySolid = JPH::Vec3::sZero();
        // The velocities of the ground of a kinematic character before the step.
        JPH::Vec3 groundLinearBefore = JPH::Vec3::sZero();
        JPH::Vec3 groundAngularBefore = JPH::Vec3::sZero();

        JPH::CharacterBase* GetCharacter() const
        {
            return kinematic ? static_cast<JPH::CharacterBase*>(kinematic.GetPtr()) : dynamicChar.GetPtr();
        }
        bool IsOnGround() const
        {
            const JPH::CharacterBase* character = GetCharacter();
            return character && character->GetGroundState() == JPH::CharacterBase::EGroundState::OnGround;
        }
        JPH::RVec3 GetPosition() const { return kinematic ? kinematic->GetPosition() : dynamicChar->GetPosition(); }
        JPH::Vec3 GetVelocityOnGround() const
        {
            return (kinematic ? kinematic->GetLinearVelocity() : dynamicChar->GetLinearVelocity()) - carry;
        }
        void SetVelocityOnGround(JPH::Vec3Arg velocity)
        {
            if (kinematic)
                kinematic->SetLinearVelocity(velocity + carry);
            else
                dynamicChar->SetLinearVelocity(velocity + carry);
        }
    };

    // How a ground moves in one step: the velocity of one point of it, and its turn about the up axis in radians.
    struct GroundMotion
    {
        JPH::Vec3 Velocity = JPH::Vec3::sZero();
        float Yaw = 0.0f;
    };

    // The motion of `ground` over one step at the place of the character. A step turns the ground about its center, so
    // the character goes on an arc. `hasMoved` says that the step of the ground is done, and the character is still at the
    // place from before it.
    GroundMotion ComputeGroundMotion(const JPH::BodyID& ground, const CharacterSlot& slot, JPH::Vec3Arg up,
                                     float deltaTime, bool hasMoved) const
    {
        const JPH::BodyInterface& bodyInterface = physicsSystem.GetBodyInterface();
        GroundMotion motion;
        JPH::Vec3 turnSpeed;
        bodyInterface.GetLinearAndAngularVelocity(ground, motion.Velocity, turnSpeed);
        // A slow ground falls asleep at the end of a step, and has no velocity then. But it moved in this step.
        if (hasMoved && motion.Velocity == JPH::Vec3::sZero() && turnSpeed == JPH::Vec3::sZero())
        {
            motion.Velocity = slot.groundLinearBefore;
            turnSpeed = slot.groundAngularBefore;
        }
        const float speed = turnSpeed.Length();
        const float angle = speed * deltaTime;
        if (angle <= 1.0e-7f)
            return motion;
        JPH::Vec3 arm(slot.GetPosition() - bodyInterface.GetCenterOfMassPosition(ground));
        if (hasMoved)
            arm += motion.Velocity * deltaTime;
        motion.Velocity += (JPH::Quat::sRotation(turnSpeed / speed, angle) * arm - arm) / deltaTime;
        motion.Yaw = turnSpeed.Dot(up) * deltaTime;
        return motion;
    }

    // One MoveKinematic call: it holds until the next one, or until a call sets the velocity of the body. It can take
    // several steps.
    struct KinematicMove
    {
        enum class Kind : uint8
        {
            None,
            Motion,
            PutElsewhere,
        };
        // The value of stepCount at the call.
        uint32 BeganAtStep = 0u;
        float SpeedBeforeJump = 0.0f;
        Kind MoveKind = Kind::None;
    };

    // The body has the velocity of its new move, and these are the ones from before it.
    void NoteKinematicMove(const JPH::Body& body, JPH::Vec3Arg linearBefore, JPH::Vec3Arg angularBefore)
    {
        KinematicMove& move = moveByIndex[body.GetID().GetIndex()];
        const JPH::AABox bounds = body.GetShape()->GetLocalBounds();
        const float reach = JPH::Vec3::sMax(bounds.mMin.Abs(), bounds.mMax.Abs()).Length();
        const auto findSpeed = [reach](JPH::Vec3Arg linear, JPH::Vec3Arg angular)
        { return linear.Length() + angular.Length() * reach; };
        const JPH::Vec3 linear = body.GetLinearVelocity();
        const JPH::Vec3 angular = body.GetAngularVelocity();
        const float change = findSpeed(linear - linearBefore, angular - angularBefore);

        bool isMotion = false;
        if (move.MoveKind == KinematicMove::Kind::PutElsewhere)
        {
            // The body goes on as before the jump. Or it was no jump but the start of a fast motion, which goes on.
            const float speed = findSpeed(linear, angular);
            isMotion = speed - move.SpeedBeforeJump <= FindLargestChangeOfMotion(move.SpeedBeforeJump) ||
                       change <= std::max(kPutElsewhereSpeedChange, speed);
        }
        else
        {
            move.SpeedBeforeJump = findSpeed(linearBefore, angularBefore);
            isMotion = change <= FindLargestChangeOfMotion(move.SpeedBeforeJump);
        }
        move.BeganAtStep = stepCount;
        move.MoveKind = isMotion ? KinematicMove::Kind::Motion : KinematicMove::Kind::PutElsewhere;
    }

    static float FindLargestChangeOfMotion(float speedBefore)
    {
        return std::max(kPutElsewhereSpeedChange, kPutElsewhereSpeedRatio * speedBefore);
    }

    // A script can put a ground and a character elsewhere together. So the move of the ground that is on its way after a
    // spawn or a teleport takes the character nowhere.
    bool TakesCharacterAlong(const JPH::BodyID& ground, const CharacterSlot& slot) const
    {
        const KinematicMove& move = moveByIndex[ground.GetIndex()];
        switch (move.MoveKind)
        {
        case KinematicMove::Kind::PutElsewhere:
            return false;
        case KinematicMove::Kind::Motion:
            return move.BeganAtStep > slot.placedAtStep;
        case KinematicMove::Kind::None:
            break;
        }
        return stepCount > slot.placedAtStep;
    }

    // Takes the motion of the ground of a character that stands. Returns the yaw of the ground in this step. A ground
    // that is new, or that is put elsewhere, gives neither way nor speed.
    float FollowGround(CharacterSlot& slot, float deltaTime, bool hasGroundMoved) const
    {
        if (!slot.IsOnGround())
            return 0.0f;
        const JPH::CharacterBase& character = *slot.GetCharacter();
        const JPH::BodyID ground = character.GetGroundBodyID();
        slot.lastGround = ground;
        // From a ground that is gone the character keeps the speed, as from one that it left.
        if (!physicsSystem.GetBodyInterface().IsAdded(ground))
            return 0.0f;
        slot.carry = JPH::Vec3::sZero();
        if (!TakesCharacterAlong(ground, slot))
            return 0.0f;
        const GroundMotion motion = ComputeGroundMotion(ground, slot, character.GetUp(), deltaTime, hasGroundMoved);
        slot.carry = motion.Velocity;
        return motion.Yaw;
    }

    // The velocity of the way that a character goes with its ground before its own step, and the part of the velocity of
    // the ground that this step still makes.
    struct WayWithGround
    {
        JPH::Vec3 Way = JPH::Vec3::sZero();
        JPH::Vec3 LeftForStep = JPH::Vec3::sZero();
        // The character goes out from under a ledge, and its ground goes into it meanwhile.
        bool GoesFromUnder = false;
        // The rest is for the step because a loose body is in the way. The character cannot go up on it, so it pushes it.
        bool PushesLooseBody = false;
    };

    // The first thing in the way of a character.
    struct SolidInWay
    {
        JPH::BodyID Body;
        // From the thing to the character.
        JPH::Vec3 Normal = JPH::Vec3::sZero();
        // How much of the way the character can go. It keeps its padding to the thing.
        float PartOfWay = 0.0f;
    };

    // The look goes with the ground. A character that stands begins on its ground, so the cast begins there. In the air this
    // body can be a wall as any other: a cabin that stops does not keep pace with the character.
    std::optional<SolidInWay> FindSolidInWay(const CharacterSlot& slot, JPH::Vec3Arg start, JPH::Vec3Arg way, float padding) const
    {
        return FindSolidInWay(slot, start, way, padding,
                              WallsBesideGround(slot.IsOnGround() ? slot.lastGround : JPH::BodyID(), slot.GetPosition(),
                                                slot.carry,
                                                slot.dynamicChar ? slot.dynamicChar->GetBodyID() : JPH::BodyID()));
    }

    // `way` is in meters. The look begins at `start`, an offset from the place of the character, and sees a padding more
    // than the way.
    std::optional<SolidInWay> FindSolidInWay(const CharacterSlot& slot, JPH::Vec3Arg start, JPH::Vec3Arg way, float padding,
                                             const JPH::BodyFilter& bodyFilter) const
    {
        const JPH::Shape* const shape = slot.GetCharacter()->GetShape();
        const JPH::RMat44 centerOfMass = slot.kinematic
                                             ? slot.kinematic->GetCenterOfMassTransform()
                                             : slot.dynamicChar->GetWorldTransform().PreTranslated(shape->GetCenterOfMass());
        const float length = way.Length() + padding;
        const JPH::Vec3 direction = way.Normalized();
        // sFromWorldTransform would add the center of mass, half the height of the character, a second time.
        const JPH::RShapeCast cast(shape, JPH::Vec3::sOne(), centerOfMass.PostTranslated(start), length * direction);
        // With the true direction of an overlap at the start, the library leaves out a body behind the character.
        JPH::ShapeCastSettings settings;
        settings.mReturnDeepestPoint = true;
        FirstThingInWay solid(direction);
        physicsSystem.GetNarrowPhaseQuery().CastShape(
            cast, settings, slot.GetPosition(), solid, physicsSystem.GetDefaultBroadPhaseLayerFilter(slot.layer),
            physicsSystem.GetDefaultLayerFilter(slot.layer), bodyFilter);
        if (!solid.HadHit())
            return std::nullopt;
        const JPH::Vec3 normal = -solid.mHit.mPenetrationAxis.NormalizedOr(direction);
        const float intoSolid = -normal.Dot(direction);
        const float room = solid.mHit.mFraction * length * intoSolid - padding;
        return SolidInWay{.Body = solid.mHit.mBodyID2,
                          .Normal = normal,
                          .PartOfWay = room > 0.0f ? std::min(room / (intoSolid * way.Length()), 1.0f) : 0.0f};
    }

    // A roof, or a wall that leans over the character. A step up brings the character only nearer to it.
    static bool LeansOver(const CharacterSlot& slot, const SolidInWay& solid)
    {
        // About 6 degrees. The normal of an upright wall goes down only by rounding, and a low one can be a stair.
        constexpr float kLeastNormalDown = 0.1f;
        return solid.Normal.Dot(slot.GetCharacter()->GetUp()) < -kLeastNormalDown;
    }

    // A ramp, or a thing that is not higher than a step.
    bool CanGoUpOn(const CharacterSlot& slot, const SolidInWay& solid, JPH::Vec3Arg start, JPH::Vec3Arg way, float padding) const
    {
        if (LeansOver(slot, solid))
            return false;
        const JPH::CharacterBase& character = *slot.GetCharacter();
        if (!character.IsSlopeTooSteep(solid.Normal))
            return true;
        if (slot.maxStepHeight <= 0.0f)
            return false;
        // An edge that the round end of the character meets far down counts as walkable, as in the step.
        const JPH::Vec3 step = static_cast<float>(slot.maxStepHeight) * character.GetUp();
        const std::optional<SolidInWay> overStep = FindSolidInWay(slot, start + step, way, padding);
        return !overStep || !character.IsSlopeTooSteep(overStep->Normal);
    }

    bool IsLoose(const SolidInWay& solid) const
    {
        return physicsSystem.GetBodyInterface().GetMotionType(solid.Body) == JPH::EMotionType::Dynamic;
    }

    // False for all that a step of the character can go up on or push: a ramp, a stair or a loose crate.
    bool HoldsCharacter(const CharacterSlot& slot, const SolidInWay& solid, JPH::Vec3Arg start, JPH::Vec3Arg way,
                        float padding) const
    {
        return !IsLoose(solid) && !CanGoUpOn(slot, solid, start, way, padding);
    }

    // Returns the velocity on the surface of the ground that is next to `carry` and does not go into the solid thing. The
    // normals face the character. Between a solid thing and a ground that nearly face each other there is no such way.
    static std::optional<JPH::Vec3> KeepOffSolid(JPH::Vec3Arg carry, JPH::Vec3Arg groundNormal, JPH::Vec3Arg solidNormal)
    {
        const float intoSolid = -carry.Dot(solidNormal);
        if (intoSolid <= 0.0f)
            return carry;
        const JPH::Vec3 along = solidNormal - solidNormal.Dot(groundNormal) * groundNormal;
        const float alongSq = along.LengthSq();
        if (alongSq > 1.0e-6f)
        {
            const JPH::Vec3 way = carry + intoSolid / alongSq * along;
            if (way.LengthSq() <= kMostSpeedUp * kMostSpeedUp * carry.LengthSq())
                return way;
        }
        return std::nullopt;
    }

    // The solid thing wins, and the ground goes into the character.
    static JPH::Vec3 StopAtSolid(JPH::Vec3Arg carry, JPH::Vec3Arg solidNormal)
    {
        return carry - std::min(carry.Dot(solidNormal), 0.0f) * solidNormal;
    }

    struct FloorBelow
    {
        JPH::Vec3 Normal;
        // How far the floor is in the feet of the character, in meters.
        float Depth = 0.0f;
    };

    // The flattest contact with the ground. The library gives a kinematic character the average of all contacts, and the
    // edge of a curb would make a slope of a level floor.
    static FloorBelow FindFloorBelow(const CharacterSlot& slot)
    {
        FloorBelow below{.Normal = slot.GetCharacter()->GetGroundNormal()};
        if (!slot.kinematic)
            return below;
        const JPH::Vec3 up = slot.kinematic->GetUp();
        for (const JPH::CharacterContact& contact : slot.kinematic->GetActiveContacts())
        {
            if (!contact.mHadCollision || contact.mMotionTypeB != JPH::EMotionType::Kinematic ||
                slot.kinematic->IsSlopeTooSteep(contact.mContactNormal))
                continue;
            const float normalUp = contact.mContactNormal.Dot(up);
            below.Depth = std::max(below.Depth, -contact.mDistance * normalUp);
            if (normalUp > below.Normal.Dot(up))
                below.Normal = contact.mContactNormal;
        }
        return below;
    }

    // The first wall or rail of the ground, or of all that goes with it, in a way to the side. The floor is already in the
    // feet of the character, and it goes on up. So the look begins over the floor, and over a curb that is a step.
    std::optional<SolidInWay> FindPartOfGroundInWay(const CharacterSlot& slot, JPH::Vec3Arg start, JPH::Vec3Arg way,
                                                    float deltaTime, float padding) const
    {
        const JPH::Vec3 up = slot.GetCharacter()->GetUp();
        const float riseLeft = std::max((slot.carry * deltaTime - start).Dot(up), 0.0f);
        const float curb = static_cast<float>(std::max(slot.radius, slot.maxStepHeight));
        const JPH::Vec3 overFloor = start + (FindFloorBelow(slot).Depth + riseLeft + curb) * up;
        return FindSolidInWay(slot, overFloor, way, padding, PartsOfGround(slot.lastGround, slot.GetPosition(), slot.carry));
    }

    // The velocity to the side that takes a character out from under a ledge. It is zero under a roof that ends nowhere near,
    // and when a wall or a rail is in the way. The look goes around the character in rings, so the way is the shortest one,
    // also in a corner or below a floor of many parts.
    JPH::Vec3 FindWayFromUnder(const CharacterSlot& slot, JPH::Vec3Arg start, float deltaTime, float padding) const
    {
        constexpr int kRings = 4;
        constexpr int kDirections = 8;
        const JPH::CharacterBase& character = *slot.GetCharacter();
        const JPH::Vec3 up = character.GetUp();
        const float radius = static_cast<float>(slot.radius);
        const JPH::Vec3 floorNormal = FindFloorBelow(slot).Normal;
        for (int ring = 1; ring <= kRings; ++ring)
        {
            const float way = 0.5f * static_cast<float>(ring) * radius;
            const float speed = std::min(way / deltaTime, kMostSpeedUp * slot.carry.Length());
            JPH::Vec3 best = JPH::Vec3::sZero();
            float leastCover = std::numeric_limits<float>::max();
            for (int i = 0; i < kDirections; ++i)
            {
                const float angle = 2.0f * JPH::JPH_PI * static_cast<float>(i) / static_cast<float>(kDirections);
                const JPH::Vec3 direction = JPH::Quat::sRotation(up, angle) * up.GetNormalizedPerpendicular();
                const std::optional<SolidInWay> roof =
                    FindSolidInWay(slot, start + way * direction, radius * up, padding);
                const float cover = roof ? -roof->Normal.Dot(up) : 0.0f;
                // From a place where only its round head is below the edge, the character goes on beside the edge.
                if (cover >= leastCover ||
                    (roof && !KeepOffSolid(slot.carry, floorNormal, roof->Normal)))
                    continue;
                // The ground is no part of the look up, but its walls and rails are in the way to the side.
                if (!FindSolidInWay(slot, start, way * direction, padding) &&
                    !FindPartOfGroundInWay(slot, start, way * direction, deltaTime, padding))
                {
                    best = speed * direction;
                    leastCover = cover;
                }
            }
            if (!best.IsNearZero())
                return best;
        }
        return JPH::Vec3::sZero();
    }

    // The way of `velocity` from `start` up to the next thing. What does not hold the character there is for the step.
    WayWithGround FindWayToNext(const CharacterSlot& slot, JPH::Vec3Arg start, JPH::Vec3Arg velocity, float deltaTime,
                                float padding) const
    {
        if (velocity.IsNearZero())
            return {};
        const std::optional<SolidInWay> rail = FindPartOfGroundInWay(slot, start, velocity * deltaTime, deltaTime, padding);
        const JPH::Vec3 upToRail = rail ? rail->PartOfWay * velocity : JPH::Vec3(velocity);
        if (upToRail.IsNearZero())
            return {};
        const JPH::Vec3 whole = upToRail * deltaTime;
        const std::optional<SolidInWay> next = FindSolidInWay(slot, start, whole, padding);
        if (!next)
            return {.Way = upToRail};
        if (HoldsCharacter(slot, *next, start, whole, padding))
            return {.Way = next->PartOfWay * upToRail};
        const JPH::Vec3 up = slot.GetCharacter()->GetUp();
        return {.LeftForStep = upToRail - upToRail.Dot(up) * up,
                .PushesLooseBody = IsLoose(*next) && !CanGoUpOn(slot, *next, start, whole, padding)};
    }

    // The way with the ground when `solid` holds the character: up to it, and then beside it up to the next thing. Below a
    // ledge with no such way, or in a corner of two ledges, the character goes out from under them. In a corner of walls it
    // stops.
    WayWithGround FindWayBesideSolid(const CharacterSlot& slot, const SolidInWay& solid, float deltaTime, float padding) const
    {
        constexpr float kLeastPartUp = 0.01f;
        const JPH::Vec3 toSolid = solid.PartOfWay * slot.carry;
        const JPH::Vec3 start = toSolid * deltaTime;
        const JPH::Vec3 left = slot.carry - toSolid;
        const JPH::Vec3 floorNormal = FindFloorBelow(slot).Normal;
        const std::optional<JPH::Vec3> onGround = KeepOffSolid(left, floorNormal, solid.Normal);
        const JPH::Vec3 along = onGround.value_or(StopAtSolid(left, solid.Normal));
        WayWithGround beside = FindWayToNext(slot, start, along, deltaTime, padding);
        // The surface of a deck that goes along itself stays at its height, so it presses the character into nothing.
        const bool isFloorRising = left.Dot(floorNormal) > kLeastPartUp * left.Length();
        const JPH::Vec3 fromUnder = !onGround || (isFloorRising && beside.Way != along && LeansOver(slot, solid))
                                        ? FindWayFromUnder(slot, start, deltaTime, padding)
                                        : JPH::Vec3::sZero();
        if (!fromUnder.IsNearZero())
        {
            beside = FindWayToNext(slot, start, fromUnder, deltaTime, padding);
            beside.GoesFromUnder = true;
        }
        beside.Way += toSolid;
        return beside;
    }

    // The bodies step before a kinematic character, so a kinematic ground is already at its new place. The character goes
    // the whole way with it before its own step. Else it meets the ground at the new place but from its own old place: a
    // ramp has another height there, and a stair is not where the library looks for it. In the air, the same is true for
    // all that goes with the ground that the character left: the edge under its feet, or a crate that it jumps onto.
    // When a wall or a roof is in this way, a character on its ground stays on the surface, and goes on beside the solid
    // thing. The ground goes on under it.
    WayWithGround FindWayToGround(const CharacterSlot& slot, float deltaTime) const
    {
        const JPH::CharacterVirtual& character = *slot.kinematic;
        const bool isOnGround = slot.IsOnGround();
        // A loose ground gives its velocity in the step while the character stands on it. After the character left it, the
        // way is the same as from a kinematic one: the crate is already ahead, and the step alone would run into it.
        if (isOnGround && physicsSystem.GetBodyInterface().GetMotionType(slot.lastGround) != JPH::EMotionType::Kinematic)
            return {.LeftForStep = slot.carry};
        const JPH::Vec3 up = character.GetUp();
        // In the air, the step makes a way that only goes up or down, and stops at a roof.
        if (slot.carry.IsNearZero() || (!isOnGround && slot.carry == slot.carry.Dot(up) * up))
            return {.LeftForStep = slot.carry};

        const JPH::Vec3 whole = slot.carry * deltaTime;
        const float padding = isOnGround ? character.GetCharacterPadding() : 0.0f;
        const std::optional<SolidInWay> solid = FindSolidInWay(slot, JPH::Vec3::sZero(), whole, padding);
        if (!solid)
            return {.Way = slot.carry};
        if (!isOnGround)
            return {.LeftForStep = slot.carry};
        // At a wall, the step gets nothing of the velocity of the ground. On a deck that climbs, the character would go up
        // the slope of the deck with it, and the wall stops only the horizontal part.
        if (HoldsCharacter(slot, *solid, JPH::Vec3::sZero(), whole, padding))
            return FindWayBesideSolid(slot, *solid, deltaTime, padding);
        JPH::Vec3 way = KeepOffSolid(slot.carry, FindFloorBelow(slot).Normal, solid->Normal)
                            .value_or(StopAtSolid(slot.carry, solid->Normal));
        if (!way.IsNearZero() && FindSolidInWay(slot, JPH::Vec3::sZero(), way * deltaTime, 0.0f))
            way = JPH::Vec3::sZero();
        const JPH::Vec3 left = slot.carry - way;
        return {.Way = way,
                .LeftForStep = left - left.Dot(up) * up,
                .PushesLooseBody = IsLoose(*solid) && !CanGoUpOn(slot, *solid, JPH::Vec3::sZero(), whole, padding)};
    }

    // A dynamic character makes the way with its ground in the step of the bodies. The step sees a wall only from a short
    // way before it, so a fast ground would drive the character into the wall. And between a roof and a ground that nearly
    // face each other, the solver needs more iterations than it has. So here too the ground takes the character only up to
    // the solid thing, and on beside it.
    WayWithGround FindCarryBesideSolid(const CharacterSlot& slot, float deltaTime) const
    {
        if (!slot.IsOnGround() || slot.carry.IsNearZero() ||
            physicsSystem.GetBodyInterface().GetMotionType(slot.lastGround) != JPH::EMotionType::Kinematic)
            return {.Way = slot.carry};
        const JPH::Vec3 whole = slot.carry * deltaTime;
        const std::optional<SolidInWay> solid = FindSolidInWay(slot, JPH::Vec3::sZero(), whole, kRestingReach);
        if (!solid || !HoldsCharacter(slot, *solid, JPH::Vec3::sZero(), whole, kRestingReach))
            return {.Way = slot.carry};
        return FindWayBesideSolid(slot, *solid, deltaTime, kRestingReach);
    }

    // The edge of a ground that runs in under the round end of a dynamic character lifts it. This is no throw, so the
    // character keeps no more speed up than it asked for, or than the edge has.
    float FindMostUpSpeed(const CharacterSlot& slot) const
    {
        const JPH::Character& character = *slot.dynamicChar;
        if (character.GetGroundState() != JPH::CharacterBase::EGroundState::OnSteepGround ||
            physicsSystem.GetBodyInterface().GetMotionType(character.GetGroundBodyID()) != JPH::EMotionType::Kinematic)
            return std::numeric_limits<float>::max();
        const JPH::Vec3 up = character.GetUp();
        return std::max({(slot.askedVelocity + slot.fallOfStep).Dot(up), character.GetGroundVelocity().Dot(up), 0.0f});
    }

    static void LimitSpeedAlong(JPH::Character& character, JPH::Vec3Arg direction, float mostSpeed)
    {
        const float excess = character.GetLinearVelocity().Dot(direction) - mostSpeed;
        if (excess > 0.0f)
            character.AddLinearVelocity(-excess * direction);
    }

    // A ground that goes on at a wall or a roof still pushes the body of a dynamic character. The body gets a speed so that
    // the character did not ask for. With it, a lift would throw the character through a thin roof.
    static void LosePushOfGround(CharacterSlot& slot)
    {
        LimitSpeedAlong(*slot.dynamicChar, slot.dynamicChar->GetUp(), slot.mostUpSpeed);
        if (slot.carryTakenBySolid.IsNearZero())
            return;
        // A character that goes aside loses the way up and gets one to the side. It keeps no push along either of them.
        const JPH::Vec3 asked = slot.askedVelocity + slot.fallOfStep;
        const JPH::Vec3 up = slot.dynamicChar->GetUp();
        const JPH::Vec3 takenUp = slot.carryTakenBySolid.Dot(up) * up;
        // When it meets the side of a tile or a curb there, this one throws it up. It gets no more than the speed of the
        // ground.
        const float ofGround = (slot.carry + slot.carryTakenBySolid).Dot(up);
        LimitSpeedAlong(*slot.dynamicChar, up, std::max({asked.Dot(up), ofGround, 0.0f}));
        for (const JPH::Vec3& taken : {takenUp, slot.carryTakenBySolid - takenUp})
        {
            const JPH::Vec3 direction = taken.NormalizedOr(JPH::Vec3::sZero());
            LimitSpeedAlong(*slot.dynamicChar, direction, std::max(asked.Dot(direction), 0.0f));
        }
    }

    // Beside a solid thing, the way of one step on the ground can go up or down faster than the ground does, most of all at
    // its edge. A dynamic character that leaves the ground there keeps only the speed that the ground has.
    static void LoseWayBesideSolid(CharacterSlot& slot)
    {
        if (slot.IsOnGround() || slot.carryTakenBySolid.IsNearZero())
            return;
        const JPH::Vec3 up = slot.dynamicChar->GetUp();
        const float ofWay = slot.carry.Dot(up);
        const float ofGround = ofWay + slot.carryTakenBySolid.Dot(up);
        const JPH::Vec3 excess =
            (ofWay - std::clamp(ofWay, std::min(ofGround, 0.0f), std::max(ofGround, 0.0f))) * up;
        slot.carry -= excess;
        slot.carryTakenBySolid += excess;
        slot.dynamicChar->AddLinearVelocity(-excess);
    }

    // False also when the ground is gone from the world.
    bool IsLastGroundInReach(const CharacterSlot& slot) const
    {
        const JPH::Shape* const shape = slot.dynamicChar->GetShape();
        JPH::CollideShapeSettings settings;
        settings.mMaxSeparationDistance = DynamicGroundSeparation(slot);
        JPH::AnyHitCollisionCollector<JPH::CollideShapeCollector> hit;
        physicsSystem.GetBodyInterface()
            .GetTransformedShape(slot.lastGround)
            .CollideShape(shape, JPH::Vec3::sOne(),
                          slot.dynamicChar->GetWorldTransform().PreTranslated(shape->GetCenterOfMass()), settings,
                          slot.GetPosition(), hit);
        return hit.HadHit();
    }

    // When the ground goes only up or down, or when a wall is in the way, the character has no way to the side.
    static bool IsWholeWay(JPH::Vec3Arg wayToGround, JPH::Vec3Arg up)
    {
        constexpr float kLeastSpeed = 0.001f; // m/s, over the rounding of a way up
        return (wayToGround - wayToGround.Dot(up) * up).LengthSq() > kLeastSpeed * kLeastSpeed;
    }

    // In the air, a wall takes the part of the ground's speed that it stops. Else the character would hang on the wall,
    // and fly on when the wall ends. A wall that moves, such as the front of a train, leaves its own speed.
    static void LoseCarryAtWall(CharacterSlot& slot, JPH::Vec3Arg askedVelocity, JPH::Vec3Arg velocity)
    {
        if (slot.IsOnGround())
            return;
        const JPH::Vec3 up = slot.GetCharacter()->GetUp();
        const JPH::Vec3 difference = askedVelocity - velocity;
        const JPH::Vec3 lost = difference - difference.Dot(up) * up;
        if (lost.Length() <= kLostAtWallSpeed || slot.carry.IsNearZero())
            return;
        const JPH::Vec3 intoWall =
            slot.dynamicChar ? FindDirectionIntoWall(*slot.dynamicChar, lost) : lost.Normalized();
        const float excess = slot.carry.Dot(intoWall) - std::max(velocity.Dot(intoWall), 0.0f);
        slot.carry -= std::max(excess, 0.0f) * intoWall;
    }

    // A roof is what would be a floor when turned over. A wall that leans over the character does not end its jump.
    static bool IsUnderRoof(const JPH::CharacterVirtual& character)
    {
        for (const JPH::CharacterContact& contact : character.GetActiveContacts())
        {
            if (contact.mHadCollision && !contact.mIsSensorB && !character.IsSlopeTooSteep(-contact.mContactNormal))
                return true;
        }
        return false;
    }

    // In the air, a roof ends the way up. It takes the speed of the character itself first, and then the speed of the
    // ground that it left. So a character that jumps in the cabin of a lift keeps the speed of the lift.
    static void LoseWayUpAtRoof(CharacterSlot& slot, JPH::Vec3Arg askedVelocity, JPH::Vec3Arg velocity,
                                JPH::Vec3& velocityOnGround)
    {
        const JPH::Vec3 up = slot.kinematic->GetUp();
        const float lost = askedVelocity.Dot(up) - std::max(velocity.Dot(up), 0.0f);
        if (lost <= 0.0f || slot.IsOnGround() || !IsUnderRoof(*slot.kinematic))
            return;
        const float own = std::clamp(velocityOnGround.Dot(up), 0.0f, lost);
        velocityOnGround -= own * up;
        slot.carry -= std::clamp(slot.carry.Dot(up), 0.0f, lost - own) * up;
    }

    // ExtendedUpdate stops each velocity toward a wall that the character touches, and this in the world. A wall that
    // moves with the character, such as the front of a train, would so take the speed of the train from it.
    static bool IsAtWallInAir(const CharacterSlot& slot)
    {
        const JPH::CharacterBase::EGroundState state = slot.kinematic->GetGroundState();
        return state != JPH::CharacterBase::EGroundState::OnGround && state != JPH::CharacterBase::EGroundState::InAir;
    }

    void ReleaseCharacterSlot(CharacterSlot& slot)
    {
        if (slot.dynamicChar)
        {
            MarkCharacterBody(slot, false);
            slot.dynamicChar->RemoveFromPhysicsSystem();
            slot.dynamicChar = nullptr;
        }
        slot.kinematic = nullptr;
    }

    void MarkCharacterBody(const CharacterSlot& slot, bool isCharacter)
    {
        const JPH::BodyID id = slot.dynamicChar->GetBodyID();
        if (id.IsInvalid())
            return;
        isCharacterByIndex[id.GetIndex()] = isCharacter;
        groundOfCharacterByIndex[id.GetIndex()] = JPH::BodyID();
        goesFromUnderByIndex[id.GetIndex()] = false;
    }

    // A contact with more than this part of its normal up is a floor, and not a side.
    static constexpr float kMinNormalUp = 0.5f;

    // Below a ledge, the ground would press a dynamic character into the ledge, and the friction would hold it there. So
    // on the way out neither the ground nor another floor that moves gives it a push.
    void KeepGroundFromPressingCharacter(const JPH::Body& body1, const JPH::Body& body2,
                                         const JPH::ContactManifold& manifold, JPH::ContactSettings& settings) const
    {
        const float normalUp = manifold.mWorldSpaceNormal.GetY(); // from body 1 to body 2
        if (IsPressedOnWayOut(body1, body2, -normalUp))
            settings.mInvMassScale1 = settings.mInvInertiaScale1 = 0.0f;
        else if (IsPressedOnWayOut(body2, body1, normalUp))
            settings.mInvMassScale2 = settings.mInvInertiaScale2 = 0.0f;
    }

    bool IsPressedOnWayOut(const JPH::Body& character, const JPH::Body& ground, float normalUp) const
    {
        const JPH::uint32 index = character.GetID().GetIndex();
        return goesFromUnderByIndex[index] && (groundOfCharacterByIndex[index] == ground.GetID() ||
                                               (ground.IsKinematic() && normalUp > kMinNormalUp));
    }

    // A dynamic character does not drive the loose body that it stands on. It would: the body gets faster, it takes the
    // character along, and the character drives it again. So the contact under it has no friction, and a side of the
    // same body, a rail or a cabin, stops the character but gets no push.
    void KeepCharacterFromDrivingItsGround(const JPH::Body& body1, const JPH::Body& body2,
                                           const JPH::ContactManifold& manifold, JPH::ContactSettings& settings) const
    {
        if (!body1.IsDynamic() || !body2.IsDynamic())
            return;
        const float normalUp = manifold.mWorldSpaceNormal.GetY(); // from body 1 to body 2
        if (std::abs(normalUp) > kMinNormalUp)
        {
            const JPH::Body& upper = normalUp > 0.0f ? body2 : body1;
            if (isCharacterByIndex[upper.GetID().GetIndex()])
                settings.mCombinedFriction = 0.0f;
        }
        else if (groundOfCharacterByIndex[body1.GetID().GetIndex()] == body2.GetID())
        {
            settings.mInvMassScale2 = 0.0f;
            settings.mInvInertiaScale2 = 0.0f;
        }
        else if (groundOfCharacterByIndex[body2.GetID().GetIndex()] == body1.GetID())
        {
            settings.mInvMassScale1 = 0.0f;
            settings.mInvInertiaScale1 = 0.0f;
        }
    }

    // The speed at which a velocity takes a character from its ground. A walk up a slope stays on the slope. A walk over
    // an edge goes along the normal of the edge, but not up.
    static float FindSpeedFromGround(const CharacterSlot& slot, JPH::Vec3Arg velocityOnGround)
    {
        const JPH::CharacterBase& character = *slot.GetCharacter();
        const float upSpeed = velocityOnGround.Dot(character.GetUp());
        return slot.IsOnGround() ? std::min(upSpeed, velocityOnGround.Dot(character.GetGroundNormal())) : upSpeed;
    }

    // How far below a dynamic character its ground can be, in meters. A character that walks down a stair stays on the
    // ground, and one that jumped has to land first.
    static float DynamicGroundSeparation(const CharacterSlot& slot)
    {
        if (slot.hasJumped)
            return kRestingReach;
        return slot.maxStepHeight > 0.0f ? static_cast<float>(slot.maxStepHeight) : 0.1f;
    }

    // Resource tables
    GenerationalVector::GenerationalVector<JPH::ShapeRefC> shapes;
    GenerationalVector::GenerationalVector<JPH::BodyID> bodies;
    GenerationalVector::GenerationalVector<CharacterSlot> characters;

    // The bodies SetBodyTransform moved since GetMovingBodyPoses last cleared the record, one list for each body
    // mutex. A list changes only under its mutex, and recordedMoveByIndex[i], the id last recorded for body index
    // i, only under the mutex of body i, so a body is in the record once.
    std::vector<std::vector<JPH::BodyID>> movedBodiesByMutex;
    std::vector<JPH::BodyID> recordedMoveByIndex;

    SleepersToWake sleepersToWake;

    // For each body index, true for the body of a dynamic character. It does not change during a step.
    std::vector<bool> isCharacterByIndex;
    // For the body of a dynamic character, its CharacterSlot::lastGround. It does not change during a step.
    std::vector<JPH::BodyID> groundOfCharacterByIndex;
    std::vector<bool> goesFromUnderByIndex;
    // For each body index.
    std::vector<KinematicMove> moveByIndex;
    // The steps that are done.
    uint32 stepCount = 0u;

    // Creation-time mapping for heightfield shapes. SetHeights expects heights
    // in the shape's local space (creationOffsetY + creationScaleY * rawSample),
    // so in-place region updates must re-apply the exact mapping the shape was
    // created with. Keyed by ShapeHandle::Value(); erased in DestroyShape.
    struct HeightFieldCreationInfo
    {
        float32 offsetY = 0.0f;
        float32 scaleY = 1.0f;
    };
    std::unordered_map<uint64_t, HeightFieldCreationInfo> heightFieldInfoByShapeHandle;

    // Reverse lookup for query results (BodyID -> BodyHandle::Value()).
    // Note: BodyID.GetIndexAndSequenceNumber() is stable for the life of the body.
    std::unordered_map<uint32_t, uint64_t> bodyHandleByBodyIdKey;

    // Collision filtering
    GE_BroadPhaseLayerInterface broadphaseInterface;
    GE_ObjectVsBroadPhaseLayerFilter objectVsBroadphase;
    GE_ObjectLayerPairFilter objectLayerPairs;
    uint32 layerCollisionMask[kMaxCollisionLayers]{};

    // Simulation
    JPH::PhysicsSystem physicsSystem;

    // Events
    ContactCallback contactCallback{};
    TriggerCallback triggerCallback{};
    // The queue and the map keep the memory of the largest step so far, so a warm step asks for none. A step with more
    // contacts than each step before it takes more, once. On a job pool, so can a worker that reports more contacts than
    // before.
    struct RawEventQueueTraits : JobSystem::QueueAllocationTraits
    {
        static constexpr bool RECYCLE_ALLOCATED_BLOCKS = true;
    };
    moodycamel::ConcurrentQueue<RawEvent, RawEventQueueTraits> rawEvents;
    FastHashMap<JPH::SubShapeIDPair, CachedPair> pairCache;

    GE_ContactListener contactListener;
    // For each kinematic character in its turn; see Step.
    CharacterGroundListener characterGroundListener{physicsSystem};

    Impl()
        : contactListener(*this)
    {
    }

    // Adds the body to the moved-body record. The caller holds the body's write lock.
    void RecordMovedBody(const JPH::BodyID& id, const JPH::BodyLockInterface& locks)
    {
        JPH::BodyID& recorded = recordedMoveByIndex[id.GetIndex()];
        if (recorded == id)
            return;
        recorded = id;
        const JPH::BodyLockInterface::MutexMask mutexBit = locks.GetMutexMask(&id, 1);
        movedBodiesByMutex[static_cast<std::size_t>(std::countr_zero(mutexBit))].push_back(id);
    }

    bool HasAnyEventCallbacks() const
    {
        return static_cast<bool>(contactCallback) || static_cast<bool>(triggerCallback);
    }

    // The id of the body, or an invalid id when the handle names no body.
    JPH::BodyID FindBodyId(BodyHandle body) const
    {
        const JPH::BodyID* id = bodies.Get(GenerationalVector::Handle(static_cast<uint64_t>(body.Value())));
        return id ? *id : JPH::BodyID{};
    }

    bool TryMapBodyIdToHandle_MainThread(JPH::BodyID id, BodyHandle& outHandle) const
    {
        const uint32_t key = id.GetIndexAndSequenceNumber();
        auto it = bodyHandleByBodyIdKey.find(key);
        if (it == bodyHandleByBodyIdKey.end())
            return false;
        outHandle = BodyHandle(it->second);
        return true;
    }

    // A ray query's result for one hit on `ray`: the body's handle, the point, the distance, the
    // surface normal and the user data.
    RayCastResult RayHit(const JPH::RRayCast& ray, float32 maxDistance, const JPH::RayCastResult& hit) const;

    void OnContact(const JPH::Body& inBody1,
                   const JPH::Body& inBody2,
                   const JPH::ContactManifold& inManifold,
                   const JPH::ContactSettings& ioSettings,
                   RawEventType type)
    {
        if (!HasAnyEventCallbacks())
            return;

        RawEvent e{};
        e.type = type;

        // Construct a stable key for this body/sub-shape pair.
        // Jolt callbacks guarantee this identifies the contact (see ContactListener docs).
        const JPH::BodyID id1 = inBody1.GetID();
        const JPH::BodyID id2 = inBody2.GetID();
        e.pair = JPH::SubShapeIDPair(id1, inManifold.mSubShapeID1, id2, inManifold.mSubShapeID2);
        e.body1 = id1;
        e.body2 = id2;
        e.userData1 = static_cast<uint64>(inBody1.GetUserData());
        e.userData2 = static_cast<uint64>(inBody2.GetUserData());
        e.body1IsSensor = inBody1.IsSensor();
        e.body2IsSensor = inBody2.IsSensor();
        e.isSensor = ioSettings.mIsSensor || e.body1IsSensor || e.body2IsSensor;

        if (inManifold.mRelativeContactPointsOn1.size() > 0)
        {
            const JPH::RVec3 p = inManifold.GetWorldSpaceContactPointOn1(0);
            e.point = FromJoltPos(p);
        }
        const JPH::Vec3 n = inManifold.mWorldSpaceNormal;
        e.normal = Vector3(static_cast<float32>(n.GetX()), static_cast<float32>(n.GetY()), static_cast<float32>(n.GetZ()));

        rawEvents.enqueue(e);
    }
};

JoltPhysicsBackend::JoltPhysicsBackend() = default;
JoltPhysicsBackend::~JoltPhysicsBackend() { Shutdown(); }

bool JoltPhysicsBackend::Initialize(const PhysicsWorldSettings& settings, JobSystem::WorkStealingThreadPool* pool)
{
    if (m_Impl && m_Impl->initialized)
        return true;

    if (!m_Impl)
        m_Impl = new Impl();

    // Global Jolt init (idempotent for our process)
    JPH::RegisterDefaultAllocator();
    if (JPH::Factory::sInstance == nullptr)
        JPH::Factory::sInstance = new JPH::Factory();

    if (!m_Impl->typesRegistered)
    {
        JPH::RegisterTypes();
        m_Impl->typesRegistered = true;
    }

    const uint32 maxBodies = settings.maxBodies;
    const uint32 maxBodyPairs = settings.maxBodyPairs;
    const uint32 maxContactConstraints = settings.maxContactConstraints;

    // Jolt uses a number of per-body mutexes for multithreaded contention control.
    // 0 lets Jolt choose a reasonable default.
    const uint32 numBodyMutexes = 0;

    m_Impl->physicsSystem.Init(maxBodies,
                               numBodyMutexes,
                               maxBodyPairs,
                               maxContactConstraints,
                               m_Impl->broadphaseInterface,
                               m_Impl->objectVsBroadphase,
                               m_Impl->objectLayerPairs);

    // The moved-body record: one list for each body mutex, and one recorded id for each body index.
    const JPH::BodyLockInterface::MutexMask allBodies = m_Impl->physicsSystem.GetBodyLockInterface().GetAllBodiesMutexMask();
    m_Impl->movedBodiesByMutex.resize(static_cast<std::size_t>(std::popcount(allBodies)));
    m_Impl->recordedMoveByIndex.assign(maxBodies, JPH::BodyID{});
    m_Impl->sleepersToWake.Reset(maxBodies, BroadPhaseLayers::Dynamic);
    m_Impl->isCharacterByIndex.assign(maxBodies, false);
    m_Impl->groundOfCharacterByIndex.assign(maxBodies, JPH::BodyID{});
    m_Impl->goesFromUnderByIndex.assign(maxBodies, false);
    m_Impl->moveByIndex.assign(maxBodies, Impl::KinematicMove{});

    // Event hooks
    m_Impl->physicsSystem.SetContactListener(&m_Impl->contactListener);

    // Collision filtering (layer matrix).
    // Copy into Impl-owned storage so filters can hold a stable pointer.
    for (uint32 i = 0; i < kMaxCollisionLayers; ++i)
        m_Impl->layerCollisionMask[i] = settings.layerCollisionMatrix.mask[i];
    m_Impl->objectLayerPairs.SetMasks(m_Impl->layerCollisionMask);
    m_Impl->objectVsBroadphase.SetMasks(m_Impl->layerCollisionMask);

    m_Impl->physicsSystem.SetGravity(JPH::Vec3(settings.gravity.x, settings.gravity.y, settings.gravity.z));

    // Temp allocator + job system for stepping.
    // IMPORTANT: If this is too small, Jolt will assert/debugbreak on allocation failure.
    const uint32 minTempBytes = 16u * 1024u * 1024u;
    const uint32 tempBytes = std::max(minTempBytes, settings.tempAllocatorBytes);
    m_Impl->tempAllocator = std::make_unique<JPH::TempAllocatorImpl>(tempBytes);

    // Jolt counts the stepping thread in its concurrency: it runs the step's jobs while it waits.
    const int32 poolConcurrency = pool ? static_cast<int32>(pool->GetWorkerCount()) + 1 : 1;
    const int32 maxConcurrency =
        settings.numThreads < 0 ? poolConcurrency : std::min(settings.numThreads, poolConcurrency);
    if (maxConcurrency > 1)
    {
        m_Impl->poolJobSystem = JoltPoolJobSystem::Create(*pool, maxConcurrency);
        m_Impl->jobSystem = m_Impl->poolJobSystem.GetPtr();
        Logger::Log::Info("[Physics] Jolt backend initialized: jobs on the engine pool, concurrency {}", maxConcurrency);
    }
    else
    {
        constexpr uint32 kMaxSteppingThreadJobs = 1024;
        m_Impl->steppingThreadJobSystem = std::make_unique<JPH::JobSystemSingleThreaded>(kMaxSteppingThreadJobs);
        m_Impl->jobSystem = m_Impl->steppingThreadJobSystem.get();
        Logger::Log::Info("[Physics] Jolt backend initialized: jobs on the stepping thread (numThreads {}, pool workers {})",
                          settings.numThreads, pool ? pool->GetWorkerCount() : size_t{0});
    }

    m_Impl->initialized = true;
    return true;
}

void JoltPhysicsBackend::Shutdown()
{
    if (!m_Impl)
        return;

    // Characters first: a Dynamic motor is a body the body table does not own.
    if (m_Impl->initialized)
    {
        m_Impl->characters.ForEach([&](GenerationalVector::Handle /*h*/, Impl::CharacterSlot& slot)
                                   {
                                       m_Impl->ReleaseCharacterSlot(slot);
                                   });
    }
    m_Impl->characters.Clear();

    // Destroy bodies via Jolt first (shapes may be referenced by bodies).
    if (m_Impl->initialized)
    {
        auto& bi = m_Impl->physicsSystem.GetBodyInterface();
        m_Impl->bodies.ForEach([&](GenerationalVector::Handle /*h*/, JPH::BodyID& id)
                               {
                                   bi.RemoveBody(id);
                                   bi.DestroyBody(id);
                               });
    }
    m_Impl->bodyHandleByBodyIdKey.clear();
    m_Impl->bodies.Clear();
    m_Impl->shapes.Clear();
    m_Impl->heightFieldInfoByShapeHandle.clear();

    m_Impl->jobSystem = nullptr;
    m_Impl->poolJobSystem = nullptr;
    m_Impl->steppingThreadJobSystem.reset();
    m_Impl->tempAllocator.reset();

    // Note: we intentionally do not delete Factory::sInstance or unregister types
    // here because multiple backends/worlds could exist within the same process.
    // We treat Jolt global init as process-lifetime.
    delete m_Impl;
    m_Impl = nullptr;
}

namespace
{
JPH::RefConst<JPH::Shape> MakeCharacterCapsule(float32 radius, float32 height)
{
    const float r = static_cast<float>(radius);
    const float h = static_cast<float>(height);
    const float cylinderHalf = 0.5f * h - r;
    if (r <= 0.0f || cylinderHalf < 1.0e-4f)
        return {};

    JPH::RefConst<JPH::Shape> capsule = new JPH::CapsuleShape(cylinderHalf, r);
    JPH::RotatedTranslatedShapeSettings offset(
        JPH::Vec3(0.0f, 0.5f * h, 0.0f), JPH::Quat::sIdentity(), capsule);
    JPH::ShapeSettings::ShapeResult result = offset.Create();
    if (result.HasError())
        return {};
    return result.Get();
}

// The way at a stair when the ground carries the character, such as a ferry that comes to a quay. The ferry carries it only
// until it touches the quay, so one attempt has to bring the character onto the quay.
void SetWayOntoQuay(JPH::CharacterVirtual::ExtendedUpdateSettings& settings, float radius)
{
    settings.mWalkStairsMinStepForward = std::max(0.02f, radius);
    settings.mWalkStairsStepForwardTest = std::max(0.15f, radius + 0.05f);
}

// How far a character goes forward from the face of a stair until its round end meets the edge flat enough to stand on it.
float FindWayOverEdge(const JPH::CharacterVirtual& character, float radius)
{
    constexpr float kMargin = 0.01f; // m
    const float cosMaxSlope = character.GetCosMaxSlopeAngle();
    const float sinMaxSlope = std::sqrt(std::max(0.0f, 1.0f - cosMaxSlope * cosMaxSlope));
    return radius * (1.0f - sinMaxSlope) + character.GetCharacterPadding() + kMargin;
}

// The direction onto the stair that is most in the way. So a character that walks at a slant to a stair goes straight up on
// it. A stair that is nearly beside the way does not count.
JPH::Vec3 FindDirectionOntoStair(const JPH::CharacterVirtual& character, JPH::Vec3Arg direction)
{
    constexpr float kCosMostSlant = 0.26f; // 75 degrees
    const JPH::Vec3 up = character.GetUp();
    JPH::Vec3 ontoStair = direction;
    float mostInWay = kCosMostSlant;
    for (const JPH::CharacterContact& contact : character.GetActiveContacts())
    {
        if (!contact.mHadCollision || contact.mWasDiscarded || !character.IsSlopeTooSteep(contact.mSurfaceNormal))
            continue;
        const JPH::Vec3 intoStair = contact.mSurfaceNormal.Dot(up) * up - contact.mSurfaceNormal;
        if (intoStair.IsNearZero())
            continue;
        const float inWay = intoStair.Normalized().Dot(direction);
        if (inWay <= mostInWay)
            continue;
        mostInWay = inWay;
        ontoStair = intoStair.Normalized();
    }
    return ontoStair;
}

// Goes up on the stair that stopped a character. `asked` and `done` are its horizontal ways in this step, in meters. The
// attempt of the library goes over all that is left at once, so a fast character lands on the edge of the next stair and
// gets nowhere. This one ends behind the first edge. A slow character gets over the edge in some steps.
void WalkOntoStair(JPH::CharacterVirtual& character, JPH::Vec3Arg asked, JPH::Vec3Arg done, float radius, JPH::Vec3Arg stepUp,
                   float deltaTime, const JPH::BroadPhaseLayerFilter& broadPhaseFilter,
                   const JPH::ObjectLayerFilter& layerFilter, const JPH::BodyFilter& bodyFilter,
                   const JPH::ShapeFilter& shapeFilter, JPH::TempAllocator& allocator)
{
    constexpr float kLeastWay = 1.0e-4f; // m
    if (asked.Length() < kLeastWay || !character.CanWalkStairs(asked / deltaTime))
        return;
    const JPH::Vec3 ontoStair = FindDirectionOntoStair(character, asked.Normalized());
    const float left = (asked - done).Dot(ontoStair);
    if (left < kLeastWay)
        return;
    const float overEdge = FindWayOverEdge(character, radius);
    character.WalkStairs(deltaTime, stepUp, std::min(left, overEdge) * ontoStair, overEdge * ontoStair, JPH::Vec3::sZero(),
                         broadPhaseFilter, layerFilter, bodyFilter, shapeFilter, allocator);
}

JPH::Quat ToJoltQuat(const Quaternion& rotation)
{
    const auto& qglm = rotation.GetGLM();
    return JPH::Quat(static_cast<float>(qglm.x),
                     static_cast<float>(qglm.y),
                     static_cast<float>(qglm.z),
                     static_cast<float>(qglm.w));
}

// Turns a character about its up axis. `CharacterType` is JPH::CharacterVirtual or JPH::Character.
template <typename CharacterType>
void TurnCharacter(CharacterType& character, float yaw)
{
    const JPH::Quat turn = JPH::Quat::sRotation(character.GetUp(), yaw);
    character.SetRotation((turn * character.GetRotation()).Normalized());
}

} // namespace

void JoltPhysicsBackend::Step(float32 deltaTime, int32 collisionSteps)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    if (!m_Impl->tempAllocator || !m_Impl->jobSystem)
        return;

    if (collisionSteps < 1)
        collisionSteps = 1;

    m_Impl->sleepersToWake.Wake(m_Impl->physicsSystem.GetBodyInterface());

    // A dynamic character is a body of the step itself, so it gets the motion of its ground before the step.
    m_Impl->characters.ForEach([&](GenerationalVector::Handle /*h*/, Impl::CharacterSlot& slot)
                               {
                                   if (slot.kinematic && slot.IsOnGround())
                                       m_Impl->physicsSystem.GetBodyInterface().GetLinearAndAngularVelocity(
                                           slot.kinematic->GetGroundBodyID(), slot.groundLinearBefore,
                                           slot.groundAngularBefore);
                                   if (!slot.dynamicChar || slot.dynamicChar->GetBodyID().IsInvalid())
                                       return;
                                   const JPH::Vec3 oldCarry = slot.carry;
                                   const float yaw = m_Impl->FollowGround(slot, deltaTime, /*hasGroundMoved=*/false);
                                   if (yaw != 0.0f)
                                       TurnCharacter(*slot.dynamicChar, yaw);
                                   const JPH::Vec3 wholeCarry = slot.carry;
                                   const auto withGround = m_Impl->FindCarryBesideSolid(slot, deltaTime);
                                   slot.carry = withGround.Way + withGround.LeftForStep;
                                   if (slot.IsOnGround())
                                       slot.carryTakenBySolid = wholeCarry - slot.carry;
                                   if (slot.carry != oldCarry)
                                       slot.dynamicChar->AddLinearVelocity(slot.carry - oldCarry);
                                   slot.askedVelocity = slot.dynamicChar->GetLinearVelocity();
                                   slot.fallOfStep = static_cast<float>(slot.gravityScale) *
                                                     static_cast<float>(deltaTime) * m_Impl->physicsSystem.GetGravity();
                                   slot.mostUpSpeed = m_Impl->FindMostUpSpeed(slot);
                                   const JPH::uint32 index = slot.dynamicChar->GetBodyID().GetIndex();
                                   m_Impl->groundOfCharacterByIndex[index] = slot.lastGround;
                                   m_Impl->goesFromUnderByIndex[index] = withGround.GoesFromUnder;
                               });

    m_Impl->physicsSystem.Update(deltaTime,
                                 collisionSteps,
                                 m_Impl->tempAllocator.get(),
                                 m_Impl->jobSystem);

    const JPH::Vec3 gravity = m_Impl->physicsSystem.GetGravity();
    m_Impl->characters.ForEach([&](GenerationalVector::Handle /*h*/, Impl::CharacterSlot& slot)
                               {
                                   const JPH::Vec3 scaledGravity = gravity * static_cast<float>(slot.gravityScale);
                                   const auto bpFilter =
                                       m_Impl->physicsSystem.GetDefaultBroadPhaseLayerFilter(slot.layer);
                                   const auto olFilter = m_Impl->physicsSystem.GetDefaultLayerFilter(slot.layer);
                                   const JPH::BodyFilter bodyFilter{};
                                   const JPH::ShapeFilter shapeFilter{};

                                   if (slot.kinematic)
                                   {
                                       // On walkable ground only an upward velocity (a jump) stays. A character with no
                                       // velocity of its own takes gravity along up, and the listener ends this fall.
                                       // Any other takes it along the ground normal, so it does not slide.
                                       JPH::Vec3 vel = slot.GetVelocityOnGround();
                                       JPH::Vec3 gravityStep = scaledGravity * static_cast<float>(deltaTime);
                                       bool standsStill = false;
                                       const float yaw =
                                           m_Impl->FollowGround(slot, deltaTime, /*hasGroundMoved=*/true);
                                       if (yaw != 0.0f)
                                           TurnCharacter(*slot.kinematic, yaw);
                                       if (slot.IsOnGround())
                                       {
                                           const JPH::Vec3 up = slot.kinematic->GetUp();
                                           const float vertical = vel.Dot(up);
                                           if (vertical < kJumpSpeedThreshold)
                                           {
                                               vel -= vertical * up;
                                               standsStill = vel == JPH::Vec3::sZero();
                                               const JPH::Vec3 axis =
                                                   standsStill ? up : slot.kinematic->GetGroundNormal();
                                               gravityStep = gravityStep.Dot(axis) * axis;
                                           }
                                       }
                                       vel += gravityStep;
                                       const auto [wayToGround, carryLeft, goesFromUnder, pushesLooseBody] =
                                           m_Impl->FindWayToGround(slot, static_cast<float>(deltaTime));
                                       const bool isCarriedToStair = !carryLeft.IsNearZero() && !pushesLooseBody;
                                       const bool hasCarryAtWall =
                                           !carryLeft.IsNearZero() && Impl::IsAtWallInAir(slot);
                                       if (hasCarryAtWall)
                                           vel = slot.kinematic->CancelVelocityTowardsSteepSlopes(vel);
                                       slot.kinematic->SetLinearVelocity(vel + carryLeft);
                                       m_Impl->characterGroundListener.SetGround(
                                           {.Ground = slot.lastGround,
                                            .VelocityLeft = carryLeft,
                                            .VelocityOfWay = wayToGround,
                                            .TurnSpeed = yaw / static_cast<float>(deltaTime) * slot.kinematic->GetUp(),
                                            .WentWholeWay = Impl::IsWholeWay(wayToGround, slot.kinematic->GetUp()),
                                            .StandsStill = standsStill,
                                            .GoesIntoCharacter = Impl::FindFloorBelow(slot).Depth >
                                                                 CharacterGroundListener::kLeastDepth,
                                            .IsNewPlace = m_Impl->stepCount == slot.placedAtStep,
                                            .Seconds = static_cast<float>(deltaTime),
                                            .MaxStepHeight = static_cast<float>(slot.maxStepHeight),
                                            .Radius = static_cast<float>(slot.radius)});
                                       slot.kinematic->SetListener(&m_Impl->characterGroundListener);
                                       const JPH::RVec3 positionBefore = slot.kinematic->GetPosition();
                                       const JPH::Vec3 askedVelocity =
                                           slot.kinematic->GetLinearVelocity() + wayToGround;
                                       if (!wayToGround.IsNearZero())
                                           slot.kinematic->SetPosition(positionBefore +
                                                                       wayToGround * static_cast<float>(deltaTime));

                                       JPH::CharacterVirtual::ExtendedUpdateSettings updateSettings;
                                       if (slot.maxStepHeight > 0.0f)
                                       {
                                           const float step = static_cast<float>(slot.maxStepHeight);
                                           updateSettings.mWalkStairsStepUp =
                                               isCarriedToStair ? JPH::Vec3(0.0f, step, 0.0f) : JPH::Vec3::sZero();
                                           updateSettings.mStickToFloorStepDown = JPH::Vec3(0.0f, -step, 0.0f);
                                           SetWayOntoQuay(updateSettings, static_cast<float>(slot.radius));
                                       }
                                       else
                                       {
                                           // The step-down is the drop of one step at the current horizontal
                                           // speed on the steepest walkable slope, so a walk down a slope stays grounded.
                                           const JPH::Vec3 up = slot.kinematic->GetUp();
                                           const float horizontalSpeed = (vel - vel.Dot(up) * up).Length();
                                           const float cosMaxSlope = slot.kinematic->GetCosMaxSlopeAngle();
                                           const float tanMaxSlope =
                                               cosMaxSlope > 0.0f
                                                   ? std::sqrt(std::max(0.0f, 1.0f - cosMaxSlope * cosMaxSlope)) / cosMaxSlope
                                                   : 0.0f;
                                           const float stepDown = horizontalSpeed * static_cast<float>(deltaTime) * tanMaxSlope;
                                           updateSettings.mWalkStairsStepUp = JPH::Vec3::sZero();
                                           updateSettings.mStickToFloorStepDown = -stepDown * up;
                                       }

                                       if (hasCarryAtWall)
                                           slot.kinematic->Update(static_cast<float>(deltaTime), scaledGravity, bpFilter,
                                                                  olFilter, bodyFilter, shapeFilter,
                                                                  *m_Impl->tempAllocator);
                                       else
                                           slot.kinematic->ExtendedUpdate(static_cast<float>(deltaTime),
                                                                          scaledGravity,
                                                                          updateSettings,
                                                                          bpFilter,
                                                                          olFilter,
                                                                          bodyFilter,
                                                                          shapeFilter,
                                                                          *m_Impl->tempAllocator);
                                       if (slot.maxStepHeight > 0.0f && !isCarriedToStair)
                                       {
                                           const JPH::Vec3 up = slot.kinematic->GetUp();
                                           const JPH::Vec3 asked = vel * static_cast<float>(deltaTime);
                                           const JPH::Vec3 done = JPH::Vec3(slot.kinematic->GetPosition() - positionBefore) -
                                                                  wayToGround * static_cast<float>(deltaTime);
                                           WalkOntoStair(*slot.kinematic, asked - asked.Dot(up) * up, done,
                                                         static_cast<float>(slot.radius),
                                                         static_cast<float>(slot.maxStepHeight) * up,
                                                         static_cast<float>(deltaTime), bpFilter, olFilter, bodyFilter,
                                                         shapeFilter, *m_Impl->tempAllocator);
                                       }
                                       // The listener is for this step only: the library also asks it when a
                                       // teleport reads the ground at the new place.
                                       slot.kinematic->SetListener(nullptr);
                                       // The update cuts the velocity toward a slope that is too steep.
                                       JPH::Vec3 velocityOnGround = slot.kinematic->GetLinearVelocity() - carryLeft;
                                       const JPH::Vec3 way(slot.kinematic->GetPosition() - positionBefore);
                                       Impl::LoseCarryAtWall(slot, askedVelocity, way / static_cast<float>(deltaTime));
                                       Impl::LoseWayUpAtRoof(slot, askedVelocity, way / static_cast<float>(deltaTime),
                                                             velocityOnGround);
                                       slot.SetVelocityOnGround(velocityOnGround);
                                   }
                                   else if (slot.dynamicChar)
                                   {
                                       Impl::LosePushOfGround(slot);
                                       const bool wasOnGround = slot.IsOnGround();
                                       UpdateGroundState(*slot.dynamicChar, Impl::DynamicGroundSeparation(slot));
                                       if (slot.hasJumped && slot.IsOnGround() &&
                                           Impl::FindSpeedFromGround(slot, slot.GetVelocityOnGround()) < kJumpSpeedThreshold)
                                           slot.hasJumped = false;
                                       Impl::LoseWayBesideSolid(slot);
                                       // The ground that pushed the character is away, or the character lands.
                                       if (!slot.carryTakenBySolid.IsNearZero() &&
                                           (slot.IsOnGround() ? !wasOnGround : !m_Impl->IsLastGroundInReach(slot)))
                                           slot.carryTakenBySolid = JPH::Vec3::sZero();
                                       Impl::LoseCarryAtWall(slot, slot.askedVelocity,
                                                             slot.dynamicChar->GetLinearVelocity());
                                   }
                               });
    ++m_Impl->stepCount;
}

void JoltPhysicsBackend::OptimizeBroadphase()
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    m_Impl->physicsSystem.OptimizeBroadPhase();
}

ShapeHandle JoltPhysicsBackend::CreateShape(const ShapeDefinition& definition, const Vector3& bakedScale)
{
    if (!m_Impl || !m_Impl->initialized)
        return {};

    // NOTE: bakedScale is applied here so PhysicsECS can use Transform scale.
    // For shapes that don’t support arbitrary scaling (Plane), bakedScale is ignored.
    auto makeShape = [&](const ShapeDefinition& def, const Vector3& bakedScale) -> std::optional<JPH::ShapeRefC>
    {
        return std::visit(
            [&](auto&& d) -> std::optional<JPH::ShapeRefC>
            {
                using T = std::decay_t<decltype(d)>;
                if constexpr (std::is_same_v<T, SphereShapeDef>)
                {
                    const float32 s = std::max({bakedScale.x, bakedScale.y, bakedScale.z});
                    const float r = static_cast<float>(d.radius * s);
                    if (r <= 0.0f)
                        return std::nullopt;
                    return JPH::ShapeRefC(new JPH::SphereShape(r));
                }
                else if constexpr (std::is_same_v<T, BoxShapeDef>)
                {
                    const Vector3 he(d.halfExtents.x * bakedScale.x, d.halfExtents.y * bakedScale.y, d.halfExtents.z * bakedScale.z);
                    if (he.x < 0.0f || he.y < 0.0f || he.z < 0.0f)
                        return std::nullopt;
                    return JPH::ShapeRefC(new JPH::BoxShape(JPH::Vec3(he.x, he.y, he.z)));
                }
                else if constexpr (std::is_same_v<T, CapsuleShapeDef>)
                {
                    const CapsuleShapeDef scaled = d.Scaled(bakedScale);
                    if (scaled.radius <= 0.0f || scaled.halfHeight <= 0.0f)
                        return std::nullopt;
                    // Jolt capsule is aligned to Y axis by default (cylinder half-height along Y).
                    // If we need X/Z capsules, we can wrap with RotatedTranslatedShape later; for now, Y-only.
                    if (scaled.axis != CapsuleAxis::Y)
                    {
                        Logger::Log::Warning("[Physics] Jolt capsule axis {} not supported yet; using Y axis", (int)scaled.axis);
                    }
                    return JPH::ShapeRefC(new JPH::CapsuleShape(static_cast<float>(scaled.halfHeight), static_cast<float>(scaled.radius)));
                }
                else if constexpr (std::is_same_v<T, PlaneShapeDef>)
                {
                    const Vector3 n = d.normal;
                    const float lenSq = (n.x * n.x) + (n.y * n.y) + (n.z * n.z);
                    if (lenSq <= 0.0f)
                        return std::nullopt;

                    // Normalize for stable distance math.
                    const float len = std::sqrt(lenSq);
                    const float invLen = (len > 0.0f) ? (1.0f / len) : 0.0f;
                    const JPH::Vec3 nn(n.x * invLen, n.y * invLen, n.z * invLen);
                    const float dd = static_cast<float>(d.d) * invLen;

                    // Jolt expects plane constant in the same convention: n . x + c = 0
                    const JPH::Plane p(nn, dd);
                    const float he = (d.halfExtent > 0.0f) ? static_cast<float>(d.halfExtent) : 1000.0f;
                    return JPH::ShapeRefC(new JPH::PlaneShape(p, /*material*/ nullptr, he));
                }
                else if constexpr (std::is_same_v<T, ConvexHullShapeDef>)
                {
                    if (d.points.size() < 4)
                        return std::nullopt;

                    // Jolt has a hard cap; keep it conservative.
                    if (d.points.size() > static_cast<size_t>(JPH::ConvexHullShape::cMaxPointsInHull))
                    {
                        Logger::Log::Warning(
                            "[Physics] Convex hull has {} points (max {}); refusing to create",
                            d.points.size(),
                            (int)JPH::ConvexHullShape::cMaxPointsInHull);
                        return std::nullopt;
                    }

                    JPH::Array<JPH::Vec3> pts;
                    pts.reserve(static_cast<int>(d.points.size()));
                    for (const auto& p : d.points)
                    {
                        pts.push_back(JPH::Vec3(p.x * bakedScale.x, p.y * bakedScale.y, p.z * bakedScale.z));
                    }

                    JPH::ConvexHullShapeSettings settings(pts);
                    JPH::ShapeSettings::ShapeResult res = settings.Create();
                    if (res.HasError())
                    {
                        Logger::Log::Error("[Physics] Failed to create convex hull: {}", res.GetError().c_str());
                        return std::nullopt;
                    }
                    return res.Get();
                }
                else if constexpr (std::is_same_v<T, MeshShapeDef>)
                {
                    if (d.vertices.empty() || d.indices.empty())
                        return std::nullopt;
                    if ((d.indices.size() % 3u) != 0u)
                        return std::nullopt;

                    // Jolt expects CCW triangle winding.
                    JPH::TriangleList tris;
                    tris.reserve(static_cast<int>(d.indices.size() / 3u));

                    for (size_t i = 0; i < d.indices.size(); i += 3u)
                    {
                        const uint32 i0 = d.indices[i + 0];
                        const uint32 i1 = d.indices[i + 1];
                        const uint32 i2 = d.indices[i + 2];
                        if (i0 >= d.vertices.size() || i1 >= d.vertices.size() || i2 >= d.vertices.size())
                            return std::nullopt;

                        const auto& v0 = d.vertices[i0];
                        const auto& v1 = d.vertices[i1];
                        const auto& v2 = d.vertices[i2];

                        const JPH::Vec3 p0(v0.x * bakedScale.x, v0.y * bakedScale.y, v0.z * bakedScale.z);
                        const JPH::Vec3 p1(v1.x * bakedScale.x, v1.y * bakedScale.y, v1.z * bakedScale.z);
                        const JPH::Vec3 p2(v2.x * bakedScale.x, v2.y * bakedScale.y, v2.z * bakedScale.z);
                        tris.push_back(JPH::Triangle(p0, p1, p2));
                    }

                    JPH::MeshShapeSettings settings(tris);
                    JPH::ShapeSettings::ShapeResult res = settings.Create();
                    if (res.HasError())
                    {
                        Logger::Log::Error("[Physics] Failed to create mesh shape: {}", res.GetError().c_str());
                        return std::nullopt;
                    }
                    return res.Get();
                }
                else if constexpr (std::is_same_v<T, CompoundShapeDef>)
                {
                    if (d.children.empty())
                        return std::nullopt;

                    JPH::StaticCompoundShapeSettings settings;
                    settings.mSubShapes.reserve(static_cast<int>(d.children.size()));

                    for (const auto& c : d.children)
                    {
                        const auto baseH = GenerationalVector::Handle(static_cast<uint64_t>(c.shape.Value()));
                        const JPH::ShapeRefC* baseRef = m_Impl->shapes.Get(baseH);
                        if (!baseRef || !baseRef->GetPtr())
                            return std::nullopt;

                        JPH::ShapeRefC childShape = *baseRef;

                        // Optional per-child scaling (non-uniform supported).
                        if (!(c.bakedScale.x == 1.0f && c.bakedScale.y == 1.0f && c.bakedScale.z == 1.0f))
                        {
                            const JPH::Vec3 s(c.bakedScale.x, c.bakedScale.y, c.bakedScale.z);
                            JPH::ScaledShapeSettings ss(childShape.GetPtr(), s);
                            JPH::ShapeSettings::ShapeResult scaledRes = ss.Create();
                            if (scaledRes.HasError())
                            {
                                Logger::Log::Error("[Physics] Failed to scale compound child: {}", scaledRes.GetError().c_str());
                                return std::nullopt;
                            }
                            childShape = scaledRes.Get();
                        }

                        const auto& qglm = c.rotation.GetGLM();
                        const JPH::Quat rot(static_cast<float>(qglm.x), static_cast<float>(qglm.y), static_cast<float>(qglm.z), static_cast<float>(qglm.w));
                        const JPH::Vec3 pos(c.position.x, c.position.y, c.position.z);
                        settings.AddShape(pos, rot, childShape.GetPtr());
                    }

                    JPH::ShapeSettings::ShapeResult res = settings.Create();
                    if (res.HasError())
                    {
                        Logger::Log::Error("[Physics] Failed to create compound shape: {}", res.GetError().c_str());
                        return std::nullopt;
                    }
                    return res.Get();
                }
                else if constexpr (std::is_same_v<T, HeightFieldShapeDef>)
                {
                    JPH::ShapeRefC shape = BuildHeightFieldShape(d);
                    if (!shape)
                        return std::nullopt;
                    return shape;
                }
                else if constexpr (std::is_same_v<T, PreparedHeightFieldShapeDef>)
                {
                    const auto* prepared = dynamic_cast<const JoltPreparedHeightFieldShape*>(d.Shape.get());
                    if (!prepared || !prepared->Shape)
                        return std::nullopt;
                    return prepared->Shape;
                }
                else
                {
                    return std::nullopt;
                }
            },
            def);
    };

    auto shapeOpt = makeShape(definition, bakedScale);
    if (!shapeOpt.has_value())
        return {};

    const GenerationalVector::Handle h = m_Impl->shapes.Create(std::move(*shapeOpt));

    // Heightfields remember their creation mapping so UpdateHeightFieldRegion
    // can convert raw provider samples into the shape's local height space.
    if (const auto* hfDef = std::get_if<HeightFieldShapeDef>(&definition))
        m_Impl->heightFieldInfoByShapeHandle[h.Value()] = Impl::HeightFieldCreationInfo{hfDef->Offset.y, hfDef->Scale.y};
    else if (const auto* preparedDef = std::get_if<PreparedHeightFieldShapeDef>(&definition))
    {
        const auto* prepared = static_cast<const JoltPreparedHeightFieldShape*>(preparedDef->Shape.get());
        m_Impl->heightFieldInfoByShapeHandle[h.Value()] = Impl::HeightFieldCreationInfo{prepared->OffsetY, prepared->ScaleY};
    }

    return ShapeHandle(h.Value());
}

HeightFieldShapeBuilder JoltPhysicsBackend::GetHeightFieldShapeBuilder() const
{
    return &PrepareJoltHeightFieldShape;
}

void JoltPhysicsBackend::DestroyShape(ShapeHandle shape)
{
    if (!m_Impl)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(shape.Value()));
    if (!m_Impl->shapes.IsValid(h))
        return;
    m_Impl->heightFieldInfoByShapeHandle.erase(h.Value());
    m_Impl->shapes.Destroy(h);
}
bool JoltPhysicsBackend::IsShapeValid(ShapeHandle shape) const
{
    if (!m_Impl)
        return false;
    return m_Impl->shapes.IsValid(GenerationalVector::Handle(static_cast<uint64_t>(shape.Value())));
}

bool JoltPhysicsBackend::UpdateHeightFieldRegion(BodyHandle body, ShapeHandle shape,
                                                 const float32* allSamples, uint32 gridN,
                                                 uint32 x, uint32 z,
                                                 uint32 sizeX, uint32 sizeZ)
{
    if (!m_Impl || !m_Impl->initialized || !m_Impl->tempAllocator)
        return false;
    if (!allSamples || gridN < 2 || sizeX == 0 || sizeZ == 0)
        return false;

    const auto shapeH = GenerationalVector::Handle(static_cast<uint64_t>(shape.Value()));
    const JPH::ShapeRefC* shapeRef = m_Impl->shapes.Get(shapeH);
    if (!shapeRef || !shapeRef->GetPtr() || (*shapeRef)->GetSubType() != JPH::EShapeSubType::HeightField)
        return false;

    const auto bodyH = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* bodyId = m_Impl->bodies.Get(bodyH);
    if (!bodyId)
        return false;

    const auto infoIt = m_Impl->heightFieldInfoByShapeHandle.find(shapeH.Value());
    if (infoIt == m_Impl->heightFieldInfoByShapeHandle.end())
        return false;
    const Impl::HeightFieldCreationInfo& info = infoIt->second;
    if (info.scaleY <= 0.0f)
        return false;

    // The backend owns the shape table; ShapeRefC is const only because Jolt
    // bodies share shapes immutably. This is the one sanctioned mutation site
    // (applied at the step-quiescent physics-init window). Jolt documents a
    // race between SetHeights and concurrent queries; the scheduler's waves
    // must keep every query caller out of this window. The assert enforces that
    // contract against future violators, including any caller that becomes
    // wave-concurrent.
    assert(m_Impl->activeQueryCount.load(std::memory_order_relaxed) == 0 &&
           "UpdateHeightFieldRegion while a physics query is in flight — Jolt SetHeights races queries");
    auto* hf = const_cast<JPH::HeightFieldShape*>(static_cast<const JPH::HeightFieldShape*>(shapeRef->GetPtr()));

    // A region entirely outside the grid means the provider misbehaved;
    // reject so the caller takes the rebuild path instead of silently
    // consuming the edit (advancing lastBuiltVersion with no shape change).
    if (x >= gridN || z >= gridN)
        return false;
    sizeX = std::min(sizeX, gridN - x);
    sizeZ = std::min(sizeZ, gridN - z);

    // SetHeights requires block-aligned regions; the shape's sample count is
    // itself rounded up to a block multiple (cells past gridN are permanent
    // no-collision padding, which the widened write must preserve — Jolt's
    // own constructor pads rounded-up cells with cNoCollisionValue16, so
    // writing cNoCollisionValue there matches creation exactly).
    const uint32 shapeN = hf->GetSampleCount();
    const uint32 blockSize = hf->GetBlockSize();
    // Widen one extra block in the NEGATIVE direction beyond containment:
    // SetHeights re-encodes that border block from decompressed (already
    // quantized) data, which drifts cumulatively over repeated edits along
    // the same boundary — feeding CPU truth for it avoids the drift.
    uint32 x0 = (x / blockSize) * blockSize;
    uint32 z0 = (z / blockSize) * blockSize;
    x0 = x0 >= blockSize ? x0 - blockSize : 0;
    z0 = z0 >= blockSize ? z0 - blockSize : 0;
    const uint32 x1 = std::min(((x + sizeX + blockSize - 1) / blockSize) * blockSize, shapeN);
    const uint32 z1 = std::min(((z + sizeZ + blockSize - 1) / blockSize) * blockSize, shapeN);
    const uint32 spanX = x1 - x0;
    const uint32 spanZ = z1 - z0;

    // Convert raw provider samples into the shape's local height space (the
    // exact mapping used at creation) and pre-check the fixed encode range:
    // SetHeights clamps silently, so exceeding the range must instead reject
    // the in-place path and let the caller rebuild with a re-padded range.
    std::vector<float> localHeights(static_cast<size_t>(spanX) * spanZ);
    float32 localMin = std::numeric_limits<float32>::max();
    float32 localMax = std::numeric_limits<float32>::lowest();
    for (uint32 sz = 0; sz < spanZ; ++sz)
    {
        float* row = localHeights.data() + static_cast<size_t>(sz) * spanX;
        const uint32 gz = z0 + sz;
        for (uint32 sx = 0; sx < spanX; ++sx)
        {
            const uint32 gx = x0 + sx;
            if (gx >= gridN || gz >= gridN)
            {
                row[sx] = JPH::HeightFieldShapeConstants::cNoCollisionValue;
                continue;
            }
            const float32 raw = allSamples[static_cast<size_t>(gz) * gridN + gx];
            if (raw == JPH::HeightFieldShapeConstants::cNoCollisionValue)
            {
                row[sx] = raw;
                continue;
            }
            const float32 local = info.offsetY + info.scaleY * raw;
            row[sx] = local;
            localMin = std::min(localMin, local);
            localMax = std::max(localMax, local);
        }
    }
    if (localMin <= localMax &&
        (localMin < hf->GetMinHeightValue() || localMax > hf->GetMaxHeightValue()))
        return false;

    // Capture the pre-mutation center of mass: NotifyShapeChanged needs it to
    // keep the body's position bookkeeping consistent.
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    const JPH::Vec3 prevCOM = bi.GetShape(*bodyId)->GetCenterOfMass();

    hf->SetHeights(x0, z0, spanX, spanZ, localHeights.data(), spanX, *m_Impl->tempAllocator);

    // Mandatory: SetHeights rebuilds the shape's local bounds, but the body's
    // broadphase AABB only refreshes via NotifyShapeChanged. Without it,
    // raised terrain is invisible to queries/collision until a full rebuild.
    bi.NotifyShapeChanged(*bodyId, prevCOM, /*inUpdateMassProperties*/ false, JPH::EActivation::DontActivate);
    return true;
}

void JoltPhysicsBackend::ActivateBodiesInAABB(const WorldBox& worldBox)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const std::vector<BodyInBox> bodies = FindBodiesInBox(m_Impl->physicsSystem, worldBox);
    std::vector<JPH::BodyID> ids;
    ids.reserve(bodies.size());
    for (const BodyInBox& found : bodies)
        ids.push_back(found.Id);
    if (!ids.empty())
        m_Impl->physicsSystem.GetBodyInterface().ActivateBodies(ids.data(), static_cast<int>(ids.size()));
}

void JoltPhysicsBackend::GetDynamicBodiesInAABB(const WorldBox& worldBox, std::vector<BodyBounds>& outBodies) const
{
    outBodies.clear();
    if (!m_Impl || !m_Impl->initialized)
        return;

    for (const BodyInBox& found : FindBodiesInBox(m_Impl->physicsSystem, worldBox))
    {
        BodyHandle handle;
        if (!found.IsDynamic || !m_Impl->TryMapBodyIdToHandle_MainThread(found.Id, handle))
            continue;
        outBodies.push_back({handle, found.Bounds});
    }
}

uint32 JoltPhysicsBackend::GetMovingBodyPoses(std::vector<BodyPose>& outBodies, MovedBodyRecord record)
{
    outBodies.clear();
    if (!m_Impl || !m_Impl->initialized)
        return 0;
    // A body is woken, put to sleep or moved by SetBodyTransform only under its own write lock or inside a step.
    // With every body mutex locked and no step running, neither the active list nor the record changes. The
    // write lock of a clear also keeps a move from adding to a list while it is emptied.
    const JPH::BodyLockInterface& locks = m_Impl->physicsSystem.GetBodyLockInterface();
    const JPH::BodyLockInterface::MutexMask allBodies = locks.GetAllBodiesMutexMask();
    const bool clear = record == MovedBodyRecord::Clear;
    if (clear)
        locks.LockWrite(allBodies);
    else
        locks.LockRead(allBodies);
    const uint32 count = m_Impl->physicsSystem.GetNumActiveBodies(JPH::EBodyType::RigidBody);
    const JPH::BodyID* awake = m_Impl->physicsSystem.GetActiveBodiesUnsafe(JPH::EBodyType::RigidBody);
    for (uint32 index = 0; index < count; ++index)
    {
        if (const JPH::Body* body = locks.TryGetBody(awake[index]))
            outBodies.push_back({body->GetUserData(), FromJoltPose(body->GetPosition(), body->GetRotation())});
    }
    const uint32 awakeBodies = static_cast<uint32>(outBodies.size());
    for (std::vector<JPH::BodyID>& moved : m_Impl->movedBodiesByMutex)
    {
        // A body destroyed after its move is not found: its id names an older body of that index.
        for (const JPH::BodyID& id : moved)
        {
            if (const JPH::Body* body = locks.TryGetBody(id))
                outBodies.push_back({body->GetUserData(), FromJoltPose(body->GetPosition(), body->GetRotation())});
            if (clear && m_Impl->recordedMoveByIndex[id.GetIndex()] == id)
                m_Impl->recordedMoveByIndex[id.GetIndex()] = JPH::BodyID{};
        }
        if (clear)
            moved.clear();
    }
    if (clear)
        locks.UnlockWrite(allBodies);
    else
        locks.UnlockRead(allBodies);
    return awakeBodies;
}

float32 JoltPhysicsBackend::GetContactDistance() const
{
    if (!m_Impl || !m_Impl->initialized)
        return 0.0f;
    return m_Impl->physicsSystem.GetPhysicsSettings().mSpeculativeContactDistance;
}

BodyHandle JoltPhysicsBackend::CreateBody(const BodySettings& settings)
{
    if (!m_Impl || !m_Impl->initialized)
        return {};

    // Resolve shape
    const auto shapeH = GenerationalVector::Handle(static_cast<uint64_t>(settings.shape.Value()));
    const JPH::ShapeRefC* shapeRef = m_Impl->shapes.Get(shapeH);
    if (!shapeRef || !shapeRef->GetPtr())
        return {};

    JPH::EMotionType mt = JPH::EMotionType::Dynamic;
    switch (settings.motionType)
    {
    case MotionType::Static:
        mt = JPH::EMotionType::Static;
        break;
    case MotionType::Kinematic:
        mt = JPH::EMotionType::Kinematic;
        break;
    case MotionType::Dynamic:
    default:
        mt = JPH::EMotionType::Dynamic;
        break;
    }

    // Quaternion is stored as (w,x,y,z) in GLM; Jolt is (x,y,z,w)
    const auto& qglm = settings.rotation.GetGLM();
    const JPH::Quat rot(static_cast<float>(qglm.x), static_cast<float>(qglm.y), static_cast<float>(qglm.z), static_cast<float>(qglm.w));
    const JPH::RVec3 pos = ToJoltPos(settings.position);

    const JPH::ObjectLayer layer = static_cast<JPH::ObjectLayer>(settings.layer);

    JPH::ShapeRefC bodyShape = *shapeRef;
    const JPH::Vec3 comOffset(settings.centerOfMassOffset.x, settings.centerOfMassOffset.y, settings.centerOfMassOffset.z);
    if (!comOffset.IsNearZero())
    {
        JPH::OffsetCenterOfMassShapeSettings offsetSettings(comOffset, bodyShape.GetPtr());
        JPH::ShapeSettings::ShapeResult offsetResult = offsetSettings.Create();
        if (offsetResult.HasError())
        {
            Logger::Log::Error("[Physics] Failed to offset center of mass: {}", offsetResult.GetError().c_str());
            return {};
        }
        bodyShape = offsetResult.Get();
    }

    JPH::BodyCreationSettings bcs(bodyShape.GetPtr(), pos, rot, mt, layer);
    bcs.mIsSensor = settings.isSensor;
    bcs.mAllowSleeping = settings.allowSleep;
    bcs.mLinearDamping = static_cast<float>(settings.linearDamping);
    bcs.mAngularDamping = static_cast<float>(settings.angularDamping);
    bcs.mGravityFactor = static_cast<float>(settings.gravityScale);
    bcs.mFriction = static_cast<float>(std::max(0.0f, settings.friction));
    bcs.mRestitution = static_cast<float>(Math::Clamp01(settings.restitution));
    bcs.mUserData = static_cast<uint64_t>(settings.userData);
    bcs.mLinearVelocity = JPH::Vec3(settings.linearVelocity.x, settings.linearVelocity.y, settings.linearVelocity.z);
    bcs.mAngularVelocity = JPH::Vec3(settings.angularVelocity.x, settings.angularVelocity.y, settings.angularVelocity.z);
    bcs.mMotionQuality = settings.continuousCollision ? JPH::EMotionQuality::LinearCast : JPH::EMotionQuality::Discrete;

    // Mass override (dynamic only). If mass <= 0, let Jolt compute from shape.
    if (mt == JPH::EMotionType::Dynamic && settings.mass > 0.0f)
    {
        bcs.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
        bcs.mMassPropertiesOverride.mMass = static_cast<float>(settings.mass);
    }

    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    JPH::Body* body = bi.CreateBody(bcs);
    if (!body)
        return {};

    const JPH::BodyID id = body->GetID();
    m_Impl->moveByIndex[id.GetIndex()] = {};
    const GenerationalVector::Handle h = m_Impl->bodies.Create(id);

    // Store reverse mapping for query results (BodyID -> handle)
    const uint32_t key = id.GetIndexAndSequenceNumber();
    m_Impl->bodyHandleByBodyIdKey[key] = h.Value();

    const JPH::EActivation act =
        (settings.startAwake && mt != JPH::EMotionType::Static) ? JPH::EActivation::Activate : JPH::EActivation::DontActivate;
    bi.AddBody(id, act);

    return BodyHandle(h.Value());
}

void JoltPhysicsBackend::DestroyBody(BodyHandle body)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;

    m_Impl->sleepersToWake.NoteSleepersOn(*id, m_Impl->physicsSystem);
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.RemoveBody(*id);
    bi.DestroyBody(*id);

    m_Impl->bodyHandleByBodyIdKey.erase(id->GetIndexAndSequenceNumber());
    m_Impl->bodies.Destroy(h);
}

bool JoltPhysicsBackend::IsBodyValid(BodyHandle body) const
{
    if (!m_Impl)
        return false;
    return m_Impl->bodies.IsValid(GenerationalVector::Handle(static_cast<uint64_t>(body.Value())));
}

Transform JoltPhysicsBackend::GetBodyTransform(BodyHandle body) const
{
    Transform out{};
    if (!m_Impl || !m_Impl->initialized)
        return out;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return out;

    const auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    const JPH::RVec3 p = bi.GetPosition(*id);
    const JPH::Quat q = bi.GetRotation(*id);

    return FromJoltPose(p, q);
}

WorldBox JoltPhysicsBackend::GetBodyBounds(BodyHandle body) const
{
    if (!m_Impl || !m_Impl->initialized)
        return {};

    const JPH::BodyLockRead lock(m_Impl->physicsSystem.GetBodyLockInterface(), m_Impl->FindBodyId(body));
    return lock.Succeeded() ? ExactBodyBounds(lock.GetBody()) : WorldBox{};
}

void JoltPhysicsBackend::SetBodyTransform(BodyHandle body, const Transform& transform, ActivationMode activation)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;

    const auto& qglm = transform.rotation.GetGLM();
    const JPH::Quat rot(static_cast<float>(qglm.x), static_cast<float>(qglm.y), static_cast<float>(qglm.z), static_cast<float>(qglm.w));
    const JPH::RVec3 pos = ToJoltPos(transform.position);

    const JPH::EActivation act = (activation == ActivationMode::Activate) ? JPH::EActivation::Activate : JPH::EActivation::DontActivate;
    // The body's write lock guards the move, as in the locking body interface, and the body's entry in the
    // moved-body record. The lock order is the one of the locking SetPositionAndRotation.
    const JPH::BodyLockInterface& locks = m_Impl->physicsSystem.GetBodyLockInterface();
    const JPH::BodyLockWrite lock(locks, *id);
    if (!lock.Succeeded())
        return;
    m_Impl->physicsSystem.GetBodyInterfaceNoLock().SetPositionAndRotation(*id, pos, rot, act);
    m_Impl->RecordMovedBody(*id, locks);
}

void JoltPhysicsBackend::MoveKinematic(BodyHandle body, const Transform& target, float32 deltaTime)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;

    const auto& qglm = target.rotation.GetGLM();
    const JPH::Quat rot(static_cast<float>(qglm.x), static_cast<float>(qglm.y), static_cast<float>(qglm.z), static_cast<float>(qglm.w));
    const JPH::RVec3 pos = ToJoltPos(target.position);

    const JPH::BodyLockWrite lock(m_Impl->physicsSystem.GetBodyLockInterface(), *id);
    if (!lock.Succeeded())
        return;
    const JPH::Body& moved = lock.GetBody();
    const JPH::Vec3 linearBefore = moved.GetLinearVelocity();
    const JPH::Vec3 angularBefore = moved.GetAngularVelocity();
    m_Impl->physicsSystem.GetBodyInterfaceNoLock().MoveKinematic(*id, pos, rot, deltaTime);
    m_Impl->NoteKinematicMove(moved, linearBefore, angularBefore);
}

Vector3 JoltPhysicsBackend::GetLinearVelocity(BodyHandle body) const
{
    if (!m_Impl || !m_Impl->initialized)
        return {};
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return {};

    const auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    const JPH::Vec3 v = bi.GetLinearVelocity(*id);
    return Vector3(static_cast<float32>(v.GetX()), static_cast<float32>(v.GetY()), static_cast<float32>(v.GetZ()));
}

void JoltPhysicsBackend::GetLinearVelocities(std::span<const BodyHandle> bodies, std::span<Vector3> outVelocities) const
{
    std::fill(outVelocities.begin(), outVelocities.end(), Vector3{});
    if (!m_Impl || !m_Impl->initialized || bodies.empty())
        return;
    // Every body mutex is read-locked once for the batch, so the count of locks does not grow with the bodies.
    const JPH::BodyLockInterface& locks = m_Impl->physicsSystem.GetBodyLockInterface();
    const JPH::BodyLockInterface::MutexMask allBodies = locks.GetAllBodiesMutexMask();
    locks.LockRead(allBodies);
    for (std::size_t index = 0; index < bodies.size(); ++index)
    {
        const JPH::BodyID* id =
            m_Impl->bodies.Get(GenerationalVector::Handle(static_cast<uint64_t>(bodies[index].Value())));
        const JPH::Body* body = id ? locks.TryGetBody(*id) : nullptr;
        if (!body)
            continue;
        const JPH::Vec3 velocity = body->GetLinearVelocity();
        outVelocities[index] = Vector3(static_cast<float32>(velocity.GetX()), static_cast<float32>(velocity.GetY()),
                                       static_cast<float32>(velocity.GetZ()));
    }
    locks.UnlockRead(allBodies);
}

void JoltPhysicsBackend::SetLinearVelocity(BodyHandle body, const Vector3& velocity)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;

    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.SetLinearVelocity(*id, JPH::Vec3(velocity.x, velocity.y, velocity.z));
    m_Impl->moveByIndex[id->GetIndex()].MoveKind = Impl::KinematicMove::Kind::None;
}

Vector3 JoltPhysicsBackend::GetAngularVelocity(BodyHandle body) const
{
    if (!m_Impl || !m_Impl->initialized)
        return {};
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return {};
    const auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    const JPH::Vec3 v = bi.GetAngularVelocity(*id);
    return Vector3(static_cast<float32>(v.GetX()), static_cast<float32>(v.GetY()), static_cast<float32>(v.GetZ()));
}

void JoltPhysicsBackend::SetAngularVelocity(BodyHandle body, const Vector3& velocity)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.SetAngularVelocity(*id, JPH::Vec3(velocity.x, velocity.y, velocity.z));
    m_Impl->moveByIndex[id->GetIndex()].MoveKind = Impl::KinematicMove::Kind::None;
}

void JoltPhysicsBackend::AddForce(BodyHandle body, const Vector3& force)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.AddForce(*id, JPH::Vec3(force.x, force.y, force.z), JPH::EActivation::Activate);
}

void JoltPhysicsBackend::AddForceAtPosition(BodyHandle body, const Vector3& force, const WorldPosition& worldPosition)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.AddForce(*id, JPH::Vec3(force.x, force.y, force.z), ToJoltPos(worldPosition), JPH::EActivation::Activate);
}

void JoltPhysicsBackend::AddTorque(BodyHandle body, const Vector3& torque)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.AddTorque(*id, JPH::Vec3(torque.x, torque.y, torque.z), JPH::EActivation::Activate);
}

void JoltPhysicsBackend::AddImpulse(BodyHandle body, const Vector3& impulse)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.AddImpulse(*id, JPH::Vec3(impulse.x, impulse.y, impulse.z));
}

void JoltPhysicsBackend::AddImpulseAtPosition(BodyHandle body, const Vector3& impulse, const WorldPosition& worldPosition)
{
    if (!m_Impl || !m_Impl->initialized)
        return;
    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(body.Value()));
    const JPH::BodyID* id = m_Impl->bodies.Get(h);
    if (!id)
        return;
    auto& bi = m_Impl->physicsSystem.GetBodyInterface();
    bi.AddImpulse(*id, JPH::Vec3(impulse.x, impulse.y, impulse.z), ToJoltPos(worldPosition));
}

namespace
{
// Scope guard for the query/mutation debug contract (see Impl::activeQueryCount).
struct ActiveQueryScope
{
    std::atomic<int32_t>& Count;
    explicit ActiveQueryScope(std::atomic<int32_t>& count) : Count(count)
    {
        Count.fetch_add(1, std::memory_order_relaxed);
    }
    ~ActiveQueryScope() { Count.fetch_sub(1, std::memory_order_relaxed); }
};

// The broad-phase trees a query's layer mask reaches: object layer 0 lives in the Static tree and
// every other layer in the Dynamic tree (GE_BroadPhaseLayerInterface).
class QueryBroadPhaseLayerFilter final : public JPH::BroadPhaseLayerFilter
{
public:
    explicit QueryBroadPhaseLayerFilter(const CollisionFilter& filter) : m_LayerMask(filter.layerMask) {}
    bool ShouldCollide(JPH::BroadPhaseLayer layer) const override
    {
        constexpr uint32 kStaticBit = 1u << static_cast<uint32>(Layers::Static);
        return (m_LayerMask & (layer == BroadPhaseLayers::Static ? kStaticBit : ~kStaticBit)) != 0u;
    }
private:
    uint32 m_LayerMask;
};

class QueryLayerFilter final : public JPH::ObjectLayerFilter
{
public:
    explicit QueryLayerFilter(const CollisionFilter& filter) : m_Filter(filter) {}
    bool ShouldCollide(JPH::ObjectLayer layer) const override { return m_Filter.PassesLayer(layer); }
private:
    const CollisionFilter& m_Filter;
};

class QueryBodyFilter final : public JPH::BodyFilter
{
public:
    /// `ignored`: the body of CollisionFilter::ignoredBody, or an invalid id for none.
    QueryBodyFilter(bool ignoreSensors, JPH::BodyID ignored) : m_Ignored(ignored), m_IgnoreSensors(ignoreSensors) {}
    bool ShouldCollide(const JPH::BodyID& id) const override { return id != m_Ignored; }
    bool ShouldCollideLocked(const JPH::Body& body) const override
    {
        return !m_IgnoreSensors || !body.IsSensor();
    }
private:
    JPH::BodyID m_Ignored;
    bool m_IgnoreSensors;
};

// Keeps each body's nearest hit along a ray: a mesh or a compound reports one hit per triangle or
// child it crosses, and RayCastAll returns bodies, not surface crossings.
class NearestHitPerBodyCollector final : public JPH::CastRayCollector
{
public:
    std::vector<JPH::RayCastResult> hits;

    void AddHit(const JPH::RayCastResult& hit) override
    {
        for (JPH::RayCastResult& kept : hits)
        {
            if (kept.mBodyID == hit.mBodyID)
            {
                if (hit.mFraction < kept.mFraction)
                    kept = hit;
                return;
            }
        }
        hits.push_back(hit);
    }
};

// Nearest first; equal distances by body id, so the order does not follow the broad phase's tree
// layout, which changes when the broad phase is rebuilt.
bool IsNearerHit(const JPH::RayCastResult& a, const JPH::RayCastResult& b)
{
    if (a.mFraction != b.mFraction)
        return a.mFraction < b.mFraction;
    return a.mBodyID < b.mBodyID;
}

// The ray a query casts: the direction normalised and scaled to maxDistance, so a hit's fraction
// times maxDistance is its distance. False for a zero direction.
bool MakeQueryRay(const RayCastQuery& query, JPH::RRayCast& outRay)
{
    const Vector3 dir = query.direction;
    const float32 lenSq = dir.x * dir.x + dir.y * dir.y + dir.z * dir.z;
    if (lenSq <= 0.0f)
        return false;

    const float32 scale = query.maxDistance / std::sqrt(lenSq);
    outRay.mOrigin = ToJoltPos(query.origin);
    outRay.mDirection = JPH::Vec3(dir.x * scale, dir.y * scale, dir.z * scale);
    return true;
}
} // namespace

RayCastResult JoltPhysicsBackend::Impl::RayHit(const JPH::RRayCast& ray, float32 maxDistance,
                                               const JPH::RayCastResult& hit) const
{
    RayCastResult result;
    const auto it = bodyHandleByBodyIdKey.find(hit.mBodyID.GetIndexAndSequenceNumber());
    if (it != bodyHandleByBodyIdKey.end())
        result.body = BodyHandle(it->second);

    const JPH::RVec3 p = ray.GetPointOnRay(hit.mFraction);
    result.hitPoint = FromJoltPos(p);
    result.distance = maxDistance * static_cast<float32>(hit.mFraction);

    JPH::BodyLockRead lock(physicsSystem.GetBodyLockInterface(), hit.mBodyID);
    if (lock.Succeeded())
    {
        const JPH::Body& b = lock.GetBody();
        const JPH::Vec3 n = b.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, p);
        result.hitNormal = Vector3(static_cast<float32>(n.GetX()), static_cast<float32>(n.GetY()), static_cast<float32>(n.GetZ()));
        result.userData = static_cast<uint64>(b.GetUserData());
    }
    return result;
}

bool JoltPhysicsBackend::RayCast(const RayCastQuery& query, RayCastResult& outResult) const
{
    outResult = {};
    if (!m_Impl || !m_Impl->initialized)
        return false;
    ActiveQueryScope queryScope(m_Impl->activeQueryCount);

    JPH::RRayCast ray;
    if (!MakeQueryRay(query, ray))
        return false;

    JPH::RayCastResult hit;
    if (!m_Impl->physicsSystem.GetNarrowPhaseQuery().CastRay(ray, hit, QueryBroadPhaseLayerFilter(query.filter),
                                                             QueryLayerFilter(query.filter),
                                                             QueryBodyFilter(query.filter.ignoreSensors,
                                                                             m_Impl->FindBodyId(query.filter.ignoredBody))))
        return false;

    outResult = m_Impl->RayHit(ray, query.maxDistance, hit);
    return true;
}

bool JoltPhysicsBackend::RayCastAll(const RayCastQuery& query, std::vector<RayCastResult>& outResults, uint32 maxResults) const
{
    outResults.clear();
    if (!m_Impl || !m_Impl->initialized || maxResults == 0)
        return false;
    ActiveQueryScope queryScope(m_Impl->activeQueryCount);

    JPH::RRayCast ray;
    if (!MakeQueryRay(query, ray))
        return false;

    // Default settings, as the single-hit cast: convex shapes are solid, back faces are not hit.
    NearestHitPerBodyCollector collector;
    m_Impl->physicsSystem.GetNarrowPhaseQuery().CastRay(ray, JPH::RayCastSettings{}, collector,
                                                        QueryBroadPhaseLayerFilter(query.filter),
                                                        QueryLayerFilter(query.filter),
                                                        QueryBodyFilter(query.filter.ignoreSensors,
                                                                        m_Impl->FindBodyId(query.filter.ignoredBody)));

    std::vector<JPH::RayCastResult>& hits = collector.hits;
    std::sort(hits.begin(), hits.end(), IsNearerHit);
    hits.resize(std::min<size_t>(hits.size(), maxResults));

    outResults.reserve(hits.size());
    for (const JPH::RayCastResult& hit : hits)
        outResults.push_back(m_Impl->RayHit(ray, query.maxDistance, hit));
    return !outResults.empty();
}

bool JoltPhysicsBackend::BoxOverlap(const BoxOverlapQuery& query, std::vector<OverlapResult>& outResults, uint32 maxResults) const
{
    outResults.clear();
    if (!m_Impl || !m_Impl->initialized || maxResults == 0)
        return false;

    const auto finite = [](const Vector3& v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    const auto& q = query.rotation.GetGLM();
    const double lengthSq = double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w;
    const WorldPosition& c = query.center;
    if (!std::isfinite(c.X) || !std::isfinite(c.Y) || !std::isfinite(c.Z) || !finite(query.halfExtents) ||
        query.halfExtents.x <= 0.0f || query.halfExtents.y <= 0.0f || query.halfExtents.z <= 0.0f ||
        !std::isfinite(lengthSq) || lengthSq <= 0.0f)
        return false;

    ActiveQueryScope queryScope(m_Impl->activeQueryCount);
    const QueryLayerFilter layerFilter(query.filter);
    const QueryBodyFilter bodyFilter(query.filter.ignoreSensors, m_Impl->FindBodyId(query.filter.ignoredBody));

    class OverlapCollector final : public JPH::CollideShapeCollector
    {
    public:
        struct Hit { JPH::BodyID body; uint64 userData; };
        std::vector<Hit> hits;
        explicit OverlapCollector(uint32 max) : m_MaxCount(max) {}

        void OnBody(const JPH::Body& body) override
        {
            // NarrowPhaseQuery holds the body read lock here; AddHit runs after
            // releasing it, with the transformed shape kept alive by Jolt.
            m_UserData = static_cast<uint64>(body.GetUserData());
        }

        void AddHit(const JPH::CollideShapeResult& hit) override
        {
            if (ShouldEarlyOut() || std::any_of(hits.begin(), hits.end(), [&](const Hit& old)
                { return old.body == hit.mBodyID2; }))
                return;
            // A mesh/compound may report several contacts for one body. Count
            // native bodies, including those without an engine BodyHandle.
            hits.push_back({hit.mBodyID2, m_UserData});
            if (hits.size() >= m_MaxCount)
                ForceEarlyOut();
        }
    private:
        uint32 m_MaxCount;
        uint64 m_UserData = 0;
    };

    // Broadphase bounds are only candidates: a heightfield's remote peak must
    // not obstruct empty space above a low part of that same body.
    const JPH::BoxShape box(JPH::Vec3(query.halfExtents.x, query.halfExtents.y, query.halfExtents.z), 0.0f);
    const double inverseLength = 1.0 / std::sqrt(lengthSq);
    const JPH::Quat rotation(static_cast<float>(q.x * inverseLength), static_cast<float>(q.y * inverseLength),
                             static_cast<float>(q.z * inverseLength), static_cast<float>(q.w * inverseLength));
    const JPH::RVec3 center = ToJoltPos(c);
    JPH::CollideShapeSettings settings;
    // Overlap has no travel direction; both sides of a mesh can obstruct it.
    settings.mBackFaceMode = JPH::EBackFaceMode::CollideWithBackFaces;
    OverlapCollector collector(maxResults);
    m_Impl->physicsSystem.GetNarrowPhaseQuery().CollideShape(
        &box, JPH::Vec3::sReplicate(1.0f), JPH::RMat44::sRotationTranslation(rotation, center),
        settings, center, collector, {}, layerFilter, bodyFilter);

    outResults.reserve(collector.hits.size());
    for (const auto& hit : collector.hits)
    {
        OverlapResult result;

        const uint32_t key = hit.body.GetIndexAndSequenceNumber();
        auto it = m_Impl->bodyHandleByBodyIdKey.find(key);
        if (it != m_Impl->bodyHandleByBodyIdKey.end())
            result.body = BodyHandle(it->second);

        result.userData = hit.userData;
        outResults.push_back(result);
    }

    return !outResults.empty();
}

void JoltPhysicsBackend::SetContactCallback(ContactCallback callback)
{
    if (!m_Impl)
        return;
    m_Impl->contactCallback = std::move(callback);
}

void JoltPhysicsBackend::SetTriggerCallback(TriggerCallback callback)
{
    if (!m_Impl)
        return;
    m_Impl->triggerCallback = std::move(callback);
}

void JoltPhysicsBackend::ProcessEvents()
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    // Drain raw events captured from worker threads.
    // We do all caching and callback dispatching on the main thread here.
    Impl::RawEvent re{};
    while (m_Impl->rawEvents.try_dequeue(re))
    {
        switch (re.type)
        {
        case Impl::RawEventType::ContactAdded:
        case Impl::RawEventType::ContactPersisted:
        {
            // Update cache for removals (and to provide stable payloads).
            Impl::CachedPair c{};
            c.body1 = re.body1;
            c.body2 = re.body2;
            (void)m_Impl->TryMapBodyIdToHandle_MainThread(re.body1, c.handle1);
            (void)m_Impl->TryMapBodyIdToHandle_MainThread(re.body2, c.handle2);
            c.userData1 = re.userData1;
            c.userData2 = re.userData2;
            c.isSensor = re.isSensor;
            c.body1IsSensor = re.body1IsSensor;
            c.body2IsSensor = re.body2IsSensor;
            c.lastPoint = re.point;
            c.lastNormal = re.normal;
            m_Impl->pairCache[re.pair] = c;

            if (re.isSensor)
            {
                // Trigger enter/stay. For now we emit only enter on ContactAdded.
                if (!m_Impl->triggerCallback)
                    break;
                if (re.type != Impl::RawEventType::ContactAdded)
                    break;

                const bool body1Trigger = re.body1IsSensor; // if both are sensors, treat body1 as trigger
                TriggerEvent e{};
                e.trigger = body1Trigger ? c.handle1 : c.handle2;
                e.other = body1Trigger ? c.handle2 : c.handle1;
                e.triggerUserData = body1Trigger ? c.userData1 : c.userData2;
                e.otherUserData = body1Trigger ? c.userData2 : c.userData1;
                e.isEntering = true;
                m_Impl->triggerCallback(e);
            }
            else
            {
                if (!m_Impl->contactCallback)
                    break;

                ContactEvent e{};
                e.bodyA = c.handle1;
                e.bodyB = c.handle2;
                e.userDataA = c.userData1;
                e.userDataB = c.userData2;
                e.state = (re.type == Impl::RawEventType::ContactAdded) ? ContactState::Begin : ContactState::Persist;
                e.point = re.point;
                e.normal = re.normal;
                e.impulse = 0.0f;
                m_Impl->contactCallback(e);
            }
            break;
        }

        case Impl::RawEventType::ContactRemoved:
        {
            auto it = m_Impl->pairCache.find(re.pair);
            if (it == m_Impl->pairCache.end())
                break;
            const Impl::CachedPair c = it->second;
            m_Impl->pairCache.erase(it);

            if (c.isSensor)
            {
                if (!m_Impl->triggerCallback)
                    break;
                const bool body1Trigger = c.body1IsSensor;
                TriggerEvent e{};
                e.trigger = body1Trigger ? c.handle1 : c.handle2;
                e.other = body1Trigger ? c.handle2 : c.handle1;
                e.triggerUserData = body1Trigger ? c.userData1 : c.userData2;
                e.otherUserData = body1Trigger ? c.userData2 : c.userData1;
                e.isEntering = false;
                m_Impl->triggerCallback(e);
            }
            else
            {
                if (!m_Impl->contactCallback)
                    break;
                ContactEvent e{};
                e.bodyA = c.handle1;
                e.bodyB = c.handle2;
                e.userDataA = c.userData1;
                e.userDataB = c.userData2;
                e.state = ContactState::End;
                e.point = c.lastPoint;
                e.normal = c.lastNormal;
                e.impulse = 0.0f;
                m_Impl->contactCallback(e);
            }
            break;
        }
        }
    }
}

CharacterHandle JoltPhysicsBackend::CreateCharacter(const CharacterSettings& settings)
{
    if (!m_Impl || !m_Impl->initialized)
        return {};

    JPH::RefConst<JPH::Shape> shape = MakeCharacterCapsule(settings.radius, settings.height);
    if (!shape)
    {
        Logger::Log::Error("[Physics] Character capsule invalid (radius={}, height={})",
                           settings.radius,
                           settings.height);
        return {};
    }

    Impl::CharacterSlot slot;
    slot.motor = settings.motor;
    slot.maxStepHeight = settings.maxStepHeight;
    slot.gravityScale = settings.gravityScale;
    slot.radius = settings.radius;
    slot.layer = static_cast<JPH::ObjectLayer>(settings.layer);
    slot.placedAtStep = m_Impl->stepCount;

    const JPH::RVec3 pos = ToJoltPos(settings.position);
    const JPH::Quat rot = ToJoltQuat(settings.rotation);
    const float maxSlope = JPH::DegreesToRadians(static_cast<float>(settings.maxSlopeAngleDegrees));

    if (settings.motor == CharacterMotor::Dynamic)
    {
        JPH::CharacterSettings cs;
        cs.mShape = shape;
        cs.mUp = JPH::Vec3::sAxisY();
        cs.mMaxSlopeAngle = maxSlope;
        cs.mSupportingVolume = JPH::Plane(JPH::Vec3::sAxisY(), -static_cast<float>(settings.radius));
        cs.mLayer = slot.layer;
        cs.mMass = static_cast<float>(settings.mass);
        cs.mGravityFactor = static_cast<float>(settings.gravityScale);
        slot.dynamicChar = new JPH::Character(&cs, pos, rot, settings.userData, &m_Impl->physicsSystem);
        slot.dynamicChar->AddToPhysicsSystem(JPH::EActivation::Activate);
        m_Impl->MarkCharacterBody(slot, true);
    }
    else
    {
        JPH::CharacterVirtualSettings vs;
        vs.mShape = shape;
        vs.mUp = JPH::Vec3::sAxisY();
        vs.mMaxSlopeAngle = maxSlope;
        vs.mSupportingVolume = JPH::Plane(JPH::Vec3::sAxisY(), -static_cast<float>(settings.radius));
        vs.mMass = static_cast<float>(settings.mass);
        vs.mCharacterPadding = static_cast<float>(settings.skinWidth);
        slot.kinematic =
            new JPH::CharacterVirtual(&vs, pos, rot, settings.userData, &m_Impl->physicsSystem);
    }

    const GenerationalVector::Handle h = m_Impl->characters.Create(std::move(slot));
    return CharacterHandle(h.Value());
}

void JoltPhysicsBackend::DestroyCharacter(CharacterHandle character)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return;
    if (slot->dynamicChar)
        m_Impl->sleepersToWake.NoteSleepersOn(slot->dynamicChar->GetBodyID(), m_Impl->physicsSystem);
    m_Impl->ReleaseCharacterSlot(*slot);
    m_Impl->characters.Destroy(h);
}

bool JoltPhysicsBackend::IsCharacterValid(CharacterHandle character) const
{
    if (!m_Impl)
        return false;
    return m_Impl->characters.IsValid(GenerationalVector::Handle(static_cast<uint64_t>(character.Value())));
}

Transform JoltPhysicsBackend::GetCharacterTransform(CharacterHandle character) const
{
    Transform out{};
    if (!m_Impl || !m_Impl->initialized)
        return out;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    const Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return out;

    JPH::RVec3 p;
    JPH::Quat q;
    if (slot->kinematic)
    {
        p = slot->kinematic->GetPosition();
        q = slot->kinematic->GetRotation();
    }
    else if (slot->dynamicChar)
    {
        p = slot->dynamicChar->GetPosition();
        q = slot->dynamicChar->GetRotation();
    }
    else
        return out;

    out.position = FromJoltPos(p);
    out.rotation = Quaternion(static_cast<float32>(q.GetW()),
                              static_cast<float32>(q.GetX()),
                              static_cast<float32>(q.GetY()),
                              static_cast<float32>(q.GetZ()));
    return out;
}

void JoltPhysicsBackend::SetCharacterPosition(CharacterHandle character, const WorldPosition& position)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return;

    // The ground state and the contacts are those of the old place until they are found again here, so the
    // next step does not stand the character on the ground it left.
    const JPH::Vec3 velocity = slot->GetVelocityOnGround();
    slot->carry = JPH::Vec3::sZero();
    slot->carryTakenBySolid = JPH::Vec3::sZero();
    slot->placedAtStep = m_Impl->stepCount;
    slot->hasJumped = false;
    slot->SetVelocityOnGround(velocity);
    const JPH::RVec3 pos = ToJoltPos(position);
    if (slot->kinematic)
    {
        slot->kinematic->SetPosition(pos);
        if (m_Impl->tempAllocator)
            slot->kinematic->RefreshContacts(m_Impl->physicsSystem.GetDefaultBroadPhaseLayerFilter(slot->layer),
                                             m_Impl->physicsSystem.GetDefaultLayerFilter(slot->layer),
                                             JPH::BodyFilter{}, JPH::ShapeFilter{}, *m_Impl->tempAllocator);
    }
    else if (slot->dynamicChar)
    {
        slot->dynamicChar->SetPosition(pos, JPH::EActivation::Activate);
        UpdateGroundState(*slot->dynamicChar, Impl::DynamicGroundSeparation(*slot));
    }
}

void JoltPhysicsBackend::SetCharacterRotation(CharacterHandle character, const Quaternion& rotation)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return;

    const JPH::Quat rot = ToJoltQuat(rotation);
    if (slot->kinematic)
        slot->kinematic->SetRotation(rot);
    else if (slot->dynamicChar)
        slot->dynamicChar->SetRotation(rot, JPH::EActivation::Activate);
}

Vector3 JoltPhysicsBackend::GetCharacterLinearVelocity(CharacterHandle character) const
{
    if (!m_Impl || !m_Impl->initialized)
        return {};

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    const Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return {};

    return slot->GetCharacter() ? FromJoltVec3(slot->GetVelocityOnGround()) : Vector3{};
}

void JoltPhysicsBackend::SetCharacterLinearVelocity(CharacterHandle character, const Vector3& velocity)
{
    if (!m_Impl || !m_Impl->initialized)
        return;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return;

    if (!slot->GetCharacter())
        return;
    const JPH::Vec3 newVelocity(velocity.x, velocity.y, velocity.z);
    const JPH::Vec3 oldVelocity = slot->GetVelocityOnGround();
    const JPH::Vec3 up = slot->GetCharacter()->GetUp();
    // A caller that gives the same velocity in each step only gives back what gravity took.
    const float takenByGravity = -slot->fallOfStep.Dot(up);
    const float speedBefore = Impl::FindSpeedFromGround(*slot, oldVelocity) + takenByGravity;
    const float speedGained = Impl::FindSpeedFromGround(*slot, newVelocity) - std::max(speedBefore, 0.0f);
    // A character that stops or turns on a ramp also goes away from it, with the speed up that it had. This is no jump.
    const float upSpeedGained = (newVelocity - oldVelocity).Dot(up) - takenByGravity;
    if (std::min(speedGained, upSpeedGained) > kJumpSpeedThreshold)
        slot->hasJumped = true;
    slot->SetVelocityOnGround(newVelocity);
}

bool JoltPhysicsBackend::IsCharacterGrounded(CharacterHandle character) const
{
    if (!m_Impl || !m_Impl->initialized)
        return false;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    const Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    return slot && slot->IsOnGround();
}

Vector3 JoltPhysicsBackend::GetCharacterGroundNormal(CharacterHandle character) const
{
    if (!m_Impl || !m_Impl->initialized)
        return Vector3(0.0f, 1.0f, 0.0f);

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    const Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return Vector3(0.0f, 1.0f, 0.0f);

    const JPH::CharacterBase* base = slot->GetCharacter();
    if (!base)
        return Vector3(0.0f, 1.0f, 0.0f);
    return FromJoltVec3(base->GetGroundNormal());
}

Vector3 JoltPhysicsBackend::GetCharacterGroundVelocity(CharacterHandle character) const
{
    if (!m_Impl || !m_Impl->initialized)
        return {};

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    const Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    if (!slot)
        return {};
    // On the ground this is the velocity of the ground itself, also at a wall that stops the character.
    return FromJoltVec3(slot->IsOnGround() ? slot->carry + slot->carryTakenBySolid : slot->carry);
}

uint64 JoltPhysicsBackend::GetCharacterGroundUserData(CharacterHandle character) const
{
    if (!m_Impl || !m_Impl->initialized)
        return 0u;

    const auto h = GenerationalVector::Handle(static_cast<uint64_t>(character.Value()));
    const Impl::CharacterSlot* slot = m_Impl->characters.Get(h);
    return slot && slot->IsOnGround() ? slot->GetCharacter()->GetGroundUserData() : 0u;
}

} // namespace GameEngine::Physics
