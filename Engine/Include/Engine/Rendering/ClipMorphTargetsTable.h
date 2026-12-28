#pragma once

#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine
{
class ModelAsset;

namespace Animation
{
class AnimationClip;
}

namespace Engine::Renderer
{

/// The morph targets of one mesh that each morph weight channel of one clip writes, found once so that a frame
/// compares no name. A channel names its mesh by the name of the mesh's node, and by the node's number in its file
/// when a name is missing or more than one node has it. A name that no node of the model has names the one node that
/// has every shape the clip drives on that node.
struct ClipMorphTargets
{
    struct Target
    {
        uint32 Channel; // index into the clip's channels
        uint32 Weight;  // index into the mesh's morph targets; below MorphTargetWeights::kMaxWeights
    };
    std::vector<Target> Targets; // in channel order, so a later channel on one target writes last
    uint64 MeshesStamp = 0;
    uint64 ClipStamp = 0;
    bool Bound = false;
};

/// Finds the morph target that each morph weight channel of `clip` writes on mesh `meshId` of `model`.
ClipMorphTargets BindClipMorphTargets(const ModelAsset& model, uint32 meshId, const Animation::AnimationClip& clip);

/// The morph targets of each (model, mesh, clip index) that one system plays. A system owns its table and reads it
/// only inside its own update, so the table takes no lock. An entry binds again when the model's meshes stamp or the
/// clip's channels stamp differs from the ones it was made from.
class ClipMorphTargetsTable
{
public:
    /// The targets of `clip` on mesh `meshId` of `model`, bound on the first ask and again after a write of either.
    /// The reference is valid until the next call.
    const ClipMorphTargets& GetOrBind(const ModelAsset& model, uint32 meshId, uint32 clipIndex,
                                      const Animation::AnimationClip& clip);

    /// The entry of the triple, or null when it was never bound.
    const ClipMorphTargets* Find(const GUID& model, uint32 meshId, uint32 clipIndex) const;
    /// True when `clip` (ClipStore index `clipIndex`) has a morph weight channel. Found again after a write of its
    /// channels, so a clip with no such channel costs one lookup and binds no mesh.
    bool DrivesShapes(uint32 clipIndex, const Animation::AnimationClip& clip);

private:
    struct ClipShapes
    {
        uint64 ClipStamp = 0;
        bool Drives = false;
    };
    FastHashMap<GUID, FastHashMap<uint64, ClipMorphTargets>> m_Entries;
    FastHashMap<uint32, ClipShapes> m_ClipShapes;
};

} // namespace Engine::Renderer
} // namespace GameEngine
