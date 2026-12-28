#include "Engine/Rendering/ModelNodeCarriers.h"

#include "Assets/ModelAsset.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"

namespace GameEngine
{
namespace Engine::Renderer
{

std::string_view NodeKeyOf(const SkeletonData* skeleton, int32 node)
{
    if (!skeleton || node < 0 || static_cast<size_t>(node) >= skeleton->BoneKeys.size())
        return {};
    return skeleton->BoneKeys[static_cast<size_t>(node)];
}

Components::BoneSocket NodeSocket(std::string_view key)
{
    Components::BoneSocket socket{};
    socket.SetBoneName(key);
    socket.InheritBoneScale = true;
    socket.MadeByModelFactory = true;
    return socket;
}

FlatSet<int32> NodesAboveSkinnedMeshes(const ModelAsset& modelAsset)
{
    FlatMap<int32, int32> parentOf;
    for (const auto& node : modelAsset.GetImportedSceneNodes())
        parentOf.InsertOrAssign(node.SourceNodeIndex, node.ParentSourceNodeIndex);
    FlatSet<int32> nodes;
    for (uint32 i = 0; i < modelAsset.GetMeshCount(); ++i)
    {
        const Mesh& mesh = modelAsset.GetMesh(i);
        if (!mesh.IsSkinned())
            continue;
        // A node already in the set has its ancestors in it too, so the walk ends there; this also ends a cycle.
        for (int32 node = mesh.SourceNodeIndex; node >= 0 && nodes.Insert(node);)
        {
            const int32* parent = parentOf.Find(node);
            node = parent ? *parent : -1;
        }
    }
    return nodes;
}

NodeCarriers::NodeCarriers(ECS::World& world, ECS::EntityHandle root, const SkeletonData* skeleton)
    : m_World(world), m_Root(root), m_Skeleton(skeleton)
{
}

ECS::EntityHandle NodeCarriers::Of(int32 node, const float* placement)
{
    if (const ECS::EntityHandle* found = m_Carriers.Find(node))
        return *found;
    const std::string_view key = NodeKeyOf(m_Skeleton, node);
    if (key.empty() || !m_Root.IsValid())
        return {};
    ECS::ComponentBundle bundle;
    bundle.Add(Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4::FromColumnMajor(placement)));
    bundle.Add(Components::MakeName(key));
    bundle.Add(Components::Parent{m_Root});
    bundle.Add(NodeSocket(key));
    const ECS::EntityHandle carrier = m_World.CreateFromBundleHandle(bundle);
    m_Carriers.InsertOrAssign(node, carrier);
    return carrier;
}

ECS::EntityHandle NodeEntityOf(const FlatMap<int32, ECS::EntityHandle>& helpers,
                               NodeCarriers& carriers,
                               int32 node,
                               const float* placement)
{
    if (node < 0)
        return {};
    const ECS::EntityHandle* helper = helpers.Find(node);
    if (helper && helper->IsValid())
        return *helper;
    return carriers.Of(node, placement);
}

} // namespace Engine::Renderer
} // namespace GameEngine
