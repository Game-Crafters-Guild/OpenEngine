#pragma once

#include "ECS/Entity.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <string_view>

namespace GameEngine
{
class ModelAsset;
namespace Animation { struct SkeletonData; }
namespace Components { struct BoneSocket; }
namespace ECS { class World; }

namespace Engine::Renderer
{

// The key of `node` in `skeleton`, which a factory socket names; empty when the skeleton has no key for the node.
std::string_view NodeKeyOf(const Animation::SkeletonData* skeleton, int32 node);

// The socket of a node carrier: it follows the pose of `key` and takes the node's full frame, its scale included.
Components::BoneSocket NodeSocket(std::string_view key);

// The imported nodes that hold a skinned mesh or have one below them. Their helpers stay plain entities, so the pose
// subtree of a skinned model keeps them and a clip writer reaches the skinned meshes through them.
FlatSet<int32> NodesAboveSkinnedMeshes(const ModelAsset& modelAsset);

// The carriers of the nodes of a model with a skeleton that place a part, a camera or a light and have no imported
// helper. A carrier sits under the model root at its node's model-space placement and holds a factory socket, so it
// follows its node's pose; the parts are its children.
class NodeCarriers
{
  public:
    NodeCarriers(ECS::World& world, ECS::EntityHandle root, const Animation::SkeletonData* skeleton);

    // The carrier of `node`, made at `placement` (column-major, model space) on its first use. Invalid when the model
    // has no root or its skeleton has no key for the node.
    ECS::EntityHandle Of(int32 node, const float* placement);

  private:
    ECS::World& m_World;
    ECS::EntityHandle m_Root;
    const Animation::SkeletonData* m_Skeleton;
    FlatMap<int32, ECS::EntityHandle> m_Carriers;
};

// The entity that an imported camera or light of `node` joins: the node's helper, else its carrier, made at
// `placement`. Invalid when the node has neither, so the camera or light takes an entity of its own.
ECS::EntityHandle NodeEntityOf(const FlatMap<int32, ECS::EntityHandle>& helpers,
                               NodeCarriers& carriers,
                               int32 node,
                               const float* placement);

} // namespace Engine::Renderer
} // namespace GameEngine
