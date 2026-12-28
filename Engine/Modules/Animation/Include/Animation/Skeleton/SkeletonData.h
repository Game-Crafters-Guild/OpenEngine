#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Types/Types.h"
#include "Types/StringId.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine { namespace Animation {

struct AnimChannel;

// Per-skeleton authored data. Bone hierarchy + rest pose + skin metadata.
//
// Lives in the Animation module so that retargeting / IK / pose evaluation
// can consume it without depending on the rendering pipeline. The legacy
// `Engine::Renderer::SkeletonData` symbol still resolves via a `using`
// alias in `Engine/ECSModules/Rendering/Include/ECSModules/Rendering/SkeletonStore.h`.
struct SkeletonData {
    // Hierarchy
    std::vector<int32> Parent;          // size = BoneCount

    // Rest/default local transforms per bone (used when no animation channel overrides)
    // Stored both as TRS components and as the original 4x4 local matrix (column-major) to preserve exact bind pose.
    std::vector<float> RestTranslation; // size = BoneCount * 3
    std::vector<float> RestRotation;    // size = BoneCount * 4 (x,y,z,w)
    std::vector<float> RestScale;       // size = BoneCount * 3
    std::vector<float> RestLocalMatrix; // size = BoneCount * 16 (column-major 4x4)

    // Bind/inverse bind (column-major 4x4 per bone)
    std::vector<float> BindPose;        // size = BoneCount * 16
    std::vector<float> InverseBind;     // size = BoneCount * 16
    // 1 for each bone whose InverseBind a skin sets, from a loader that writes no joint table (FBX skin clusters).
    // Empty when the loader writes no such record. The palette stays indexed by node.
    std::vector<uint8> SkinBoundBones;  // size = BoneCount when a loader records it

    // World-space anchors captured at load. Both are identity until a loader sets them.
    // SkeletonRootWorld: world transform of the skeleton root node (cgltf_skin::skeleton), or identity if unknown
    // MeshRootWorld: the frame the palette removes from each bone (inverse(MeshRootWorld) * World * InverseBind).
    // FBX: world transform of the mesh node using this skin. glTF and .blend: identity, so the joints place the mesh.
    Mathematics::Matrix4x4 SkeletonRootWorld;
    Mathematics::Matrix4x4 MeshRootWorld;

    uint32 BoneCount = 0;

    // Bone names per index: the inspector, the logs and the humanoid bone maps read them. A clip channel binds
    // by the hashed names (BoneNameIds), never by these strings.
    std::vector<std::string> BoneNames; // size = BoneCount when populated

    // Hashed bone names (FNV-1a 64-bit StringId); index 0 is the "no name" sentinel.
    // A channel binds by name only when its stored bone does not have the channel's name (see BoneOfChannel).
    std::vector<StringId> BoneNameIds; // size = BoneCount when populated

    // Built once after BoneNameIds is populated; read-only after that. Skips id 0, so a lookup of an empty name
    // always misses. A hash map: a bind looks up each named channel whose stored bone has another name.
    FastHashMap<StringId, uint32> BoneNameLookup;

    /// The key of each bone: a case-sensitive text of at most kMaxBoneKeyBytes bytes that selects exactly one bone.
    /// A derived key holds while the file's nodes stay the same. A bone socket stores a key.
    /// BoneNames stay as authored, because a clip binds its channels by name.
    std::vector<std::string> BoneKeys; // size = BoneCount when populated

    /// The bone that the importer adds as the root of the file's node tree, which the file does not name, or
    /// UINT32_MAX. Its derived key does not move with the file's nodes, so the import line leaves it out.
    uint32 ImporterRootBone = UINT32_MAX;

    /// The longest key: a bone socket's name buffer holds it with its terminating null.
    static constexpr size_t kMaxBoneKeyBytes = 63;

    /// True when every member is equal. A NaN anywhere makes two skeletons unequal.
    bool operator==(const SkeletonData&) const = default;

