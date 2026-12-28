#pragma once

#include "Animation/HumanBone.h"
#include "ECS/Entity.h"

#include <string>
#include <vector>

namespace GameEngine::Components
{
struct BoneSocket;
}

namespace GameEngine::Editor
{

/// What the Bone field of a socket offers: the humanoid slots that the character's rig maps, each with its bone, then
/// every bone of the character's skeleton.
struct BoneSocketBoneChoices
{
    /// One entry of the Bone field. A humanoid slot has a Slot other than None and the key of the bone that the rig
    /// maps it to; a bone has Slot None and its key, which a socket stores in BoneName.
    struct Choice
    {
        Animation::HumanBone Slot = Animation::HumanBone::None;
        std::string BoneName;
        /// For a bone: true when its key is not its name in the file (two bones share the name, or it has none).
        bool KeyIsDerived = false;
        /// For a bone whose key is derived: its name in the file, empty for a bone with no name.
        std::string FileName;
        /// For a bone: true when the skin binds it, so it moves vertices; false for a helper bone of the rig (an IK
        /// target, a root helper) that is not one of the skin's joints. True for every bone of a skeleton with no
        /// joint table, where each bone skins.
        bool Deforms = true;
    };

    /// The slots that the rig maps, in slot order. Empty while the rig loads and for a character with no humanoid rig.
    std::vector<Choice> Slots;
    /// The bones of the skeleton by key, one row per bone, in skeleton order (BoneSocketBoneSearchProvider lists the
    /// bones that deform first).
    std::vector<Choice> Bones;

    /// The choices for the socket on `socket`: empty when no parent of the socket has a skeleton.
    static BoneSocketBoneChoices Read(ECS::World& world, ECS::EntityHandle socket);

    /// Applies `choice` to `socket`: a slot sets HumanBone and clears BoneName, a bone sets BoneName and HumanBone None.
    static void Apply(const Choice& choice, Components::BoneSocket& socket);
};

} // namespace GameEngine::Editor
