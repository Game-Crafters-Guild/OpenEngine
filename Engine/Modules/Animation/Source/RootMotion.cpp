#include "Animation/RootMotion.h"

#include "Animation/Skeleton/SkeletonData.h"

#include <cmath>
#include <cstddef>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace GameEngine
{
namespace Animation
{

RootMotionDelta RootMotionDelta::Blend(const RootMotionDelta& a, const RootMotionDelta& b, float weight)
{
    RootMotionDelta result;
    result.Translation = a.Translation + (b.Translation - a.Translation) * weight;
    result.Rotation = Mathematics::Quaternion::Slerp(a.Rotation, b.Rotation, weight);
    return result;
}

std::optional<ParentRest> RestAboveBone(const SkeletonData& skeleton, uint32_t bone)
{
    std::optional<ParentRest> rest;
    int32_t ancestor = bone < skeleton.Parent.size() ? skeleton.Parent[bone] : -1;
    // Parent first, so each bone above goes on the left; a bad parent index ends the walk.
    for (uint32_t depth = 0; ancestor >= 0 && static_cast<uint32_t>(ancestor) < skeleton.BoneCount && depth < skeleton.BoneCount;
         ++depth)
    {
        const size_t index = static_cast<size_t>(ancestor);
        glm::quat turn(1.0f, 0.0f, 0.0f, 0.0f);
        if (skeleton.RestRotation.size() >= (index + 1) * 4u)
            turn = glm::quat(skeleton.RestRotation[index * 4u + 3u], skeleton.RestRotation[index * 4u],
                             skeleton.RestRotation[index * 4u + 1u], skeleton.RestRotation[index * 4u + 2u]);
        glm::vec3 scale(1.0f);
        if (skeleton.RestScale.size() >= (index + 1) * 3u)
            scale = glm::vec3(skeleton.RestScale[index * 3u], skeleton.RestScale[index * 3u + 1u],
                              skeleton.RestScale[index * 3u + 2u]);
        if (turn != glm::quat(1.0f, 0.0f, 0.0f, 0.0f) || scale != glm::vec3(1.0f))
        {
            if (!rest)
                rest = ParentRest{Mathematics::Quaternion::Identity(), Mathematics::Matrix3x3::Identity()};
            turn = glm::normalize(turn);
            const glm::mat3 linear = glm::mat3_cast(turn) * glm::mat3(glm::vec3(scale.x, 0.0f, 0.0f),
                                                                    glm::vec3(0.0f, scale.y, 0.0f),
                                                                    glm::vec3(0.0f, 0.0f, scale.z));
            rest->Turn = Mathematics::Quaternion(glm::normalize(turn * rest->Turn.GetGLM()));
            rest->Linear = Mathematics::Matrix3x3(linear) * rest->Linear;
        }
        ancestor = index < skeleton.Parent.size() ? skeleton.Parent[index] : -1;
    }
    return rest;
}

float TurnAboutUpOverRest(const Mathematics::Quaternion& rotation, const Mathematics::Quaternion& rest)
{
    if (rotation.GetGLM() == rest.GetGLM())
        return 0.0f;
    // The twist of a turn about up is its w and y parts, normalized; its angle is 2 atan2(y, w).
    // q and -q are the same turn, so the angle is read with w >= 0 and lies in [-pi, pi].
    const glm::quat overRest = rotation.GetGLM() * glm::conjugate(rest.GetGLM());
    const float sign = overRest.w < 0.0f ? -1.0f : 1.0f;
    const float turn = overRest.y == 0.0f ? 0.0f : 2.0f * std::atan2(sign * overRest.y, sign * overRest.w);
    // The one threshold of root motion: a facing nearer its rest than this is float noise of a key that equals its rest
    // (a slerp of equal keys mixes their parts). It holds the facing, not a step's turn, so a slow turn is all kept: the
    // turn of a step is the difference of two facings.
    return std::abs(turn) < kNoTurn ? 0.0f : turn;
}

Mathematics::Quaternion TurnAboutUp(float angle)
{
    if (angle == 0.0f)
        return Mathematics::Quaternion::Identity();
    return Mathematics::Quaternion(std::cos(0.5f * angle), 0.0f, std::sin(0.5f * angle), 0.0f);
}

} // namespace Animation
} // namespace GameEngine
