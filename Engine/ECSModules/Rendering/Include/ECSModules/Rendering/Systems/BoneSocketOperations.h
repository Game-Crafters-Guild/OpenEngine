#pragma once

#include "ECS/Entity.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Components
{
struct Transform;
enum class BoneSocketState : uint8;
}

namespace GameEngine { namespace Engine::Renderer {

/// What HoldInBoneSocket or ReleaseHeldItem did. Every result after Applied leaves the world as it was.
enum class HeldItemChange : uint8
{
    Applied,        ///< Done in the call.
    ItemNotAlive,   ///< The item is not alive.
    TargetNotAlive, ///< The socket or the new parent is not alive.
    NotASocket,     ///< The socket entity has no BoneSocket.
    ItemIsASocket,  ///< The item has a BoneSocket: a socket moves with Components::SetParent.
    Cycle,          ///< The socket or the new parent is the item or under it.
    TooDeep,        ///< The chain above the socket or the new parent does not reach a root within the depth limit.
};

/// Puts `item` under the live socket `socket` at `grip`, cuts its history and sets `socketState`; the item is at the
/// socket when the call returns only when the socket is Attached and a hierarchy pass has composed it; otherwise it
/// takes its place from the next resolve pass. Main thread, outside a parallel system wave.
HeldItemChange HoldInBoneSocket(ECS::World& world,
                                ECS::EntityHandle item,
                                ECS::EntityHandle socket,
                                const Components::Transform& grip,
                                Components::BoneSocketState& socketState);

/// Moves `item` under `newParent` ({} = the scene root) with the world pose of its current Transform, and cuts the
/// history of its subtree. Main thread, outside a parallel system wave.
HeldItemChange ReleaseHeldItem(ECS::World& world, ECS::EntityHandle item, ECS::EntityHandle newParent);

/// What WatchedBoneWorldPose found.
enum class WatchedBoneQuery : uint8
{
    Found,
    NoCharacter, ///< The entity is not alive, or no SkeletonRef poses it.
    NoPose,      ///< The skeleton or the runtime of the character is still loading.
    NoBone,      ///< The skeleton has no bone with the key.
    NotWatched,  ///< No BoneSocket of the character watches the bone.
};

/// The world pose of a bone: a position in world meters and a rotation, with no scale.
struct BoneWorldPose
{
    Mathematics::WorldPosition Position;
    Mathematics::Quaternion Rotation{};
};

/// The world pose (SocketFrame, no scale) of the bone with the key `boneKey` of `character` (a SkeletonRef holder or a
/// model root), from the last copied frame. Only a watched bone answers; it builds no index and allocates nothing.
/// `closestKeys` holds the closest keys for NoBone (SkeletonData::FindClosestBoneKeys). Main thread, outside a parallel
/// system wave.
WatchedBoneQuery WatchedBoneWorldPose(ECS::World& world,
                                      ECS::EntityHandle character,
                                      std::string_view boneKey,
                                      BoneWorldPose& pose,
                                      std::vector<std::string>& closestKeys);

/// Who reads a message about an unknown bone key, which decides the word for a key.
enum class ClosestBoneKeysReader : uint8
{
    Log,       ///< A log line or a script error: "key".
    Inspector, ///< The socket's notice in its inspector, whose field is "Bone": "bone".
};

/// The sentence that ends a message about an unknown bone key with its closest keys, in the words of `reader`:
/// " The closest key is 'a'.", or on a tie " The closest keys are 'a' and 'b'.". Empty for no key.
std::string DescribeClosestBoneKeys(const std::vector<std::string>& closestKeys, ClosestBoneKeysReader reader);

} } // namespace GameEngine::Engine::Renderer
