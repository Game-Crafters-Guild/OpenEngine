#include "ECSModules/Rendering/Systems/BoneSocketOperations.h"

#include "Animation/PoseToSkinMatrices.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "Components/TransformHistoryCut.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Types/StringUtils.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <vector>

namespace GameEngine { namespace Engine::Renderer {

namespace
{

using Components::BoneSocket;
using Components::BoneSocketState;
using Components::BoneSocketStatus;
using Components::Parent;
using Components::SetParentResult;
using Components::Transform;
using Components::WorldTransform;

HeldItemChange FromSetParent(SetParentResult result)
{
    switch (result)
    {
    case SetParentResult::Set:
        return HeldItemChange::Applied;
    case SetParentResult::EntityNotAlive:
        return HeldItemChange::ItemNotAlive;
    case SetParentResult::ParentNotAlive:
        return HeldItemChange::TargetNotAlive;
    case SetParentResult::Cycle:
        return HeldItemChange::Cycle;
    case SetParentResult::TooDeep:
        return HeldItemChange::TooDeep;
    }
    return HeldItemChange::Cycle;
}

// Writes the world pose of `entity` under the world pose `parentWorld`, as the transform hierarchy composes it.
void WriteComposedWorld(ECS::World& world, ECS::EntityHandle entity, const WorldTransform& parentWorld)
{
    const Transform* local = world.GetComponent<Transform>(entity);
    WorldTransform* pose = local ? world.GetComponentForWrite<WorldTransform>(entity) : nullptr;
    if (!pose)
        return;
    Components::ComposeWorldPose(parentWorld, *local, *pose);
    Components::BumpWorldTransform(world, entity, *pose);
}

// Composes the world pose of `root` under `parentWorld` and of every entity under it, parents first. No pass of the
// transform hierarchy composes them again in a frame where the hold comes after it.
void ComposeSubtreeUnder(ECS::World& world, ECS::EntityHandle root, const WorldTransform& parentWorld)
{
    WriteComposedWorld(world, root, parentWorld);
    std::vector<ECS::EntityHandle> tree;
    Components::DescendantsOf(world, root, tree);
    for (const ECS::EntityHandle entity : tree)
    {
        const Parent* parent = world.GetComponent<Parent>(entity);
        const WorldTransform* parentPose = parent ? world.GetComponent<WorldTransform>(parent->Entity) : nullptr;
        if (!parentPose)
            continue;
        const WorldTransform composedParent = *parentPose;
        WriteComposedWorld(world, entity, composedParent);
    }
}

// The world pose of `entity`'s parent as the last hierarchy pass left it; the identity for a root.
WorldTransform ParentWorldOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const Parent* parent = world.GetComponent<Parent>(entity);
    const WorldTransform* parentPose = parent ? world.GetComponent<WorldTransform>(parent->Entity) : nullptr;
    return parentPose ? *parentPose : WorldTransform{};
}

// The runtime whose watched frames pose `character`, and its skeleton: the runtime of the character's SkeletonRef. For
// the root of a model with several meshes (an Animator and no SkeletonRef), the watched runtime whose frame space is
// under the root and names that runtime in its own SkeletonRef: the store is shared by every world, a handle is not.
const SkeletonRuntimeState* FindWatchedRuntime(ECS::World& world, ECS::EntityHandle character, uint32& skeletonId)
{
    const auto& store = SkeletonStore::Instance();
    if (const auto* skeletonRef = world.GetComponent<Components::SkeletonRef>(character))
    {
        skeletonId = skeletonRef->skeletonId;
        return store.GetRuntime(skeletonRef->runtimeId);
    }
    if (!world.GetComponent<Components::Animator>(character))
        return nullptr;
    const auto slots = static_cast<uint32>(store.GetRuntimeHighWaterMark());
    for (uint32 runtimeId = 1; runtimeId <= slots; ++runtimeId)
    {
        const SkeletonRuntimeState* runtime =
            store.GetRuntimeSkeletonId(runtimeId) != 0 ? store.GetRuntime(runtimeId) : nullptr;
        if (!runtime || runtime->WatchedBones.empty() || !world.IsValid(runtime->WatchedSpace))
            continue;
        const auto* spaceRef = world.GetComponent<Components::SkeletonRef>(runtime->WatchedSpace);
        if (!spaceRef || spaceRef->runtimeId != runtimeId)
            continue;
        if (runtime->WatchedSpace == character || Components::IsDescendantOf(world, runtime->WatchedSpace, character))
        {
            skeletonId = runtime->WatchedSkeletonId;
            return runtime;
        }
    }
    return nullptr;
}

} // namespace

HeldItemChange HoldInBoneSocket(ECS::World& world,
                                ECS::EntityHandle item,
                                ECS::EntityHandle socket,
                                const Components::Transform& grip,
                                Components::BoneSocketState& socketState)
{
    socketState = BoneSocketState::Pending;
    if (!world.IsValid(item))
        return HeldItemChange::ItemNotAlive;
    if (!world.IsValid(socket))
        return HeldItemChange::TargetNotAlive;
    if (!world.GetComponent<BoneSocket>(socket))
        return HeldItemChange::NotASocket;
    if (world.GetComponent<BoneSocket>(item))
        return HeldItemChange::ItemIsASocket;
    const HeldItemChange parented = FromSetParent(Components::SetParent(world, item, socket, false));
    if (parented != HeldItemChange::Applied)
        return parented;
    world.AddComponentImmediate(item, grip);
    // A socket that no hierarchy pass composed yet has no pose to give: the next pass composes the item under it.
    const WorldTransform* socketPose = world.GetComponent<WorldTransform>(socket);
    if (socketPose && socketPose->Version != 0u)
    {
        const WorldTransform composedSocket = *socketPose;
        ComposeSubtreeUnder(world, item, composedSocket);
    }
    Components::CutTransformHistory(world, item);
    if (const auto* status = world.GetComponent<BoneSocketStatus>(socket))
        socketState = status->State;
    return HeldItemChange::Applied;
}

HeldItemChange ReleaseHeldItem(ECS::World& world, ECS::EntityHandle item, ECS::EntityHandle newParent)
{
    if (world.IsValid(item) && world.GetComponent<BoneSocket>(item))
        return HeldItemChange::ItemIsASocket;
    // The pose to keep is the one of the item's current Transform, so an edit earlier in this frame is kept.
    const Transform* local = world.IsValid(item) ? world.GetComponent<Transform>(item) : nullptr;
    WorldTransform placed{};
    const bool hasLocal = local != nullptr;
    if (hasLocal)
        Components::ComposeWorldPose(ParentWorldOf(world, item), *local, placed);
    const HeldItemChange parented = FromSetParent(Components::SetParent(world, item, newParent, !hasLocal));
    if (parented != HeldItemChange::Applied)
        return parented;
    if (hasLocal)
    {
        const WorldTransform* parentPose = newParent.IsValid() ? world.GetComponent<WorldTransform>(newParent) : nullptr;
        if (!newParent.IsValid() || parentPose)
            world.AddComponentImmediate(item, Components::LocalTransformUnder(placed, parentPose));
        if (WorldTransform* pose = world.GetComponentForWrite<WorldTransform>(item))
        {
            pose->Position = placed.Position;
            pose->Basis = placed.Basis;
            Components::BumpWorldTransform(world, item, *pose);
        }
    }
    Components::CutTransformHistory(world, item);
    return HeldItemChange::Applied;
}

WatchedBoneQuery WatchedBoneWorldPose(ECS::World& world,
                                      ECS::EntityHandle character,
                                      std::string_view boneKey,
                                      BoneWorldPose& pose,
                                      std::vector<std::string>& closestKeys)
{
    closestKeys.clear();
    if (!world.IsValid(character) || (!world.GetComponent<Components::SkeletonRef>(character) &&
                                      !world.GetComponent<Components::Animator>(character)))
        return WatchedBoneQuery::NoCharacter;
    uint32 skeletonId = 0;
    const SkeletonRuntimeState* runtime = FindWatchedRuntime(world, character, skeletonId);
    if (!runtime && !world.GetComponent<Components::SkeletonRef>(character))
        return WatchedBoneQuery::NotWatched;
    const auto& store = SkeletonStore::Instance();
    const SkeletonData* skeleton = store.Get(skeletonId);
    if (!skeleton || skeleton->BoneCount == 0 || !runtime)
        return WatchedBoneQuery::NoPose;
    const uint32 bone = skeleton->FindBoneByKey(boneKey);
    if (bone >= skeleton->BoneCount)
    {
        closestKeys = skeleton->FindClosestBoneKeys(boneKey);
        return WatchedBoneQuery::NoBone;
    }
    const auto watched = std::find_if(runtime->WatchedBones.begin(), runtime->WatchedBones.end(),
                                      [bone](const WatchedBone& entry) { return entry.Bone == bone; });
    const size_t watchedIndex = static_cast<size_t>(watched - runtime->WatchedBones.begin());
    const ECS::EntityHandle space = runtime->WatchedSpace;
    if (runtime->WatchedSkeletonId != skeletonId || watched == runtime->WatchedBones.end() ||
        watchedIndex >= runtime->WatchedBoneInMesh.size() || !world.IsValid(space))
        return WatchedBoneQuery::NotWatched;

    const Mathematics::Matrix4x4 frame = Animation::SocketFrame(runtime->WatchedBoneInMesh[watchedIndex], false);
    WorldTransform boneWorld{};
    Components::ComposeWorldPose(Components::ComputeWorldPose(world, space), Transform::FromMatrix4x4(frame), boneWorld);
    pose.Position = boneWorld.Position;
    pose.Rotation = Components::ComputeChainRotation(world, space) *
                    Mathematics::Quaternion(glm::quat_cast(glm::mat3(frame.GetGLM())));
    return WatchedBoneQuery::Found;
}

std::string DescribeClosestBoneKeys(const std::vector<std::string>& closestKeys, ClosestBoneKeysReader reader)
{
    const bool inspector = reader == ClosestBoneKeysReader::Inspector;
    if (closestKeys.empty())
        return {};
    if (closestKeys.size() == 1)
        return std::string(inspector ? " The closest bone is '" : " The closest key is '") + closestKeys.front() + "'.";
    std::vector<std::string> quoted;
    quoted.reserve(closestKeys.size());
    for (const std::string& closestKey : closestKeys)
        quoted.push_back("'" + closestKey + "'");
    return std::string(inspector ? " The closest bones are " : " The closest keys are ") +
           Join(quoted, ", ", " and ") + ".";
}

} } // namespace GameEngine::Engine::Renderer
