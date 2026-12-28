#pragma once

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Character/Character.h>
#include <Jolt/Physics/Collision/CollideShape.h>

#include <algorithm>
#include <limits>

namespace GameEngine::Physics
{
/// How far below a dynamic character the ground is on which it rests, in meters.
inline constexpr float kRestingReach = 0.02f;

/// Finds the distance to the nearest surface that the character can stand on.
class NearestGroundCollector final : public JPH::CollideShapeCollector
{
public:
    explicit NearestGroundCollector(const JPH::Character& character)
        : m_Character(character)
    {
    }

    void AddHit(const JPH::CollideShapeResult& inResult) override
    {
        if (!m_Character.IsSlopeTooSteep(-inResult.mPenetrationAxis.Normalized()))
            m_Distance = std::min(m_Distance, std::max(-inResult.mPenetrationDepth, 0.0f));
    }

    /// In meters. Infinity when there is none.
    float GetDistance() const { return m_Distance; }

private:
    const JPH::Character& m_Character;
    float m_Distance = std::numeric_limits<float>::infinity();
};

/// Finds the wall that took the most of a lost velocity.
class WallCollector final : public JPH::CollideShapeCollector
{
public:
    WallCollector(JPH::Vec3Arg lost, JPH::Vec3Arg up)
        : m_Lost(lost)
        , m_Up(up)
        , m_IntoWall(lost.Normalized())
    {
    }

    void AddHit(const JPH::CollideShapeResult& inResult) override
    {
        const JPH::Vec3 axis = inResult.mPenetrationAxis.Normalized();
        const JPH::Vec3 intoWall = (axis - axis.Dot(m_Up) * m_Up).NormalizedOr(JPH::Vec3::sZero());
        const float speed = intoWall.Dot(m_Lost);
        if (speed <= m_Speed)
            return;
        m_Speed = speed;
        m_IntoWall = intoWall;
    }

    /// The horizontal direction into the wall. Without a wall, the direction of the lost velocity.
    JPH::Vec3 GetDirection() const { return m_IntoWall; }

private:
    JPH::Vec3 m_Lost;
    JPH::Vec3 m_Up;
    JPH::Vec3 m_IntoWall;
    float m_Speed = 0.0f;
};

template <typename Collector>
void CollideCharacter(const JPH::Character& character, float reach, Collector& collector)
{
    JPH::RVec3 position;
    JPH::Quat rotation;
    character.GetPositionAndRotation(position, rotation);
    character.CheckCollision(position, rotation, character.GetLinearVelocity(), reach, character.GetShape(), position,
                             collector);
}

/// Updates the ground state. `reach` is how far below the character its ground can be, in meters.
/// The library takes the most level surface in reach. A platform and the floor under it are both level, so the search
/// ends at the nearest one.
inline void UpdateGroundState(JPH::Character& character, float reach)
{
    character.PostSimulation(std::min(kRestingReach, reach));
    if (character.GetGroundState() == JPH::CharacterBase::EGroundState::OnGround)
        return;
    NearestGroundCollector nearest(character);
    CollideCharacter(character, reach, nearest);
    character.PostSimulation(std::min(nearest.GetDistance() + kRestingReach, reach));
}

/// The horizontal direction into the wall that took `lost` from the velocity. The friction of the wall takes a part
/// along it too, so `lost` alone does not point into the wall.
inline JPH::Vec3 FindDirectionIntoWall(const JPH::Character& character, JPH::Vec3Arg lost)
{
    constexpr float kWallReach = 0.05f;
    WallCollector wall(lost, character.GetUp());
    CollideCharacter(character, kWallReach, wall);
    return wall.GetDirection();
}
} // namespace GameEngine::Physics
