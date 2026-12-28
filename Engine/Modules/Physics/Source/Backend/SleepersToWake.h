#pragma once

#include "Types/Types.h"

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include <utility>
#include <vector>

namespace GameEngine::Physics
{
// The sleeping bodies that touch a body that goes away. The physics library lets them sleep in the air, so the next step
// wakes them. A body that is gone too by then costs no wake, so a scene that ends wakes nothing.
class SleepersToWake
{
public:
    // `movingBodies` is the broad-phase layer of the dynamic bodies.
    void Reset(uint32 maxBodies, JPH::BroadPhaseLayer movingBodies)
    {
        m_IdByIndex.assign(maxBodies, JPH::BodyID());
        m_Noted.clear();
        m_MovingBodies = movingBodies;
    }

    // Notes the sleepers on `going`, which is still in the world. A trigger holds nothing up, and neither does a body on
    // a layer that does not collide with the sleeper.
    void NoteSleepersOn(const JPH::BodyID& going, const JPH::PhysicsSystem& physicsSystem)
    {
        JPH::TransformedShape shape;
        JPH::ObjectLayer layer{};
        {
            const JPH::BodyLockRead lock(physicsSystem.GetBodyLockInterface(), going);
            if (!lock.Succeeded() || lock.GetBody().IsSensor())
                return;
            shape = lock.GetBody().GetTransformedShape();
            layer = lock.GetBody().GetObjectLayer();
        }
        JPH::CollideShapeSettings touching;
        touching.mMaxSeparationDistance = physicsSystem.GetPhysicsSettings().mSpeculativeContactDistance + kRestingGap;
        Collector collector(*this);
        physicsSystem.GetNarrowPhaseQuery().CollideShape(
            shape.mShape, shape.GetShapeScale(), shape.GetCenterOfMassTransform(), touching, shape.mShapePositionCOM,
            collector, JPH::SpecifiedBroadPhaseLayerFilter(m_MovingBodies), physicsSystem.GetDefaultLayerFilter(layer),
            Filter(*this, going));
    }

    void Wake(JPH::BodyInterface& bodies)
    {
        for (const uint32 index : m_Noted)
            bodies.ActivateBody(std::exchange(m_IdByIndex[index], JPH::BodyID()));
        m_Noted.clear();
    }

private:
    // Two bodies at rest can be this much farther apart, in meters, than the distance at which a contact starts.
    static constexpr float kRestingGap = 0.01f;

    // Passes each dynamic body that is asleep and not noted yet.
    class Filter final : public JPH::BodyFilter
    {
    public:
        Filter(const SleepersToWake& sleepers, const JPH::BodyID& going) : m_Sleepers(sleepers), m_Going(going) {}
        bool ShouldCollide(const JPH::BodyID& id) const override
        {
            return id != m_Going && m_Sleepers.m_IdByIndex[id.GetIndex()] != id;
        }
        bool ShouldCollideLocked(const JPH::Body& body) const override { return body.IsDynamic() && !body.IsActive(); }

    private:
        const SleepersToWake& m_Sleepers;
        JPH::BodyID m_Going;
    };

    class Collector final : public JPH::CollideShapeCollector
    {
    public:
        explicit Collector(SleepersToWake& sleepers) : m_Sleepers(sleepers) {}
        void AddHit(const JPH::CollideShapeResult& hit) override
        {
            JPH::BodyID& noted = m_Sleepers.m_IdByIndex[hit.mBodyID2.GetIndex()];
            if (noted.IsInvalid())
                m_Sleepers.m_Noted.push_back(hit.mBodyID2.GetIndex());
            noted = hit.mBodyID2;
            ForceEarlyOut();
        }
        // One hit is enough for a sleeper, and the query then goes on with the next one.
        void OnBodyEnd() override { ResetEarlyOutFraction(); }

    private:
        SleepersToWake& m_Sleepers;
    };

    // For each body index, the id of its noted sleeper, or an invalid id. m_Noted has each such index once, so it stays
    // within the count of bodies also in a world that does not step.
    std::vector<JPH::BodyID> m_IdByIndex;
    std::vector<uint32> m_Noted;
    JPH::BroadPhaseLayer m_MovingBodies{};
};
} // namespace GameEngine::Physics
