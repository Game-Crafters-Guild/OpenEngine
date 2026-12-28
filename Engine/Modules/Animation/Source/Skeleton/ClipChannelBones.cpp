#include "Animation/Skeleton/ClipChannelBones.h"

#include "Animation/AnimationClip.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cmath>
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

ClipChannelFit FitClipChannels(const SkeletonData& skeleton, const AnimationClip& clip)
{
    // Every channel is tested, not only the body bones: rigs of one family can differ only in finger or face bones.
    ClipChannelFit fit;
    for (const AnimChannel& channel : clip.GetChannels())
    {
        if (channel.path == AnimPath::MorphWeight)
            continue;
        const uint32 bone = skeleton.BoneOfChannel(channel);
        if (bone == UINT32_MAX)
        {
            fit.ChannelsMissing.push_back(&channel);
            continue;
        }
        ++fit.ChannelsPlayed;
        // Only a named channel with a stored bone can find another: the clip was made on another bone order.
        if (channel.targetNameId != 0 && channel.boneIndex != UINT32_MAX && bone != channel.boneIndex)
            fit.OtherBoneOrder = true;
    }
    return fit;
}

namespace
{
// Two people measured on one layout differ by 69 mm at a calf; the test's twin differs by 1/100 at a spine of 1.
constexpr float kSamePlaceTolerance = 1e-3f;

// True when `bone` is `hipsBone` or a bone above it. A file with no skin rests these bones at its first key.
bool CarriesTheTravel(const SkeletonData& skeleton, uint32 bone, uint32 hipsBone)
{
    for (int32 below = hipsBone < skeleton.BoneCount ? static_cast<int32>(hipsBone) : -1; below >= 0;
         below = skeleton.Parent[below])
        if (static_cast<uint32>(below) == bone)
            return true;
    return false;
}
} // namespace

bool HaveSameBonePlaces(const SkeletonData& target, const SkeletonData& source, const AnimationClip& clip,
                        uint32 hipsBone)
{
    const size_t targetPlaces = static_cast<size_t>(target.BoneCount) * 3u;
    if (target.RestTranslation.size() < targetPlaces || target.Parent.size() < target.BoneCount)
        return false;
    float longest = 0.0f;
    for (size_t place = 0; place < targetPlaces; place += 3u)
        longest = std::max(longest, std::sqrt(target.RestTranslation[place] * target.RestTranslation[place] +
                                              target.RestTranslation[place + 1u] * target.RestTranslation[place + 1u] +
                                              target.RestTranslation[place + 2u] * target.RestTranslation[place + 2u]));
    const float tolerance = kSamePlaceTolerance * longest;
    // A bone with channels of two paths is tested twice: the answer is the same.
    for (const AnimChannel& channel : clip.GetChannels())
    {
        if (channel.path == AnimPath::MorphWeight)
            continue;
        const uint32 bone = target.BoneOfChannel(channel);
        if (bone >= target.BoneCount || CarriesTheTravel(target, bone, hipsBone))
            continue;
        const size_t place = static_cast<size_t>(bone) * 3u;
        if (bone >= source.BoneCount || source.RestTranslation.size() < place + 3u)
            return false;
        const float dx = target.RestTranslation[place] - source.RestTranslation[place];
        const float dy = target.RestTranslation[place + 1u] - source.RestTranslation[place + 1u];
        const float dz = target.RestTranslation[place + 2u] - source.RestTranslation[place + 2u];
        if (dx * dx + dy * dy + dz * dz > tolerance * tolerance)
            return false;
    }
    return true;
}

void LogClipChannelBinding(uint32 skeletonId, uint32 clipIndex, const SkeletonData& skeleton, const AnimationClip& clip,
                           const ClipChannelBones& binding)
{
    // Each channel other than a morph weight counts once: applied to its stored bone, applied to the bone of its name
    // at another index, or not applied (no bone).
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    uint32 atStoredBone = 0;
    uint32 movedByName = 0;
    uint32 notApplied = 0;
    std::vector<std::string_view> unmatchedNames;
    for (size_t channelIndex = 0; channelIndex < channels.size() && channelIndex < binding.Bones.size(); ++channelIndex)
    {
        const AnimChannel& channel = channels[channelIndex];
        if (channel.path == AnimPath::MorphWeight)
            continue;
        const uint32 bone = binding.Bones[channelIndex];
        if (bone == UINT32_MAX)
        {
            ++notApplied;
            if (!channel.targetName.empty() && std::ranges::find(unmatchedNames, channel.targetName) == unmatchedNames.end())
                unmatchedNames.push_back(channel.targetName);
            continue;
        }
        if (bone != channel.boneIndex)
            ++movedByName;
        else
            ++atStoredBone;
    }

    const uint32 boneCount = skeleton.BoneCount;
    Logger::Log::Info("AnimationSampling: skeletonBones={} clipChannels={} | atStoredBone={} movedByName={} "
                      "notApplied={} | skeletonId={} clipIndex={}",
                      boneCount, channels.size(), atStoredBone, movedByName, notApplied, skeletonId, clipIndex);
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
