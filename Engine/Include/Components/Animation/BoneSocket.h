#pragma once

#include "Animation/HumanBone.h"
#include "ECS/RequiredComponents.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <cstring>
#include <string_view>

namespace GameEngine::Components
{

/// A point on a bone of the animated model above this entity. BoneSocketSystem writes the local
/// Transform of this entity from the drawn pose of the bone each frame. A held item is this entity or
/// one of its children. The animated model is the nearest parent with a skeleton.
struct BoneSocket
{
    static constexpr uint32 kBoneNameCapacity = 64;

    /// The humanoid slot of the bone, mapped through the humanoid rig of the character. None: BoneName
    /// selects the bone. A slot that the rig does not map falls back to BoneName.
    Animation::HumanBone HumanBone = Animation::HumanBone::None;
    /// The key of the bone in the skeleton of the character: the bone's name when no other bone has it,
    /// else the key that the import gives ("Blade#2", "Node#7").
    char BoneName[kBoneNameCapacity] = {};
    /// The offset from the bone, in the units of the character's space (meters at scale 1).
    Mathematics::Vector3 PositionOffset{0.0f, 0.0f, 0.0f};
    /// The rotation from the bone frame to the socket frame.
    Mathematics::Quaternion RotationOffset{};
    /// Off: the socket keeps the bone's rotation and drops its scale. On: the socket takes the full bone frame.
    bool InheritBoneScale = false;
    /// True on a node carrier that the model factory made for a node of the model's own skeleton. On a skinned model
    /// such a socket follows its bone only while it carries a child, a mesh, a camera or a light.
    bool MadeByModelFactory = false; // @ge-readonly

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

/// What the resolve pass found for a BoneSocket.
enum class BoneSocketState : uint8
{
    Pending,     ///< Not resolved yet, or the humanoid rig of the character is still loading.
    Attached,    ///< The socket follows a bone of the model; on a still model it sits at its node's rest frame.
    NoCharacter, ///< No parent of the socket has a skeleton.
    NoBone,      ///< The character has no bone that the socket names.
    NoPose       ///< The model of the character is still loading, or it failed to load.
};

// The state of the BoneSocket on this entity.
// @ge-no-add  every BoneSocket holds one; BoneSocketResolveSystem writes it when the socket's state changes
// [DoNotSerialize] — the resolve pass derives it each session.
// @ge-readonly BoneSocketResolveSystem
struct BoneSocketStatus
{
    BoneSocketState State = BoneSocketState::Pending;
};

} // namespace GameEngine::Components

// A BoneSocket holds its status from creation, so the resolve pass writes the state in place and never adds
// the status with an archetype move inside the animation wave.
template <>
struct GameEngine::ECS::Detail::RequiredComponents<GameEngine::Components::BoneSocket>
{
    using type = TypeList<GameEngine::Components::BoneSocketStatus>;
};
