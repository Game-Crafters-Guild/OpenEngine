#pragma once

#include "Animation/HumanBone.h"
#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Animation
{

/// How the retarget bake turned a hand row. AsWritten: a row the bake did not turn
/// (a clip-frame bake, an edit in the inspector, a file edited by hand); it is used as written.
enum class HandTurn : uint8
{
    AsWritten,
    Forearm,         ///< No finger base: identity, the forearm's correction.
    Fingers,         ///< Turned by its finger base.
    FingersAndThumb, ///< Turned by its finger base, then rolled by its thumb base.
};

// One source-rig bone -> canonical bone binding. CachedSourceIndex is a
// runtime acceleration; the source-of-truth is SourceBoneName. The cached
// index is rebuilt by the resolver when the rig is bound to a SkeletonData
// (or after a skeleton-data hot-reload). It is intentionally not required
// to round-trip through JSON.
struct HumanoidBoneMapping
{
    HumanBone Canonical = HumanBone::None;
    std::string SourceBoneName;
    uint32 CachedSourceIndex = ~0u;
    Mathematics::Quaternion RetargetPoseRotation; // identity by default
    // Which bone named SourceBoneName, counted from 0 in skeleton order. Not 0
    // only when the skeleton repeats the name (e.g. a digit name on both hands).
    uint32 SourceBoneOccurrence = 0;
    /// Set by the retarget bake on hand rows only. RetargetNode pairs two rigs'
    /// hands by it. Each writer of RetargetPoseRotation resets it to AsWritten.
    HandTurn HandTurnSource = HandTurn::AsWritten;
    /// With FingersAndThumb: the thumb's roll, so that RetargetPoseRotation =
    /// HandThumbRoll * (the turn by the finger base alone).
    Mathematics::Quaternion HandThumbRoll;
};

struct SkeletonData;

// Chain category. Drives chain solver selection and op-stack defaults.
enum class ChainKind : uint8
{
    LeftArm,
    RightArm,
    LeftLeg,
    RightLeg,
    Spine,
    Head,
    LeftFingers,
    RightFingers,
    Tail,
    Other
};

const char* ChainKindToString(ChainKind kind);
ChainKind ChainKindFromString(std::string_view name);

// One bone chain (Start -> End in canonical hierarchy). IncludeBones lists
// the bones traversed; FK transport and IK solvers iterate this list.
struct HumanoidChain
{
    ChainKind Kind = ChainKind::Other;
    HumanBone Start = HumanBone::None;
    HumanBone End = HumanBone::None;
    std::vector<HumanBone> IncludeBones;
};

// Body proportion summary, in the rig's local units. PerChainLengths is
// a parallel array sized to ChainKind::Other + 1; entries are zero for
// chains the rig does not have (e.g. tail).
struct BodyProportions
{
    float HipHeight = 0.0f;
    float ShoulderWidth = 0.0f;
    float LegLength = 0.0f;
    float ArmLength = 0.0f;
    std::array<float, 10> PerChainLengths = {};
};

// How an attachment bone is driven during retargeting.
enum class AttachmentPassthroughMode : uint8
{
    CopyLocal,   // Copy source local rotation; default for cosmetic bones.
    Procedural,  // Driven by a runtime op (cloak, hair, etc.).
    Static       // Hold local pose unchanged.
};

const char* AttachmentPassthroughModeToString(AttachmentPassthroughMode mode);
AttachmentPassthroughMode AttachmentPassthroughModeFromString(std::string_view name);

// Cosmetic / accessory bone that is not part of the canonical humanoid.
// LocalOffset is in the parent's local space.
struct AttachmentBone
{
    std::string Name;
    HumanBone ParentBone = HumanBone::None;
    Mathematics::Vector3 LocalOffset;
    AttachmentPassthroughMode Mode = AttachmentPassthroughMode::CopyLocal;
};

// HumanoidRig binds a specific source skeleton to a SkeletonProfile. It
// owns the canonical bone map, retarget pose deltas, chain definitions,
// body proportions, and attachment bones.
class HumanoidRig : public ::GameEngine::Asset
{
  public:
    static constexpr int32 kSchemaVersion = 1;

    HumanoidRig(const ::GameEngine::GUID& guid, const std::filesystem::path& path)
        : ::GameEngine::Asset(guid, ::GameEngine::AssetType::HumanoidRig, path) {}

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    bool SaveToData(Vector<uint8>& outData) const;
    bool SaveToPath(const std::filesystem::path& path) const;
    // Writes the own file (ReplaceAssetFile). It logs nothing: the caller tells the answer.
    [[nodiscard]] SaveResult Save() const;

    int32 Version() const { return m_Version; }

    const ::GameEngine::GUID& ProfileRef() const { return m_ProfileRef; }
    void SetProfileRef(const ::GameEngine::GUID& guid) { m_ProfileRef = guid; }

    const std::vector<HumanoidBoneMapping>& BoneMap() const { return m_BoneMap; }
    std::vector<HumanoidBoneMapping>& BoneMapMutable() { return m_BoneMap; }

    /// The index of the SourceBoneOccurrence-th bone of `skel` named as `mapping`, by name id (`skel` needs
    /// its BoneNameIds). CachedSourceIndex (when in range) when no bone has the name; ~0u, with a
    /// warning that names this rig's file and the row, when fewer bones have it.
    uint32 ResolveSourceBone(const HumanoidBoneMapping& mapping, const SkeletonData& skel) const;
    /// The bone of `skel` that this rig's Hips row maps (ResolveSourceBone); ~0u when the rig has no Hips row.
    uint32 HipsBone(const SkeletonData& skel) const;

    const std::vector<HumanoidChain>& Chains() const { return m_Chains; }
    std::vector<HumanoidChain>& ChainsMutable() { return m_Chains; }

    const std::vector<HumanBone>& TranslationBones() const { return m_TranslationBones; }
    std::vector<HumanBone>& TranslationBonesMutable() { return m_TranslationBones; }

    const BodyProportions& Proportions() const { return m_Proportions; }
    BodyProportions& ProportionsMutable() { return m_Proportions; }

    const std::vector<AttachmentBone>& Attachments() const { return m_Attachments; }
    std::vector<AttachmentBone>& AttachmentsMutable() { return m_Attachments; }

    // True when the rig was synthesized by AutoImportHumanoidRig and saved
    // as a sidecar by ModelAsset::PostLoad. ModelAsset uses this to decide
    // whether it can safely overwrite the sidecar on subsequent loads:
    // auto = true means the sidecar was machine-generated and can be
    // refreshed; auto = false means the user (or editor inspector) saved
    // their own edits and the sidecar must not be clobbered.
    bool AutoGenerated() const { return m_AutoGenerated; }
    void SetAutoGenerated(bool value) { m_AutoGenerated = value; }

    // A hash of every value a retarget build reads: two rig objects with equal values have equal hashes. 0 until
    // HashContent runs; ModelAsset::PublishHumanoidRig runs it once the rig is final.
    uint64 ContentHash() const { return m_ContentHash; }
    void HashContent();

  private:
    bool ParseJson(const std::string& text);
    // Logs that the file is not loaded and why and fails the asset; returns false.
    bool Refuse(std::string_view reason);
    std::string SerializeJson() const;

    int32 m_Version = 0;
    ::GameEngine::GUID m_ProfileRef; // null by default
    std::vector<HumanoidBoneMapping> m_BoneMap;
    std::vector<HumanoidChain> m_Chains;
    std::vector<HumanBone> m_TranslationBones { HumanBone::Hips };
    BodyProportions m_Proportions;
    std::vector<AttachmentBone> m_Attachments;
    bool m_AutoGenerated = false;
    uint64 m_ContentHash = 0;
};

} // namespace Animation
} // namespace GameEngine
