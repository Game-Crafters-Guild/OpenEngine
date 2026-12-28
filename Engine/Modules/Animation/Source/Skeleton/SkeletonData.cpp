#include "Animation/Skeleton/SkeletonData.h"

#include "Animation/AnimationClip.h"
#include "Animation/Humanoid/HumanoidNameMatcher.h"
#include "Logger/Logger.h"
#include "Types/NearestName.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringId.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <format>
#include <queue>
#include <span>
#include <vector>

namespace GameEngine { namespace Animation {

#if GE_DEBUG_INSTRUMENTATION
namespace {
thread_local uint64 t_NameLookups = 0;
}

uint64 SkeletonData::NameLookupsOnThisThread()
{
    return t_NameLookups;
}
#endif

namespace
{

// A key longer than kMaxBoneKeyBytes keeps this many bytes, then '~' and eight hex digits of its hash.
constexpr size_t kBoundedKeyPrefixBytes = 54;
constexpr size_t kKeyHashDigits = 8;
static_assert(kBoundedKeyPrefixBytes + 1 + kKeyHashDigits == SkeletonData::kMaxBoneKeyBytes);

// The import line names this many derived keys, then counts the rest.
constexpr size_t kListedDerivedKeys = 8;

// `key` cut to kMaxBoneKeyBytes. The hash of the whole key keeps two long keys with one start apart.
std::string BoundKey(std::string key)
{
    if (key.size() <= SkeletonData::kMaxBoneKeyBytes)
        return key;
    const uint32 hash = static_cast<uint32>(HashStringId(key));
    return std::format("{}~{:0{}x}", Utf8Prefix(key, kBoundedKeyPrefixBytes), hash, kKeyHashDigits);
}

// The authored name of `bone`, empty when the bone has none.
std::string_view NameOfBone(const std::vector<std::string>& names, uint32 bone)
{
    return bone < names.size() ? std::string_view(names[bone]) : std::string_view();
}

// The derived key of a bone before the cut and the collision rule: the n-th use of a name takes "#n", an
// unnamed bone takes "Node#<index>", and the first use of a name too long to keep is the name itself.
std::string DerivedKeyOf(std::string_view name, uint32 bone, uint32 use)
{
    if (name.empty())
        return std::format("Node#{}", bone);
    return use == 1 ? std::string(name) : std::format("{}#{}", name, use);
}

// `key` without a last `mark` and the digits after it ("hand_r#2" with '#' gives "hand_r"); `key` when it does not end so.
std::string_view WithoutNumberedSuffix(std::string_view key, char mark)
{
    const size_t markAt = key.rfind(mark);
    if (markAt == std::string_view::npos || !ParseUnsigned(key.substr(markAt + 1)))
        return key;
    return key.substr(0, markAt);
}

// The name part of a bone key: the key without the "@<bone>" steps of a collision and the "#<use>" of a repeated name
// (BuildBoneKeys). A typed key that is no derived key comes back as it is.
std::string_view NamePartOfKey(std::string_view key)
{
    std::string_view name = key;
    while (WithoutNumberedSuffix(name, '@').size() < name.size())
        name = WithoutNumberedSuffix(name, '@');
    return WithoutNumberedSuffix(name, '#');
}

} // namespace

void SkeletonData::BuildBoneKeys()
{
    BoneKeys.assign(BoneCount, std::string());
    m_BoneKeyLookup.clear();
    m_BoneKeyLookup.reserve(BoneCount);
    // First pass: the first use of each name that fits is its own key. These keys differ, so none collides.
    FastHashMap<StringId, uint32> nameUses;
    std::vector<uint32> useOfBone(BoneCount, 0u);
    for (uint32 bone = 0; bone < BoneCount; ++bone)
    {
        const std::string_view name = NameOfBone(BoneNames, bone);
        if (name.empty())
            continue;
        useOfBone[bone] = ++nameUses[HashStringId(name)];
        if (useOfBone[bone] != 1 || name.size() > kMaxBoneKeyBytes)
            continue;
        BoneKeys[bone] = std::string(name);
        m_BoneKeyLookup.emplace(HashStringId(name), bone);
    }

    // Second pass: every other bone takes a derived key that steps past each key given before it.
    std::vector<std::string> derivedKeys;
    for (uint32 bone = 0; bone < BoneCount; ++bone)
    {
        if (!BoneKeys[bone].empty())
            continue;
        const std::string_view name = NameOfBone(BoneNames, bone);
        // The key of a long unique name and of the importer's own root does not move when nodes are added,
        // removed or reordered, so the log omits them.
        bool movesWithNodes = bone != ImporterRootBone && (name.empty() || useOfBone[bone] != 1);
        std::string key = BoundKey(DerivedKeyOf(name, bone, useOfBone[bone]));
        while (m_BoneKeyLookup.contains(HashStringId(key)))
        {
            key = BoundKey(std::format("{}@{}", key, bone));
            movesWithNodes = true;
        }
        if (movesWithNodes)
            derivedKeys.push_back(key);
        m_BoneKeyLookup.emplace(HashStringId(key), bone);
        BoneKeys[bone] = std::move(key);
    }

    if (derivedKeys.empty() || SourceModelPath.empty())
        return;
    const size_t listed = std::min(derivedKeys.size(), kListedDerivedKeys);
    std::string list = "'" + Join(std::span(derivedKeys).first(listed), "', '") + "'";
    if (derivedKeys.size() > listed)
        list += std::format(" and {} more", derivedKeys.size() - listed);
    const bool single = derivedKeys.size() == 1;
    Logger::Log::Info("Model '{}': {} {} no unique name. Sockets select {} as {}. A key of this kind can change when a "
                      "new export adds, removes, renames or reorders nodes, and a socket on it then follows another "
                      "bone or finds none. Give the nodes unique names in the source file, so a selection survives a "
                      "re-import that adds, removes, renames or reorders nodes.",
                      PathToUtf8(SourceModelPath.stem()), FormatCount(derivedKeys.size(), "node", "nodes"),
                      single ? "has" : "have", single ? "it" : "them", list);
}

uint32 SkeletonData::FindBoneByKey(std::string_view key) const
{
    const auto bone = m_BoneKeyLookup.find(HashStringId(key));
    if (bone == m_BoneKeyLookup.end() || bone->second >= BoneKeys.size() || BoneKeys[bone->second] != key)
        return UINT32_MAX;
    return bone->second;
}

std::vector<std::string> SkeletonData::FindClosestBoneKeys(std::string_view key) const
{
    using NameSide = HumanoidNameMatcher::NameSide;
    const NameSide keySide = HumanoidNameMatcher::SideOf(NamePartOfKey(key));
    std::vector<std::string_view> caseOnly;
    std::vector<std::string_view> sameSide;
    for (size_t bone = 0; bone < BoneKeys.size(); ++bone)
    {
        const std::string_view candidate = BoneKeys[bone];
        if (EqualsIgnoreCase(key, candidate))
            caseOnly.push_back(candidate);
        if (caseOnly.empty() && LevenshteinCapped(key, candidate, kNearestNameMaxDistance) <= kNearestNameMaxDistance)
        {
            // The name in the file states the side of a derived key ("hand_r#2").
            const std::string_view name = bone < BoneNames.size() ? std::string_view(BoneNames[bone]) : candidate;
            const NameSide side = HumanoidNameMatcher::SideOf(name);
            if (keySide == NameSide::None || side == NameSide::None || side == keySide)
                sameSide.push_back(candidate);
        }
    }
    if (!caseOnly.empty())
        return NearestNames(key, caseOnly, key.size());
    return NearestNames(key, sameSide);
}

void SkeletonData::BuildBoneNameLookup()
{
    BoneNameIds.assign(BoneCount, 0u);
    for (uint32 i = 0; i < BoneCount && i < BoneNames.size(); ++i)
    {
        if (!BoneNames[i].empty())
            BoneNameIds[i] = HashStringId(BoneNames[i]);
    }

    BoneNameLookup.clear();
    BoneNameLookup.reserve(BoneCount);
    for (uint32 i = 0; i < BoneCount && i < BoneNameIds.size(); ++i)
    {
        // A name that two bones share keeps its first bone: try_emplace does not replace an entry.
        const StringId id = BoneNameIds[i];
        if (id != 0)
            BoneNameLookup.try_emplace(id, i);
    }
    BuildBoneKeys();
}

uint32 SkeletonData::ResolveBoneIndex(StringId nameId, uint32 fallbackIndex) const
{
    if (nameId == 0)
        return fallbackIndex;
#if GE_DEBUG_INSTRUMENTATION
    ++t_NameLookups;
#endif
    const auto bone = BoneNameLookup.find(nameId);
    return bone != BoneNameLookup.end() ? bone->second : fallbackIndex;
}

uint32 SkeletonData::BoneOfChannel(const AnimChannel& channel) const
{
    const bool storedIsBone = channel.boneIndex < BoneCount;
    if (channel.targetNameId == 0 || BoneNameLookup.empty())
        return storedIsBone ? channel.boneIndex : UINT32_MAX;
    // The stored bone wins when it has the channel's name, so a name that two bones share drives the clip's own bone.
    if (storedIsBone && channel.boneIndex < BoneNameIds.size() && BoneNameIds[channel.boneIndex] == channel.targetNameId)
        return channel.boneIndex;
    return ResolveBoneIndex(channel.targetNameId, UINT32_MAX);
}

uint32 SkeletonData::JointClosureLevelCount() const
{
    return JointClosureLevelOffsets.empty() ? 0u : static_cast<uint32>(JointClosureLevelOffsets.size() - 1);
}

void SkeletonData::ComputeTopologicalSort()
{
    TopologicalOrder.clear();
    JointClosure.clear();
    JointClosureLevelOffsets.assign(1, 0u);
    if (BoneCount == 0)
        return;

    // Build children lists for BFS.
    std::vector<std::vector<uint32>> children(BoneCount);
    std::queue<uint32> frontier;
    for (uint32 i = 0; i < BoneCount; ++i)
    {
        const int32 p = (i < Parent.size()) ? Parent[i] : -1;
        if (p >= 0 && static_cast<uint32>(p) < BoneCount)
            children[static_cast<uint32>(p)].push_back(i);
        else
            frontier.push(i); // root bone
    }

    // Mark every joint and its ancestors; the walk up a chain stops at the
    // first bone already marked.
    const bool hasJointTable = SkinJointCount > 0 && JointNodes.size() == SkinJointCount;
    std::vector<uint8> inClosure(BoneCount, hasJointTable ? uint8{0} : uint8{1});
    if (hasJointTable)
    {
        for (uint32 bone : JointNodes)
        {
            while (bone < BoneCount && inClosure[bone] == 0u)
            {
                inClosure[bone] = 1u;
                const int32 parent = (bone < Parent.size()) ? Parent[bone] : -1;
                bone = (parent >= 0) ? static_cast<uint32>(parent) : BoneCount;
            }
        }
    }

    TopologicalOrder.reserve(BoneCount);
    while (!frontier.empty())
    {
        const size_t levelSize = frontier.size();
        for (size_t n = 0; n < levelSize; ++n)
        {
            uint32 bone = frontier.front();
            frontier.pop();
            TopologicalOrder.push_back(bone);
            if (inClosure[bone] != 0u)
                JointClosure.push_back(bone);
            for (uint32 child : children[bone])
                frontier.push(child);
        }
        // A closure bone's parent is a closure bone one level up, so the
        // closure fills the first levels of the hierarchy without a gap.
        if (JointClosure.size() > JointClosureLevelOffsets.back())
            JointClosureLevelOffsets.push_back(static_cast<uint32>(JointClosure.size()));
    }
}

}} // namespace GameEngine::Animation
