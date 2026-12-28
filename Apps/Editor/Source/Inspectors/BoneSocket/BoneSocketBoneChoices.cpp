#include "Inspectors/BoneSocket/BoneSocketBoneChoices.h"

#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"

#include <algorithm>

namespace GameEngine::Editor
{

using Engine::Renderer::BoneSocketResolveSystem;

BoneSocketBoneChoices BoneSocketBoneChoices::Read(ECS::World& world, ECS::EntityHandle socket)
{
    BoneSocketBoneChoices choices;
    const BoneSocketResolveSystem::Character character = BoneSocketResolveSystem::FindCharacter(world, socket);
    const auto* skeletonRef = world.GetComponent<Components::SkeletonRef>(character.Skinned);
    const Engine::Renderer::SkeletonData* skeleton =
        skeletonRef ? Engine::Renderer::SkeletonStore::Instance().Get(skeletonRef->skeletonId) : nullptr;
    if (!skeleton)
        return choices;
    for (const BoneSocketResolveSystem::SlotBone& slot : BoneSocketResolveSystem::MappedSlots(world, character.Skinned))
    {
        if (slot.Bone < skeleton->BoneKeys.size())
            choices.Slots.push_back({slot.Slot, skeleton->BoneKeys[slot.Bone]});
    }
    // A socket selects its bone by key (FindBoneByKey), and every bone has a key of its own: each bone is one row,
    // also two bones of one name and a bone with no name.
    // A skeleton with a joint table skins only its joints; without one, every bone skins (SkeletonData::JointClosure).
    const bool hasJointTable =
        skeleton->SkinJointCount > 0 && skeleton->JointNodes.size() == skeleton->SkinJointCount;
    choices.Bones.reserve(skeleton->BoneKeys.size());
    for (size_t boneIndex = 0; boneIndex < skeleton->BoneKeys.size(); ++boneIndex)
    {
        Choice bone{Animation::HumanBone::None, skeleton->BoneKeys[boneIndex]};
        const std::string_view fileName =
            boneIndex < skeleton->BoneNames.size() ? std::string_view(skeleton->BoneNames[boneIndex]) : std::string_view();
        bone.KeyIsDerived = fileName != bone.BoneName;
        if (bone.KeyIsDerived)
            bone.FileName = fileName;
        bone.Deforms = !hasJointTable || std::find(skeleton->JointNodes.begin(), skeleton->JointNodes.end(),
                                                   static_cast<uint32>(boneIndex)) != skeleton->JointNodes.end();
        choices.Bones.push_back(std::move(bone));
    }
    return choices;
}

void BoneSocketBoneChoices::Apply(const Choice& choice, Components::BoneSocket& socket)
{
    socket.HumanBone = choice.Slot;
    socket.SetBoneName(choice.Slot == Animation::HumanBone::None ? std::string_view(choice.BoneName) : std::string_view());
}

} // namespace GameEngine::Editor
