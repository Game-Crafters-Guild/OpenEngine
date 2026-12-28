#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"

#include <cstdint>
#include <limits>
#include <vector>

namespace GameEngine
{
namespace Animation
{

/// What a chain of joints hangs as. Each kind gives the defaults of SwingSettingsForKind.
enum class SwingKind : uint8_t
{
    Panel, ///< Coat panels.
    Hood,  ///< Hoods and mantles.
    Strip, ///< Sash ends and ribbons.
    Braid, ///< Braids and ponytails.
    Tail,  ///< Tails.
};

/// The values of one chain, in the units that an author sets. The solver puts each value in its range.
struct SwingSettings
{
    /// Seconds that a swing takes to come back to the animated pose. A period shorter than one fixed step of the
    /// solver swings as one fixed step.
    float SwingPeriodSeconds = 0.6f;
    /// Seconds in which half of the free speed of a swing is lost.
    float SettlingHalfLifeSeconds = 0.12f;
    /// Largest angle between a swung joint and its animated direction, degrees.
    float LargestSwingDegrees = 70.0f;
    /// Share of the gravity that the animated pose does not hold: 0 none, 1 all.
    float GravityShare = 1.0f;
    /// Pull of a side link back to its stretch limit: 0 none, 1 all.
    float SideStiffness = 0.0f;
    /// Share of its rest length that a side link stretches before it pulls.
    float SideSlack = 0.0f;
    /// Distance that each particle keeps from the body shapes, millimeters.
    float ThicknessMillimeters = 15.0f;
    /// Share of each joint's swung turn that is drawn: 0 the animated pose, 1 the full swing. The simulation does
    /// not read it.
    float Weight = 1.0f;

    bool operator==(const SwingSettings&) const = default;
};

/// The default values of a kind.
SwingSettings SwingSettingsForKind(SwingKind kind);

/// The joint index that means "no joint".
inline constexpr uint32_t kNoSwingJoint = std::numeric_limits<uint32_t>::max();

/// A run of joints that swings. The animation holds the position of Joints[0]; every joint of the run turns.
/// Each joint aims at one particle: the next joint of the run, or for the last joint a tip particle.
struct SwingJointRun
{
    /// Indices into the frames, from the root to the last joint. Each joint is a child of the joint before it.
    std::vector<uint32_t> Joints;
    /// The tip particle in the space of the last joint, in the units of the space. It must not be zero.
    Mathematics::Vector3 TipOffset;
    SwingSettings Settings;
};

/// A link between the particles of two chains at equal depth. It uses the side values of chain First.
struct SwingSideLink
{
    uint32_t First = 0;
    uint32_t Second = 0;
};

enum class BodyShapeKind : uint8_t
{
    Capsule,
    Sphere,
    Plane,
};

/// A part of the body that pushes particles out. Its points are in the space of Joint, or in the space of the
/// character when Joint is kNoSwingJoint.
struct BodyShape
{
    BodyShapeKind Kind = BodyShapeKind::Capsule;
    uint32_t Joint = kNoSwingJoint;
    /// Capsule: the first end. Sphere: the center. Plane: a point on the plane.
    Mathematics::Vector3 Start;
    /// Capsule: the second end.
    Mathematics::Vector3 End;
    /// Plane: the side that particles stay on.
    Mathematics::Vector3 Normal = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    /// Capsule and sphere, meters.
    float RadiusMeters = 0.0f;
};

/// The input of one call of SwingChainSolver::Step. Vectors are in the space of the character now.
struct SwingStepInput
{
    /// The frame of the character at the last call: the identity when the character did not move.
    Mathematics::Matrix4x4 LastCharacterFrame = Mathematics::Matrix4x4::Identity();
    /// Units of the character's space per second squared. The animated pose holds a gravity of this size along PoseDown.
    Mathematics::Vector3 Gravity = Mathematics::Vector3(0.0f, -9.81f, 0.0f);
    /// The unit direction in the character's space that is down when the model stands as its file places it.
    Mathematics::Vector3 PoseDown = Mathematics::Vector3(0.0f, -1.0f, 0.0f);
    /// Speed of the air at the character, units of the character's space per second, as Gravity. One value acts on
    /// every chain of the character.
    Mathematics::Vector3 Wind;
    /// Gameplay seconds since the last call. At 0 the drawn pose holds.
    float Seconds = 0.0f;
};

} // namespace Animation
} // namespace GameEngine
