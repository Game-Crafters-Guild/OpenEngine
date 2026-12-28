#pragma once

#include "Animation/HumanBone.h"
#include "Animation/Swing/SwingSettings.h"
#include "ECS/RequiredComponents.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <cstring>
#include <string_view>

namespace GameEngine::Components
{

/// A run of joints of the animated model above this entity that swings: a braid, a sash end, a tail. One chain per
/// entity; thirteen braids are thirteen children of the character. The animated model is the nearest parent with a
/// skeleton. The animation holds the place of the first joint, and every joint of the run turns. A chain whose first
/// joint lies below a joint of another chain hangs from that joint as drawn: beads on a braid swing with the braid.
struct SwingChain
{
    static constexpr uint32 kBoneNameCapacity = 64;

    /// The humanoid slot of the first joint, mapped through the humanoid rig of the character. None: RootBoneName
    /// selects the joint. A slot that the rig does not map falls back to RootBoneName.
    Animation::HumanBone RootHumanBone = Animation::HumanBone::None;
    /// The key of the first joint in the skeleton of the character, as BoneSocket::BoneName.
    char RootBoneName[kBoneNameCapacity] = {};
    /// The key of the last joint, a joint below the first. Empty: the run goes down from the first joint while a
    /// joint has exactly one child.
    char LastBoneName[kBoneNameCapacity] = {};
    /// What the chain hangs as; it gives each value below that is not set.
    Animation::SwingKind Kind = Animation::SwingKind::Braid;
    /// Share of the swing that is drawn, 0 to 1: each joint takes that share of its swung turn. 0 keeps the animated
    /// pose and costs no step; 1 draws the full swing.
    float Weight = 1.0f;
    /// Seconds that a swing takes to come back to the animated pose. Below 0: the value of the kind. A period shorter
    /// than one fixed step of the solver swings as one fixed step.
    float SwingPeriodSeconds = -1.0f;
    /// Seconds in which half of the free speed of a swing is lost. Below 0: the value of the kind.
    float SettlingHalfLifeSeconds = -1.0f;
    /// Largest angle between a swung joint and its animated direction, 0 to 180 degrees. Below 0: the value of the
    /// kind. A long chain with a wide cone does not come to rest: 40 joints at 80 degrees or more, and 20 joints at
    /// 120 degrees, still move after 25 seconds.
    float LargestSwingDegrees = -1.0f;
    /// Share of the gravity that the animated pose does not hold, 0 to 1. Below 0: the value of the kind.
    float GravityShare = -1.0f;
    /// Distance that each particle keeps from the body shapes, millimeters. Below 0: the value of the kind.
    float ThicknessMillimeters = -1.0f;
    /// Chains of one side group link, particle to particle, to the chain at the next position. 0: no side links. Only
    /// the kinds with a side stiffness pull, Panel and Hood; a side group of a Braid, Strip or Tail links nothing.
    uint32 SideGroup = 0;
    /// The place of the chain in its side group.
    uint32 SidePosition = 0;

    /// Stores `value`, cut between two characters when it is longer than the buffer holds.
    void SetRootBoneName(std::string_view value) { StoreBoneKey(RootBoneName, value); }
    void SetLastBoneName(std::string_view value) { StoreBoneKey(LastBoneName, value); }
    std::string_view RootBoneNameView() const { return FixedStringView(RootBoneName); }
    std::string_view LastBoneNameView() const { return FixedStringView(LastBoneName); }

private:
    static void StoreBoneKey(char (&buffer)[kBoneNameCapacity], std::string_view value)
    {
        std::memset(buffer, 0, sizeof(buffer));
        const std::string_view kept = Utf8Prefix(value, sizeof(buffer) - 1);
        if (!kept.empty())
            std::memcpy(buffer, kept.data(), kept.size());
    }
};

/// What the resolve pass found for a SwingChain or a SwingShape.
enum class SwingBindState : uint8
{
    Pending,      ///< Not resolved yet, or the humanoid rig of the character is still loading.
    Bound,        ///< The chain or the shape is on joints of the character.
    NoCharacter,  ///< No parent has a skeleton.
    NoBone,       ///< The character has no joint that the chain or the shape names.
    NotBelowRoot, ///< The last joint of the chain is not below its first joint.
    SharedPlace,  ///< Another chain of the character has the same side group and position.
    NoPose,       ///< The model of the character is still loading or failed to load.
    SharedJoint,  ///< The run of another chain of the character has a joint of this run. One joint has one chain.
    NoSkin        ///< The model of the character draws no skinned mesh, so it has no palette that a swing writes.
};

// The state of the SwingChain on this entity.
// @ge-no-add  every SwingChain holds one; BoneSocketResolveSystem writes it when the chain's state changes
// [DoNotSerialize] — the resolve pass derives it each session.
// @ge-readonly BoneSocketResolveSystem
struct SwingChainStatus
{
    SwingBindState State = SwingBindState::Pending;
};

} // namespace GameEngine::Components

// A SwingChain holds its status from creation, so the resolve pass writes the state in place.
template <>
struct GameEngine::ECS::Detail::RequiredComponents<GameEngine::Components::SwingChain>
{
    using type = TypeList<GameEngine::Components::SwingChainStatus>;
};