    // Hash BoneNames into BoneNameIds and rebuild BoneNameLookup and BoneKeys.
    // Loaders call this once after BoneNames + BoneCount are filled. Idempotent.
    void BuildBoneNameLookup();

    // The bone index of a hashed bone name: one hash probe, no allocation, no string
    // compare. Returns `fallbackIndex` when the id is 0 (no name), the lookup is
    // empty, or no bone has the name.
    uint32 ResolveBoneIndex(StringId nameId, uint32 fallbackIndex) const;

    /// The bone whose key is `key`, or UINT32_MAX when no bone has that key. The match is case-sensitive.
    uint32 FindBoneByKey(std::string_view key) const;

    /// The keys closest to `key`, a key that no bone has. A key that differs only by letter case comes first; else the
    /// nearest keys by NearestNames. When the name part of `key` (before the "#2" of a derived key) states a side, a
    /// bone whose name states the other side is never offered: a change of side is not a typo fix. Empty when no key is
    /// close; more than one key is a tie.
    std::vector<std::string> FindClosestBoneKeys(std::string_view key) const;

    /// The bone that `channel` writes on this skeleton, or UINT32_MAX when the channel finds no bone.
    /// When the channel and the skeleton both have names: the stored bone if it has the channel's name, else the first
    /// bone of that name. Else the stored index. The GPU route accepts a pair only where this gives each stored bone.
    uint32 BoneOfChannel(const AnimChannel& channel) const;

#if GE_DEBUG_INSTRUMENTATION
private:
    friend struct SkeletonDataTestAccess;
    /// The lookups of a bone name in BoneNameLookup that ResolveBoneIndex made on the calling thread so far.
    static uint64 NameLookupsOnThisThread();

public:
#endif

    // Spec-accurate (skin-order) metadata
    // JointNodes[j] = node index of skin.joints[j]
    uint32 SkinJointCount = 0;
    std::vector<uint32> JointNodes;             // length = SkinJointCount

    // Optional: node index of the mesh that uses this skeleton (for model-relative skinning)
    int32 MeshRootNode = -1; // -1 if unknown

    // Bones sorted parent-before-child, level by level from the roots.
    // Computed once by ComputeTopologicalSort() after hierarchy is populated.
    std::vector<uint32> TopologicalOrder;  // size = BoneCount

    // The joint closure: every skin joint and every ancestor up to its root,
    // the bones the GPU animation path evaluates (a bone outside it never
    // reaches the skin palette). Sorted like TopologicalOrder; level L holds
    // JointClosure[JointClosureLevelOffsets[L] .. JointClosureLevelOffsets[L+1]).
    // Without a joint table (SkinJointCount 0, or JointNodes not matching it)
    // every bone skins as a joint, so the closure is every bone.
    std::vector<uint32> JointClosure;             // bone index per closure bone
    std::vector<uint32> JointClosureLevelOffsets; // size = JointClosureLevelCount() + 1

    uint32 JointClosureLevelCount() const;

    // Compute TopologicalOrder and the joint closure from Parent and the joint
    // table via BFS. Call after Parent, SkinJointCount and JointNodes are
    // populated. Idempotent.
    void ComputeTopologicalSort();

    // Source FBX/glTF this skeleton was extracted from. Stored absolute when
    // the asset path is known; populated by the model loader and consumed by
    // the humanoid auto-bootstrap path to find the model whose humanoid rig
    // it uses. Empty when the skeleton was synthesized at runtime (tests,
    // procedural content).
    std::filesystem::path SourceModelPath;

private:
    /// Fill BoneKeys and m_BoneKeyLookup from BoneNames, case-sensitive, and log the derived keys of an imported
    /// model once. A first pass gives each first use of a name that fits its own text; a second pass gives the derived
    /// keys and steps past every key given before.
    void BuildBoneKeys();

    // The bone of each key, by HashStringId of the key.
    FastHashMap<StringId, uint32> m_BoneKeyLookup;
};

}} // namespace GameEngine::Animation
