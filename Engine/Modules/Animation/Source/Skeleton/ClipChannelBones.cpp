#include "Animation/Skeleton/ClipChannelBones.h"

#include "Animation/AnimationClip.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <span>
#include <string_view>

namespace GameEngine { namespace Animation {

namespace {

constexpr uint32 kLoggedHeadNames = 6;       // the first names of the skeleton and of the clip that a bind logs
constexpr size_t kLoggedUnmatchedNames = 30; // the most unmatched clip names that a bind logs

} // namespace

ClipChannelBones BindClipChannels(const SkeletonData& skeleton, const AnimationClip& clip)
{
    ClipChannelBones binding;
    // Read before the names: a write during the build leaves an old stamp, so the next ask binds again.
    binding.ClipStamp = clip.GetChannelsStamp();
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    binding.Bones.assign(channels.size(), UINT32_MAX);
    for (size_t channelIndex = 0; channelIndex < channels.size(); ++channelIndex)
    {
        const AnimChannel& channel = channels[channelIndex];
        if (channel.path != AnimPath::MorphWeight)
            binding.Bones[channelIndex] = skeleton.BoneOfChannel(channel);
    }
    return binding;
}

void LogClipChannelBinding(uint32 skeletonId, uint32 clipIndex, const SkeletonData& skeleton, const AnimationClip& clip,
                           const ClipChannelBones& binding)
{
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    uint32 resolvedByName = 0;
    uint32 dropped = 0;
    std::vector<std::string_view> unmatchedNames;
    for (size_t channelIndex = 0; channelIndex < channels.size() && channelIndex < binding.Bones.size(); ++channelIndex)
    {
        const AnimChannel& channel = channels[channelIndex];
        if (channel.path == AnimPath::MorphWeight)
            continue;
        const uint32 bone = binding.Bones[channelIndex];
        if (bone == UINT32_MAX)
        {
            ++dropped;
            if (!channel.targetName.empty() && std::ranges::find(unmatchedNames, channel.targetName) == unmatchedNames.end())
                unmatchedNames.push_back(channel.targetName);
            continue;
        }
        if (bone != channel.boneIndex)
            ++resolvedByName;
    }

    const uint32 boneCount = skeleton.BoneCount;
    Logger::Log::Info("AnimationSampling: skeletonBones={} clipChannels={} | resolvedByName={} dropped={} | "
                      "skeletonId={} clipIndex={}",
                      boneCount, channels.size(), resolvedByName, dropped, skeletonId, clipIndex);
    std::vector<std::string_view> skeletonHead;
    for (uint32 i = 0; i < std::min(boneCount, kLoggedHeadNames); ++i)
        if (i < skeleton.BoneNames.size() && !skeleton.BoneNames[i].empty())
            skeletonHead.push_back(skeleton.BoneNames[i]);
    std::vector<std::string_view> clipHead;
    for (size_t i = 0; i < std::min<size_t>(channels.size(), kLoggedHeadNames); ++i)
        if (!channels[i].targetName.empty())
            clipHead.push_back(channels[i].targetName);
    Logger::Log::Info("AnimationSampling: skel head=[{}] | clip head=[{}]", Join(skeletonHead, ", "),
                      Join(clipHead, ", "));
    if (!unmatchedNames.empty())
    {
        const size_t shown = std::min(unmatchedNames.size(), kLoggedUnmatchedNames);
        Logger::Log::Info("AnimationSampling: unmatched clip bones (first {} of {}): [{}]", kLoggedUnmatchedNames,
                          unmatchedNames.size(), Join(std::span(unmatchedNames).first(shown), ", "));
    }
}

}} // namespace GameEngine::Animation
