#include "Animation/Humanoid/HumanoidRig.h"

#include "Animation/Skeleton/SkeletonData.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Serialization/JsonRead.h"
#include "Types/PathUtils.h"

#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace GameEngine
{
namespace Animation
{

namespace
{

using json = nlohmann::json;

constexpr const char* kChainKindNames[] = {
    "LeftArm",
    "RightArm",
    "LeftLeg",
    "RightLeg",
    "Spine",
    "Head",
    "LeftFingers",
    "RightFingers",
    "Tail",
    "Other"
};
static_assert(sizeof(kChainKindNames) / sizeof(kChainKindNames[0]) ==
                  static_cast<size_t>(ChainKind::Other) + 1,
              "kChainKindNames must enumerate every ChainKind");

constexpr const char* kAttachmentPassthroughModeNames[] = {
    "CopyLocal",
    "Procedural",
    "Static"
};
static_assert(sizeof(kAttachmentPassthroughModeNames) / sizeof(kAttachmentPassthroughModeNames[0]) ==
                  static_cast<size_t>(AttachmentPassthroughMode::Static) + 1,
              "kAttachmentPassthroughModeNames must enumerate every AttachmentPassthroughMode");

json Vec3ToJson(const Mathematics::Vector3& v) { return json::array({v.x, v.y, v.z}); }

json QuatToJson(const Mathematics::Quaternion& q)
{
    const glm::quat& g = q.GetGLM();
    return json::array({g.w, g.x, g.y, g.z});
}

constexpr const char* kHandTurnNames[] = {"asWritten", "forearm", "fingers", "fingersAndThumb"};
static_assert(sizeof(kHandTurnNames) / sizeof(kHandTurnNames[0]) == static_cast<size_t>(HandTurn::FingersAndThumb) + 1,
              "kHandTurnNames must enumerate every HandTurn");

// False when `name` is no HandTurn name.
bool HandTurnFromString(const std::string& name, HandTurn& out)
{
    for (size_t i = 0; i < std::size(kHandTurnNames); ++i)
    {
        if (name == kHandTurnNames[i])
        {
            out = static_cast<HandTurn>(i);
            return true;
        }
    }
    return false;
}

} // namespace

uint32 HumanoidRig::ResolveSourceBone(const HumanoidBoneMapping& mapping, const SkeletonData& skel) const
{
    const uint32 cached = mapping.CachedSourceIndex < skel.BoneCount ? mapping.CachedSourceIndex : ~0u;
    if (mapping.SourceBoneName.empty())
        return cached;
    const StringId nameId = HashStringId(mapping.SourceBoneName);
    uint32 seen = 0;
    for (uint32 b = 0; b < skel.BoneCount && b < skel.BoneNameIds.size(); ++b)
    {
        if (skel.BoneNameIds[b] == nameId && seen++ == mapping.SourceBoneOccurrence)
            return b;
    }
    if (seen == 0)
        return cached;
    Logger::Log::Warning("HumanoidRig: in '{}', the {} row maps bone {} (from 0) of the name '{}', but the skeleton has {} bones of "
                         "that name; the row maps no bone. Set sourceBoneOccurrence below {}, or delete the rig file to derive it again",
                         PathToUtf8(GetPath()), HumanBoneToString(mapping.Canonical), mapping.SourceBoneOccurrence,
                         mapping.SourceBoneName, seen, seen);
    return ~0u;
}

const char* ChainKindToString(ChainKind kind)
{
    const auto idx = static_cast<size_t>(kind);
    if (idx >= sizeof(kChainKindNames) / sizeof(kChainKindNames[0]))
        return "Other";
    return kChainKindNames[idx];
}

ChainKind ChainKindFromString(std::string_view name)
{
    for (size_t i = 0; i < sizeof(kChainKindNames) / sizeof(kChainKindNames[0]); ++i)
    {
        if (name == kChainKindNames[i])
            return static_cast<ChainKind>(i);
    }
    return ChainKind::Other;
}

const char* AttachmentPassthroughModeToString(AttachmentPassthroughMode mode)
{
    const auto idx = static_cast<size_t>(mode);
    if (idx >= sizeof(kAttachmentPassthroughModeNames) / sizeof(kAttachmentPassthroughModeNames[0]))
        return "CopyLocal";
    return kAttachmentPassthroughModeNames[idx];
}

AttachmentPassthroughMode AttachmentPassthroughModeFromString(std::string_view name)
{
    for (size_t i = 0; i < sizeof(kAttachmentPassthroughModeNames) / sizeof(kAttachmentPassthroughModeNames[0]); ++i)
    {
        if (name == kAttachmentPassthroughModeNames[i])
            return static_cast<AttachmentPassthroughMode>(i);
    }
    return AttachmentPassthroughMode::CopyLocal;
}

bool HumanoidRig::Load()
{
    SetState(AssetState::Loading);

    String text;
    if (!ReadFileTextShared(GetPath(), text))
    {
        Logger::Log::Error("HumanoidRig: cannot open '{}'", PathToUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }
    return ParseJson(text);
}

bool HumanoidRig::LoadFromData(std::span<const uint8> data)
{
    SetState(AssetState::Loading);
    const std::string text(reinterpret_cast<const char*>(data.data()), data.size());
    return ParseJson(text);
}

void HumanoidRig::Unload()
{
    m_Version = 0;
    m_ProfileRef = ::GameEngine::GUID();
    m_BoneMap.clear();
    m_Chains.clear();
    m_TranslationBones.clear();
    m_TranslationBones.push_back(HumanBone::Hips);
    m_Proportions = BodyProportions{};
    m_Attachments.clear();
    m_AutoGenerated = false;
    SetState(AssetState::Unloaded);
}

bool HumanoidRig::SaveToData(Vector<uint8>& outData) const
{
    const std::string serialized = SerializeJson();
    outData.assign(serialized.begin(), serialized.end());
    return true;
}

bool HumanoidRig::SaveToPath(const std::filesystem::path& path) const
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.is_open())
    {
        Logger::Log::Error("HumanoidRig: cannot open '{}' for write", PathToUtf8(path));
        return false;
    }
    const std::string serialized = SerializeJson();
    file.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    return file.good();
}

bool HumanoidRig::ParseJson(const std::string& text)
{
    json doc;
    std::string parseError;
    if (!Serialization::ParseJson(text, doc, parseError))
        return Refuse(std::format("it is not JSON ({}); fix the text at that place", parseError));

    Serialization::JsonFieldReader reader;
    m_Version = 0;
    reader.Read(doc, "version", m_Version);
    if (m_Version > kSchemaVersion)
    {
        Logger::Log::Warning(
            "HumanoidRig '{}' has version {} but engine supports up to {}; reading anyway",
            PathToUtf8(GetPath()), m_Version, kSchemaVersion);
    }

    m_AutoGenerated = false;
    reader.Read(doc, "auto", m_AutoGenerated);

    if (doc.contains("profileRef") && doc["profileRef"].is_string())
    {
        m_ProfileRef = ::GameEngine::GUID(doc["profileRef"].get<std::string>());
    }
    else
    {
        m_ProfileRef = ::GameEngine::GUID();
    }

    m_BoneMap.clear();
    if (doc.contains("boneMap") && doc["boneMap"].is_array())
    {
        m_BoneMap.reserve(doc["boneMap"].size());
        const json& boneMap = doc["boneMap"];
        for (size_t index = 0; index < boneMap.size(); ++index)
        {
            const json& m = boneMap[index];
            const std::string context = std::format("boneMap[{}].", index);
            reader.SetContext(context);
            HumanoidBoneMapping mapping;
            std::string canonical = "None";
            reader.Read(m, "canonical", canonical);
            mapping.Canonical = HumanBoneFromString(canonical);
            reader.Read(m, "sourceBoneName", mapping.SourceBoneName);
            if (m.is_object() && m.contains("sourceBoneOccurrence"))
            {
                // The shared reader converts a negative, fractional, boolean or too large value: refuse each here.
                const json& occurrence = m["sourceBoneOccurrence"];
                if (!occurrence.is_number_unsigned() || occurrence.get<uint64>() > std::numeric_limits<uint32>::max())
                    return Refuse(std::format("{}sourceBoneOccurrence is {}; write a whole number from 0, the bone's count among "
                                              "the bones of its name", context, occurrence.dump()));
                mapping.SourceBoneOccurrence = static_cast<uint32>(occurrence.get<uint64>());
            }
            mapping.CachedSourceIndex = ~0u; // intentionally not persisted
            mapping.RetargetPoseRotation =
                reader.ReadQuaternion(m, "retargetPoseRotation", Mathematics::Quaternion::Identity());
            // An absent handTurn is the stored form of AsWritten; the record and the roll are stored on hand rows only.
            if (m.is_object() && m.contains("handTurn"))
            {
                std::string handTurn;
                reader.Read(m, "handTurn", handTurn);
                if (!HandTurnFromString(handTurn, mapping.HandTurnSource) || mapping.HandTurnSource == HandTurn::AsWritten)
                    return Refuse(std::format("{}handTurn is '{}'; write forearm, fingers or fingersAndThumb, or delete the "
                                              "field to use the row as written", context, handTurn));
                if (mapping.Canonical != HumanBone::LeftHand && mapping.Canonical != HumanBone::RightHand)
                    return Refuse(std::format("{}handTurn is on the {} row; only a hand row stores it: delete the field",
                                              context, canonical));
            }
            const bool hasThumbRoll = m.is_object() && m.contains("handThumbRoll");
            if (hasThumbRoll != (mapping.HandTurnSource == HandTurn::FingersAndThumb))
                return Refuse(std::format("{}handThumbRoll is {} with {}; a row stores it with fingersAndThumb "
                                          "only: delete both fields to use the row as written", context,
                                          hasThumbRoll ? "stored" : "missing",
                                          m.contains("handTurn")
                                              ? std::format("handTurn '{}'",
                                                            kHandTurnNames[static_cast<size_t>(mapping.HandTurnSource)])
                                              : std::string("no handTurn")));
            mapping.HandThumbRoll = reader.ReadQuaternion(m, "handThumbRoll", Mathematics::Quaternion::Identity());
            m_BoneMap.push_back(std::move(mapping));
        }
    }

    m_Chains.clear();
    if (doc.contains("chains") && doc["chains"].is_array())
    {
        m_Chains.reserve(doc["chains"].size());
        const json& chains = doc["chains"];
        for (size_t index = 0; index < chains.size(); ++index)
        {
            const json& c = chains[index];
            const std::string context = std::format("chains[{}].", index);
            reader.SetContext(context);
            HumanoidChain chain;
            std::string kind = "Other";
            std::string start = "None";
            std::string end = "None";
            reader.Read(c, "kind", kind);
            reader.Read(c, "start", start);
            reader.Read(c, "end", end);
            chain.Kind = ChainKindFromString(kind);
            chain.Start = HumanBoneFromString(start);
            chain.End = HumanBoneFromString(end);
            if (c.is_object() && c.contains("includeBones") && c["includeBones"].is_array())
            {
                const json& includeBones = c["includeBones"];
                chain.IncludeBones.reserve(includeBones.size());
                for (size_t bone = 0; bone < includeBones.size(); ++bone)
                {
                    std::string name;
                    reader.ReadValue(includeBones[bone], std::format("includeBones[{}]", bone), name);
                    chain.IncludeBones.push_back(HumanBoneFromString(name));
                }
            }
            m_Chains.push_back(std::move(chain));
        }
    }

    m_TranslationBones.clear();
    if (doc.contains("translationBones") && doc["translationBones"].is_array())
    {
        m_TranslationBones.reserve(doc["translationBones"].size());
        const json& translationBones = doc["translationBones"];
        reader.SetContext("");
        for (size_t bone = 0; bone < translationBones.size(); ++bone)
        {
            std::string name;
            reader.ReadValue(translationBones[bone], std::format("translationBones[{}]", bone), name);
            m_TranslationBones.push_back(HumanBoneFromString(name));
        }
    }
    else
    {
        m_TranslationBones.push_back(HumanBone::Hips);
    }

    m_Proportions = BodyProportions{};
    if (doc.contains("proportions") && doc["proportions"].is_object())
    {
        const auto& p = doc["proportions"];
        reader.SetContext("proportions.");
        m_Proportions.HipHeight = 0.0f;
        m_Proportions.ShoulderWidth = 0.0f;
        m_Proportions.LegLength = 0.0f;
        m_Proportions.ArmLength = 0.0f;
        reader.Read(p, "hipHeight", m_Proportions.HipHeight);
        reader.Read(p, "shoulderWidth", m_Proportions.ShoulderWidth);
        reader.Read(p, "legLength", m_Proportions.LegLength);
        reader.Read(p, "armLength", m_Proportions.ArmLength);
        if (p.contains("perChainLengths") && p["perChainLengths"].is_array())
        {
            const auto& a = p["perChainLengths"];
            const size_t n = std::min(a.size(), m_Proportions.PerChainLengths.size());
            for (size_t i = 0; i < n; ++i)
                reader.ReadValue(a[i], std::format("perChainLengths[{}]", i), m_Proportions.PerChainLengths[i]);
        }
    }

    m_Attachments.clear();
    if (doc.contains("attachments") && doc["attachments"].is_array())
    {
        m_Attachments.reserve(doc["attachments"].size());
        const json& attachments = doc["attachments"];
        for (size_t index = 0; index < attachments.size(); ++index)
        {
            const json& a = attachments[index];
            const std::string context = std::format("attachments[{}].", index);
            reader.SetContext(context);
            AttachmentBone att;
            std::string parentBone = "None";
            std::string mode = "CopyLocal";
            reader.Read(a, "name", att.Name);
            reader.Read(a, "parentBone", parentBone);
            reader.Read(a, "mode", mode);
            att.ParentBone = HumanBoneFromString(parentBone);
            att.LocalOffset = reader.ReadVector3(a, "localOffset", Mathematics::Vector3(0.0f, 0.0f, 0.0f));
            att.Mode = AttachmentPassthroughModeFromString(mode);
            m_Attachments.push_back(std::move(att));
        }
    }
    if (reader.Refused())
        return Refuse(reader.Refusal());

    SetState(AssetState::Loaded);
    return true;
}

bool HumanoidRig::Refuse(std::string_view reason)
{
    Logger::Log::Error("HumanoidRig: '{}' is not loaded: {}", PathToUtf8(GetPath()), reason);
    Unload();
    SetState(AssetState::Failed);
    return false;
}

std::string HumanoidRig::SerializeJson() const
{
    json doc;
    doc["version"] = kSchemaVersion;
    doc["auto"] = m_AutoGenerated;
    doc["profileRef"] = m_ProfileRef.ToString();

    json bm = json::array();
    for (const auto& m : m_BoneMap)
    {
        json e;
        e["canonical"] = HumanBoneToString(m.Canonical);
        e["sourceBoneName"] = m.SourceBoneName;
        // CachedSourceIndex intentionally omitted: it's runtime acceleration.
        e["retargetPoseRotation"] = QuatToJson(m.RetargetPoseRotation);
        if (m.SourceBoneOccurrence != 0)
            e["sourceBoneOccurrence"] = m.SourceBoneOccurrence;
        if (m.HandTurnSource != HandTurn::AsWritten)
            e["handTurn"] = kHandTurnNames[static_cast<size_t>(m.HandTurnSource)];
        if (m.HandTurnSource == HandTurn::FingersAndThumb)
            e["handThumbRoll"] = QuatToJson(m.HandThumbRoll);
        bm.push_back(std::move(e));
    }
    doc["boneMap"] = std::move(bm);

    json cs = json::array();
    for (const auto& c : m_Chains)
    {
        json e;
        e["kind"] = ChainKindToString(c.Kind);
        e["start"] = HumanBoneToString(c.Start);
        e["end"] = HumanBoneToString(c.End);
        json incl = json::array();
        for (auto b : c.IncludeBones)
            incl.push_back(HumanBoneToString(b));
        e["includeBones"] = std::move(incl);
        cs.push_back(std::move(e));
    }
    doc["chains"] = std::move(cs);

    json tb = json::array();
    for (auto b : m_TranslationBones)
        tb.push_back(HumanBoneToString(b));
    doc["translationBones"] = std::move(tb);

    json p;
    p["hipHeight"] = m_Proportions.HipHeight;
    p["shoulderWidth"] = m_Proportions.ShoulderWidth;
    p["legLength"] = m_Proportions.LegLength;
    p["armLength"] = m_Proportions.ArmLength;
    json perChain = json::array();
    for (float v : m_Proportions.PerChainLengths)
        perChain.push_back(v);
    p["perChainLengths"] = std::move(perChain);
    doc["proportions"] = std::move(p);

    json atts = json::array();
    for (const auto& att : m_Attachments)
    {
        json e;
        e["name"] = att.Name;
        e["parentBone"] = HumanBoneToString(att.ParentBone);
        e["localOffset"] = Vec3ToJson(att.LocalOffset);
        e["mode"] = AttachmentPassthroughModeToString(att.Mode);
        atts.push_back(std::move(e));
    }
    doc["attachments"] = std::move(atts);

    return doc.dump(2);
}

} // namespace Animation
} // namespace GameEngine
