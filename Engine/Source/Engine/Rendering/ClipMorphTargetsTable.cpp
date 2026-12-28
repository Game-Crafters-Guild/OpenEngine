#include "Engine/Rendering/ClipMorphTargetsTable.h"

#include "Animation/AnimationClip.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Logger/Logger.h"
#include "Types/StringId.h"

#include <algorithm>

namespace GameEngine
{
namespace Engine::Renderer
{

namespace
{

using Animation::AnimChannel;
using Animation::AnimPath;

uint64 MeshClipKey(uint32 meshId, uint32 clipIndex)
{
    return (static_cast<uint64>(meshId) << 32) | static_cast<uint64>(clipIndex);
}

// True when no other morph weight channel of `clip` has the node name of `channel` at another node number.
bool NodeNameIsUniqueInClip(const Animation::AnimationClip& clip, const AnimChannel& channel)
{
    return std::ranges::none_of(clip.GetChannels(), [&channel](const AnimChannel& other) {
        return other.path == AnimPath::MorphWeight && other.boneIndex != channel.boneIndex &&
               other.nodeName == channel.nodeName;
    });
}

// True when more than one node of `model` that draws a mesh has the name `name`.
bool NodeNameIsSharedInModel(const ModelAsset& model, const String& name)
{
    int32 firstNode = -1;
    for (uint32 meshId = 0; meshId < model.GetMeshCount(); ++meshId)
    {
        const Mesh& mesh = model.GetMesh(meshId);
        if (mesh.SourceNodeName != name)
            continue;
        if (firstNode < 0)
            firstNode = mesh.SourceNodeIndex;
        else if (mesh.SourceNodeIndex != firstNode)
            return true;
    }
    return false;
}

// The number of targets of `mesh` that a channel can drive.
uint32 DrivenTargetCount(const Mesh& mesh)
{
    return std::min<uint32>(Components::MorphTargetWeights::kMaxWeights, static_cast<uint32>(mesh.MorphTargets.size()));
}

// The first of the first `count` targets of `mesh` that `channel` names: by hashed name, else by name, else the first
// target. UINT32_MAX when none.
uint32 TargetOfChannel(const Mesh& mesh, uint32 count, const AnimChannel& channel)
{
    for (uint32 target = 0; target < count; ++target)
    {
        const String& name = mesh.MorphTargets[target].Name;
        if (channel.targetNameId != 0)
        {
            if ((name.empty() ? 0u : HashStringId(name)) != channel.targetNameId)
                continue;
        }
        else if (!channel.targetName.empty() && channel.targetName != name)
        {
            continue;
        }
        return target;
    }
    return UINT32_MAX;
}

// True when a node of `model` that draws a mesh has the name `name`.
bool NodeNameIsInModel(const ModelAsset& model, const String& name)
{
    for (uint32 meshId = 0; meshId < model.GetMeshCount(); ++meshId)
        if (model.GetMesh(meshId).SourceNodeName == name)
            return true;
    return false;
}

// True when `mesh` has a target for each morph weight channel of `clip` on the node `nodeName`. All targets count,
// also those past the ones a channel can drive: a file exports a channel for each target of the node.
bool MeshHasShapesOfNode(const Mesh& mesh, const Animation::AnimationClip& clip, const String& nodeName)
{
    const uint32 count = static_cast<uint32>(mesh.MorphTargets.size());
    return std::ranges::all_of(clip.GetChannels(), [&](const AnimChannel& channel) {
        return channel.path != AnimPath::MorphWeight || channel.nodeName != nodeName ||
               TargetOfChannel(mesh, count, channel) != UINT32_MAX;
    });
}

// The number of morph weight channels of `clip` on the node `nodeName`.
size_t ChannelCountOfNode(const Animation::AnimationClip& clip, const String& nodeName)
{
    return static_cast<size_t>(std::ranges::count_if(clip.GetChannels(), [&nodeName](const AnimChannel& channel) {
        return channel.path == AnimPath::MorphWeight && channel.nodeName == nodeName;
    }));
}

// The number of the node of `model` that draws a mesh with only the shapes that `clip` drives on node `nodeName`, when
// one node does; else the one node with all of those shapes and more. -1 when no single node fits. A node whose shapes
// are also on the head (lashes, brows) so finds itself. A copy of a mesh for other default weights counts as the node
// of the mesh it copies, so the channels move that mesh alone.
int32 OneNodeWithShapesOfNode(const ModelAsset& model, const Animation::AnimationClip& clip, const String& nodeName)
{
    const size_t shapes = ChannelCountOfNode(clip, nodeName);
    int32 equal = -1;
    int32 all = -1;
    bool twoEqual = false;
    bool twoAll = false;
    for (uint32 meshId = 0; meshId < model.GetMeshCount(); ++meshId)
    {
        const Mesh& mesh = model.GetMesh(meshId);
        const int32 node = mesh.CopyOfNodeIndex >= 0 ? mesh.CopyOfNodeIndex : mesh.SourceNodeIndex;
        if (node < 0 || !MeshHasShapesOfNode(mesh, clip, nodeName))
            continue;
        twoAll |= all >= 0 && all != node;
        all = all < 0 ? node : all;
        // It has a shape for each channel, so with as many shapes as channels it has no other shape.
        if (mesh.MorphTargets.size() != shapes)
            continue;
        twoEqual |= equal >= 0 && equal != node;
        equal = equal < 0 ? node : equal;
    }
    if (equal >= 0 && !twoEqual)
        return equal;
    return twoAll ? -1 : all;
}

// The node that the last node name of a bind found by its shapes, so that the channels of one node look once.
struct NodeOfShapes
{
    String Name;
    int32 Node = -1;
    bool Says = false;           // true on the model's first mesh with targets, so a model says a node once
    std::vector<String> Unfound; // when `Says`: the node names that no single node of the model fits
};

// True when `channel` drives `mesh`: by the node's name when both have one and it names one node on each side, else
// by the node's number in the file. A name that no node of the model has (a node renamed in the clip's file, such as
// "Head.001") names the node that OneNodeWithShapesOfNode finds by the shapes the clip drives on that node.
bool ChannelDrivesMesh(const ModelAsset& model, const Mesh& mesh, const Animation::AnimationClip& clip,
                       const AnimChannel& channel, NodeOfShapes& byShapes)
{
    if (channel.nodeName.empty() || mesh.SourceNodeName.empty() || !NodeNameIsUniqueInClip(clip, channel) ||
        NodeNameIsSharedInModel(model, channel.nodeName))
        return channel.boneIndex == UINT32_MAX || mesh.SourceNodeIndex < 0 ||
               channel.boneIndex == static_cast<uint32>(mesh.SourceNodeIndex);
    if (NodeNameIsInModel(model, channel.nodeName))
        return channel.nodeName == mesh.SourceNodeName;
    if (byShapes.Name != channel.nodeName)
    {
        byShapes.Name = channel.nodeName;
        byShapes.Node = OneNodeWithShapesOfNode(model, clip, channel.nodeName);
        const bool unfound = byShapes.Node < 0 && byShapes.Says;
        if (unfound && std::ranges::find(byShapes.Unfound, channel.nodeName) == byShapes.Unfound.end())
            byShapes.Unfound.push_back(channel.nodeName);
    }
    return byShapes.Node >= 0 && byShapes.Node == mesh.SourceNodeIndex;
}

// True when a morph weight channel of `clip` drives a target of a mesh of `model`.
bool ClipMovesModel(const ModelAsset& model, const Animation::AnimationClip& clip)
{
    for (uint32 meshId = 0; meshId < model.GetMeshCount(); ++meshId)
    {
        const Mesh& mesh = model.GetMesh(meshId);
        NodeOfShapes byShapes;
        for (const AnimChannel& channel : clip.GetChannels())
            if (channel.path == AnimPath::MorphWeight && ChannelDrivesMesh(model, mesh, clip, channel, byShapes) &&
                TargetOfChannel(mesh, DrivenTargetCount(mesh), channel) != UINT32_MAX)
                return true;
    }
    return false;
}

// True when a mesh of `model` has a target that `clip` drives on node `nodeName`.
bool ModelHasAShapeOfNode(const ModelAsset& model, const Animation::AnimationClip& clip, const String& nodeName)
{
    for (uint32 meshId = 0; meshId < model.GetMeshCount(); ++meshId)
    {
        const Mesh& mesh = model.GetMesh(meshId);
        for (const AnimChannel& channel : clip.GetChannels())
            if (channel.path == AnimPath::MorphWeight && channel.nodeName == nodeName &&
                TargetOfChannel(mesh, static_cast<uint32>(mesh.MorphTargets.size()), channel) != UINT32_MAX)
                return true;
    }
    return false;
}

// Says each node of `byShapes.Unfound` whose shapes the model has, when the clip moves no mesh of the model. A model
// that the clip moves by another node, or that has none of the shapes (hair beside a face), says nothing.
void SayUnfoundNodes(const ModelAsset& model, const Animation::AnimationClip& clip, const NodeOfShapes& byShapes)
{
    if (byShapes.Unfound.empty() || ClipMovesModel(model, clip))
        return;
    for (const String& nodeName : byShapes.Unfound)
        if (ModelHasAShapeOfNode(model, clip, nodeName))
            Logger::Log::Warning("Clip '{}' animates the shapes of node '{}'. Model '{}' has no node of that name and "
                                 "no single node with all of those shapes, so those shapes do not move. Give the "
                                 "node the same name in both files.",
                                 clip.GetName(), nodeName, model.GetName());
}

} // namespace

ClipMorphTargets BindClipMorphTargets(const ModelAsset& model, uint32 meshId, const Animation::AnimationClip& clip)
{
    ClipMorphTargets binding;
    // Read before the names: a write during the build leaves an old stamp, so the next ask binds again.
    binding.ClipStamp = clip.GetChannelsStamp();
    binding.MeshesStamp = model.GetMeshesStamp();
    binding.Bound = true;
    if (meshId >= model.GetMeshCount())
        return binding;
    const Mesh& mesh = model.GetMesh(meshId);
    const uint32 count = DrivenTargetCount(mesh);
    NodeOfShapes byShapes;
    uint32 firstWithTargets = 0;
    while (firstWithTargets < model.GetMeshCount() && model.GetMesh(firstWithTargets).MorphTargets.empty())
        ++firstWithTargets;
    byShapes.Says = firstWithTargets == meshId;
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    for (uint32 channelIndex = 0; channelIndex < channels.size(); ++channelIndex)
    {
        const AnimChannel& channel = channels[channelIndex];
        if (channel.path != AnimPath::MorphWeight || !ChannelDrivesMesh(model, mesh, clip, channel, byShapes))
            continue;
        const uint32 target = TargetOfChannel(mesh, count, channel);
        if (target != UINT32_MAX)
            binding.Targets.push_back({channelIndex, target});
    }
    if (binding.Targets.empty())
        SayUnfoundNodes(model, clip, byShapes);
    return binding;
}

const ClipMorphTargets& ClipMorphTargetsTable::GetOrBind(const ModelAsset& model, uint32 meshId, uint32 clipIndex,
                                                         const Animation::AnimationClip& clip)
{
    ClipMorphTargets& entry = m_Entries[model.GetGUID()][MeshClipKey(meshId, clipIndex)];
    if (!entry.Bound || entry.MeshesStamp != model.GetMeshesStamp() || entry.ClipStamp != clip.GetChannelsStamp())
        entry = BindClipMorphTargets(model, meshId, clip);
    return entry;
}

const ClipMorphTargets* ClipMorphTargetsTable::Find(const GUID& model, uint32 meshId, uint32 clipIndex) const
{
    const auto meshes = m_Entries.find(model);
    if (meshes == m_Entries.end())
        return nullptr;
    const auto entry = meshes->second.find(MeshClipKey(meshId, clipIndex));
    return entry == meshes->second.end() ? nullptr : &entry->second;
}

bool ClipMorphTargetsTable::DrivesShapes(uint32 clipIndex, const Animation::AnimationClip& clip)
{
    ClipShapes& entry = m_ClipShapes[clipIndex];
    const uint64 stamp = clip.GetChannelsStamp();
    if (entry.ClipStamp != stamp)
    {
        entry.ClipStamp = stamp;
        entry.Drives = std::ranges::any_of(clip.GetChannels(), [](const AnimChannel& channel) {
            return channel.path == AnimPath::MorphWeight;
        });
    }
    return entry.Drives;
}

} // namespace Engine::Renderer
} // namespace GameEngine
