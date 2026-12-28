#pragma once

#include "Animation/RootMotion.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"

namespace GameEngine
{
namespace Animation
{

struct AnimationPose;
struct SkeletonData;

// Extracts the motion of the root (bone 0) from an AnimationPose. The delta is the pose's RootTravel and RootTurn: the
// travel in the root's facing at the start of the evaluation, and the turn about the model's up. The root stands at its
// rest place, and keeps its pose turn without the part about up, so it faces the entity's way with its pitch, roll and
// scale. Up is +Y of the model space: the rest of the bones above the root takes its turn there.
class RootMotionExtractor
{
public:
    // Call after pose evaluation. Returns the delta to apply to the entity: the travel first, then the turn on its
    // right side. A null `skeleton`, or one without rest transforms, puts the root at the origin with no rest turn.
    // `restAboveRoot` is RestAboveBone(*skeleton, 0), the value that the clip players measured with
    // (EvaluationContext::RootParentRest); null when bone 0's parent space is the model space.
    RootMotionDelta Extract(AnimationPose& pose, const SkeletonData* skeleton, const ParentRest* restAboveRoot);

    // Reset when animation changes (no delta produced on first frame after reset).
    void Reset();

    bool HasPrevious() const { return m_HasPrevious; }

private:
    bool m_HasPrevious = false;
};

} // namespace Animation
} // namespace GameEngine
