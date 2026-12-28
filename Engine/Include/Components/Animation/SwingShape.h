#pragma once

#include "Animation/HumanBone.h"
#include "Animation/Swing/SwingSettings.h"
#include "Components/Animation/SwingChain.h"
#include "ECS/RequiredComponents.h"
#include "Mathematics/Vector3.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <cstring>
#include <string_view>

namespace GameEngine::Components
{

/// A part of the body of the animated model above this entity that pushes the particles of its swing chains out: a
/// capsule, a sphere or a plane. One shape per entity, found as a SwingChain is.
struct SwingShape
{
    static constexpr uint32 kBoneNameCapacity = 64;

    /// The humanoid slot of the joint that carries the shape. None: BoneName selects the joint.
    Animation::HumanBone HumanBone = Animation::HumanBone::None;
    /// The key of the joint that carries the shape. Empty with no slot: the shape is in the space of the character.
    char BoneName[kBoneNameCapacity] = {};
    Animation::BodyShapeKind Kind = Animation::BodyShapeKind::Capsule;
    /// Capsule: the first end. Sphere: the center. Plane: a point on the plane. In the space of the joint, or of the
    /// character with no joint, meters.
    Mathematics::Vector3 Start{0.0f, 0.0f, 0.0f};
    /// Capsule: the second end.
    Mathematics::Vector3 End{0.0f, 0.0f, 0.0f};
    /// Plane: the direction of the side that particles stay on; its length does not count.
    Mathematics::Vector3 Normal{0.0f, 1.0f, 0.0f};
    /// Capsule and sphere, meters.
    float RadiusMeters = 0.05f;

    /// Stores `value`, cut between two characters when it is longer than the buffer holds.
    void SetBoneName(std::string_view value)
    {
        std::memset(BoneName, 0, sizeof(BoneName));
        const std::string_view kept = Utf8Prefix(value, sizeof(BoneName) - 1);
        if (!kept.empty())
            std::memcpy(BoneName, kept.data(), kept.size());
    }

    std::string_view BoneNameView() const { return FixedStringView(BoneName); }
};

// The state of the SwingShape on this entity.
// @ge-no-add  every SwingShape holds one; BoneSocketResolveSystem writes it when the shape's state changes
// [DoNotSerialize] — the resolve pass derives it each session.
// @ge-readonly BoneSocketResolveSystem
struct SwingShapeStatus
{
    SwingBindState State = SwingBindState::Pending;
};

} // namespace GameEngine::Components

// A SwingShape holds its status from creation, so the resolve pass writes the state in place.
template <>
struct GameEngine::ECS::Detail::RequiredComponents<GameEngine::Components::SwingShape>
{
    using type = TypeList<GameEngine::Components::SwingShapeStatus>;
};
