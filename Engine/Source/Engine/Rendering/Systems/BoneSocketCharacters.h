#pragma once

#include "Animation/HumanBone.h"
#include "Assets/AssetManager.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/HierarchyQueries.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Types/Types.h"

#include <string>
#include <string_view>
#include <vector>

// What the socket half and the swing half of BoneSocketResolveSystem share: the character of an entity, its posed
// skeleton and its bones, and the names that the messages give.
namespace GameEngine { namespace Engine::Renderer::BoneSocketCharacters {

using Components::BoneSocketState;
using Components::SkeletonRef;

constexpr uint32 kNoBone = UINT32_MAX;

// The character of a socket: the entity whose SkeletonRef names the runtime, and the character's root, which the
// messages name (the entity where the walk stopped).
struct CharacterOf
{
    ECS::EntityHandle Holder;
    ECS::EntityHandle Root;
};

// The entity in whose space the bone frames of `holder`'s runtime are: the first entity of the instance root's pose
// subtree that draws a skinned mesh on that runtime. A model with no skinned mesh on it takes the instance root.
ECS::EntityHandle SpaceOfCharacter(ECS::World& world,
                                   ECS::EntityHandle holder,
                                   Components::ParentRelationIndex& index,
                                   std::vector<ECS::EntityHandle>& subtree);

std::string NameOf(const ECS::World& world, ECS::EntityHandle entity);

// The model whose humanoid rig maps the slots of a character: the SkeletonRef's source model, else the runtime's. A
// character with no runtime (a still model that draws no skinned mesh) has only its source model.
GUID SlotModelGuid(const SkeletonRef& skeletonRef, const SkeletonRuntimeState* runtime);

// The bone that a socket, a swing chain or a swing shape names: its humanoid slot first, then its bone key. The slot
// wins when both resolve.
uint32 ResolveNamedBone(Animation::HumanBone slot, std::string_view boneKey, const SkeletonRef& skeletonRef,
                        const SkeletonRuntimeState* runtime, const SkeletonData& skeleton, BoneSocketState& missing);

// The character of an entity and its posed skeleton, as a socket, a swing chain and a swing shape find them. Skeleton
// is set only when the state is Attached; else the state is NoCharacter or NoPose.
struct PosedSkeleton
{
    CharacterOf Character;
    const SkeletonRef* Ref = nullptr;
    const SkeletonData* Skeleton = nullptr;
    const SkeletonRuntimeState* Runtime = nullptr;
    BoneSocketState State = BoneSocketState::NoCharacter;
    bool WaitsForModel = false;
};

PosedSkeleton FindPosedSkeleton(ECS::World& world,
                                ECS::EntityHandle entity,
                                Components::ParentRelationIndex& index,
                                std::vector<ECS::EntityHandle>& subtree);

// "the model 'knight.glb'": the file of `model` as its asset or the project's record names it, else "the model".
std::string NamedModel(AssetManager* assets, const GUID& model);

} } // namespace GameEngine::Engine::Renderer::BoneSocketCharacters
