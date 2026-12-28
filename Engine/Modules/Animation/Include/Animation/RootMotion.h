#pragma once

#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"

#include <cstdint>
#include <optional>

namespace GameEngine
{
namespace Animation
{

struct SkeletonData;

// Delta transform extracted from the root bone each frame.
// Applied to the entity's world transform for physically-grounded locomotion.
struct RootMotionDelta
{
    // The travel of the root, in the facing that the entity has before it takes `Rotation`, in the model's units: the
    // entity's scale scales it on each axis, as it scales the drawn mesh.
    Mathematics::Vector3 Translation;
    // The turn of the root about the model's up (+Y), for the entity's right side. Identity by default.
    Mathematics::Quaternion Rotation;

    static RootMotionDelta Blend(const RootMotionDelta& a, const RootMotionDelta& b, float weight);
};

// The rest of the bones above a root bone: the map from the space of the root's parent to the model space. Root motion is
// measured in the model space, whose up is the entity's +Y, so a root under a turned or scaled parent still turns about
// the character's up.
struct ParentRest
{
    // The rest turns of the bones above the root, the topmost on the left.
    Mathematics::Quaternion Turn;
    // The rest turns and scales of the same bones.
    Mathematics::Matrix3x3 Linear;
};

// The rest of the bones above `bone`, made once for a skeleton; empty when `bone` has no parent or every bone above it
// rests at the identity, as the root's parent space is then the model space.
std::optional<ParentRest> RestAboveBone(const SkeletonData& skeleton, uint32_t bone);

// The smallest facing of a root over its rest, in radians, that root motion takes as a turn.
inline constexpr float kNoTurn = 1.0e-5f;

// The turn of `rotation` about the model's up (+Y) over the rest turn `rest`, in radians: the angle of the twist of
// rotation * rest^-1 about up. A turn under kNoTurn gives exactly 0, so keys equal to their rest within float noise do
// not turn the character.
float TurnAboutUpOverRest(const Mathematics::Quaternion& rotation, const Mathematics::Quaternion& rest);

// The turn of `angle` radians about the model's up (+Y). An angle of 0 gives exactly the identity.
Mathematics::Quaternion TurnAboutUp(float angle);

} // namespace Animation
} // namespace GameEngine
