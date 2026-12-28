#include "Animation/RootMotionExtractor.h"

#include "Animation/AnimationPose.h"
#include "Animation/Skeleton/SkeletonData.h"

namespace GameEngine
{
namespace Animation
{

RootMotionDelta RootMotionExtractor::Extract(AnimationPose& pose, const SkeletonData* skeleton,
                                             const ParentRest* restAboveRoot)
{
    RootMotionDelta delta;

    if (pose.BoneCount == 0)
        return delta;

    Mathematics::Vector3 restPlace;
    Mathematics::Quaternion restTurn = Mathematics::Quaternion::Identity();
    if (skeleton && skeleton->RestTranslation.size() >= 3u)
        restPlace = Mathematics::Vector3(skeleton->RestTranslation[0], skeleton->RestTranslation[1],
                                         skeleton->RestTranslation[2]);
    if (skeleton && skeleton->RestRotation.size() >= 4u)
        restTurn = Mathematics::Quaternion(skeleton->RestRotation[3], skeleton->RestRotation[0],
                                           skeleton->RestRotation[1], skeleton->RestRotation[2]);

    if (m_HasPrevious)
    {
        delta.Translation = pose.RootTravel;
        delta.Rotation = TurnAboutUp(pose.RootTurn);
    }
    m_HasPrevious = true;

    // The root stays at its rest place, and its turn about the model's up goes to the entity, so the skeleton stands in
    // place and faces the entity's way. Its pitch, roll and scale are not motion: they stay in the pose.
    pose.Positions[0] = restPlace;
    const ParentRest* above = restAboveRoot;
    const Mathematics::Quaternion turnInModel = above ? above->Turn * pose.Rotations[0] : pose.Rotations[0];
    const float facing = TurnAboutUpOverRest(turnInModel, above ? above->Turn * restTurn : restTurn);
    if (facing != 0.0f)
    {
        const Mathematics::Quaternion faced = TurnAboutUp(-facing) * turnInModel;
        pose.Rotations[0] = (above ? above->Turn.Conjugated() * faced : faced).Normalized();
    }

    return delta;
}

void RootMotionExtractor::Reset()
{
    m_HasPrevious = false;
}

} // namespace Animation
} // namespace GameEngine
