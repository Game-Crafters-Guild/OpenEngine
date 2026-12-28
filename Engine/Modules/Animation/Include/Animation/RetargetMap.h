#pragma once

#include "Animation/Humanoid/HumanoidRig.h"
#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace Animation
{

// Per-chain FK rotation transport mode. OneToOne is the same-profile fast
// path; SlerpAlongArc is used for long chains (e.g., spine) where
// transporting per-bone rotation to a different proportions/orientation
// produces unstable results.
enum class FKRotationMode : uint8
{
    OneToOne,
    Transport,
    SlerpAlongArc
};

// Per-chain translation transport mode.
enum class FKTranslationMode : uint8
{
    None,
    PerBoneScale,
    UniformChainScale
};

const char* FKRotationModeToString(FKRotationMode mode);
FKRotationMode FKRotationModeFromString(std::string_view name);
const char* FKTranslationModeToString(FKTranslationMode mode);
FKTranslationMode FKTranslationModeFromString(std::string_view name);

struct FKSettings
{
    FKRotationMode RotationMode = FKRotationMode::OneToOne;
    float RotationAlpha = 1.0f;
    FKTranslationMode TranslationMode = FKTranslationMode::None;
};

struct IKSettings
{
    bool Enabled = false;
    float BlendToSource = 1.0f;
    float Extension = 0.0f;
};

struct FootLockSettings
{
    bool Enabled = false;
    float SpeedThreshold = 0.05f; // m/s; below this the foot is considered planted
    float LockBlend = 1.0f;       // 0 = ignore lock, 1 = full lock
};

// One source-chain -> target-chain pairing with all settings.
struct ChainPairing
{
    ChainKind Kind = ChainKind::Other;
    FKSettings FK;
    IKSettings IK;
    FootLockSettings FootLock;
};

// One op-stack entry. Free-form params; the op runtime resolves Params at
// schedule time. Stored as nlohmann::json so unknown ops still round-trip.
struct OpStackEntry
{
    std::string OpName;
    nlohmann::json Params;
};

// RetargetMap: pairs the humanoid rigs of a source model and a target model,
// with chain settings and an op stack. A character finds its map by the two models, so no asset reference names it.
class RetargetMap : public ::GameEngine::Asset
{
  public:
    static constexpr int32 kSchemaVersion = 1;

    RetargetMap(const ::GameEngine::GUID& guid, const std::filesystem::path& path)
        : ::GameEngine::Asset(guid, ::GameEngine::AssetType::RetargetMap, path) {}

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    bool SaveToData(Vector<uint8>& outData) const;
    bool SaveToPath(const std::filesystem::path& path) const;
    // Writes the own file (ReplaceAssetFile). It logs nothing: the caller tells the answer.
    [[nodiscard]] SaveResult Save() const;

    // Builds the default map that pairs the humanoid chains present on both rigs. The map is loaded.
    static std::shared_ptr<RetargetMap> BuildDefault(const ::GameEngine::GUID& guid,
                                                     const HumanoidRig& source,
                                                     const ::GameEngine::GUID& sourceModel,
                                                     const HumanoidRig& target,
                                                     const ::GameEngine::GUID& targetModel);

    int32 Version() const { return m_Version; }

    // The two models whose rigs the map pairs. A model publishes its rig under ModelAsset::DeriveHumanoidRigGuid.
    const ::GameEngine::GUID& SourceModelRef() const { return m_SourceModelRef; }
    const ::GameEngine::GUID& TargetModelRef() const { return m_TargetModelRef; }
    void SetSourceModelRef(const ::GameEngine::GUID& guid) { m_SourceModelRef = guid; }
    void SetTargetModelRef(const ::GameEngine::GUID& guid) { m_TargetModelRef = guid; }

    const std::vector<ChainPairing>& ChainMap() const { return m_ChainMap; }
    std::vector<ChainPairing>& ChainMapMutable() { return m_ChainMap; }

    const std::vector<OpStackEntry>& OpStack() const { return m_OpStack; }
    std::vector<OpStackEntry>& OpStackMutable() { return m_OpStack; }

    // True when either model ref is null. A map that is not complete is not used.
    bool IsBroken() const
    {
        return m_SourceModelRef.IsNull() || m_TargetModelRef.IsNull();
    }

    // A number that no other map object or load of this process has. A packed copy of the map names it.
    uint64 BuildStamp() const { return m_BuildStamp; }

    // True when both maps pair the same models with the same chains and ops.
    bool SameContent(const RetargetMap& other) const { return SerializeJson() == other.SerializeJson(); }

  private:
    static uint64 NextBuildStamp();
    bool ParseJson(const std::string& text);
    // Logs that the file is not loaded and why and fails the asset; returns false.
    bool Refuse(std::string_view reason);
    std::string SerializeJson() const;

    uint64 m_BuildStamp = NextBuildStamp();
    int32 m_Version = 0;
    ::GameEngine::GUID m_SourceModelRef;
    ::GameEngine::GUID m_TargetModelRef;
    std::vector<ChainPairing> m_ChainMap;
    std::vector<OpStackEntry> m_OpStack;
};

} // namespace Animation
} // namespace GameEngine
