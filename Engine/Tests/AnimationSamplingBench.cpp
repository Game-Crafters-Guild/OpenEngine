// Measures SampleAnimationPose over a crowd on one clip, on a rig of 80 bones and one of 250: a clip bound by bone name
// or by stored bone index before each sample, and a clip bound once (ClipChannelBonesTable). A Release bench, not a
// gate: run it by name with --gtest_also_run_disabled_tests.

#include <gtest/gtest.h>

#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/GUID.h"
#include "Assets/AnimationClip.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipChannelBonesTable.h"
#include "Types/StringId.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Animation;
namespace GERender = GameEngine::Engine::Renderer;

namespace
{

// The two ends of the rig sizes that the sampler serves.
constexpr uint32 kSmallRigBones = 80;
constexpr uint32 kLargeRigBones = 250;
constexpr uint32 kChainBones = 8;
constexpr uint32 kKeys = 31;
constexpr float kClipSeconds = 1.0f;
constexpr uint32 kCharacters = 500;
constexpr uint32 kWarmFrames = 20;
constexpr uint32 kFrames = 200;
// Each character samples the clip at its own phase.
constexpr float kPhaseStepSeconds = 0.013f;
constexpr float kFrameSeconds = 1.0f / 60.0f;
// The bench rig is in no skeleton store: id 0 reads a write stamp of 0.
constexpr uint32 kBenchSkeletonId = 0;
constexpr uint32 kBenchClipIndex = 1;

// A named rig of boneCount bones: a chain of kChainBones, and every other bone the child of a chain bone.
SkeletonData MakeNamedRig(uint32 boneCount)
{
    SkeletonData rig;
    rig.BoneCount = boneCount;
    rig.Parent.resize(boneCount);
    rig.BoneNames.resize(boneCount);
    for (uint32 bone = 0; bone < boneCount; ++bone)
    {
        rig.Parent[bone] = bone == 0 ? -1 : static_cast<int32>(bone < kChainBones ? bone - 1 : bone % kChainBones);
        rig.BoneNames[bone] = "Bone" + std::to_string(bone);
    }
    rig.RestTranslation.assign(boneCount * 3, 0.0f);
    rig.RestRotation.assign(boneCount * 4, 0.0f);
    for (uint32 bone = 0; bone < boneCount; ++bone)
        rig.RestRotation[bone * 4 + 3] = 1.0f;
    rig.RestScale.assign(boneCount * 3, 1.0f);
    rig.ComputeTopologicalSort();
    rig.BuildBoneNameLookup();
    return rig;
}

// kKeys keys over the clip: a turn about z and a rise, so each sample interpolates between two different keys. Both
// depend on the bone, so a channel on the wrong bone changes the pose.
std::vector<AnimKeyframe> MakeKeys(uint32 bone)
{
    std::vector<AnimKeyframe> keys(kKeys);
    for (uint32 key = 0; key < kKeys; ++key)
    {
        const float time = kClipSeconds * static_cast<float>(key) / static_cast<float>(kKeys - 1);
        const float halfAngle = 0.5f * (0.01f * static_cast<float>(bone) + time);
        AnimKeyframe& frame = keys[key];
        frame.time = time;
        frame.translation[1] = 0.01f * static_cast<float>(key + bone);
        frame.rotation[2] = std::sin(halfAngle);
        frame.rotation[3] = std::cos(halfAngle);
        frame.scale[0] = frame.scale[1] = frame.scale[2] = 1.0f;
    }
    return keys;
}

// A rotation and a translation channel per bone. By name: each channel names its bone and stores the index of the
// next bone, so only the name places it. By index: no channel has a name, and the stored index places it.
SharedPtr<AnimationClip> MakeClip(const SkeletonData& rig, bool byName)
{
    const uint32 boneCount = rig.BoneCount;
    std::vector<AnimChannel> channels;
    for (uint32 bone = 0; bone < boneCount; ++bone)
    {
        for (const AnimPath path : {AnimPath::Rotation, AnimPath::Translation})
        {
            AnimChannel channel{};
            channel.boneIndex = byName ? (bone + 1) % boneCount : bone;
            if (byName)
            {
                channel.targetName = rig.BoneNames[bone];
                channel.targetNameId = HashStringId(rig.BoneNames[bone]);
            }
            channel.path = path;
            channel.interp = AnimInterp::Linear;
            channel.keys = MakeKeys(bone);
            channels.push_back(std::move(channel));
        }
    }
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("synthetic://samplingBenchClip"));
    clip->SetChannelsAndDurationForTest(channels, kClipSeconds);
    return clip;
}

struct CrowdFrameTimes
{
    double MedianMs = 0.0;
    double P95Ms = 0.0;
};

// Calls `sample(time, workspace)` for kCharacters characters each frame, kWarmFrames untimed and then kFrames timed
// frames.
template <typename SampleOne>
CrowdFrameTimes SampleCrowd(const SampleOne& sample)
{
    using Clock = std::chrono::steady_clock;
    GERender::PoseSampleWorkspace workspace;
    std::vector<double> frameMs;
    for (uint32 frame = 0; frame < kWarmFrames + kFrames; ++frame)
    {
        const Clock::time_point begin = Clock::now();
        for (uint32 character = 0; character < kCharacters; ++character)
        {
            const float time = std::fmod(static_cast<float>(frame) * kFrameSeconds +
                                             static_cast<float>(character) * kPhaseStepSeconds,
                                         kClipSeconds);
            sample(time, workspace);
        }
        const Clock::time_point end = Clock::now();
        if (frame >= kWarmFrames)
            frameMs.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
    }
    std::sort(frameMs.begin(), frameMs.end());
    return {frameMs[frameMs.size() / 2], frameMs[(frameMs.size() * 95) / 100]};
}

void PrintRow(const char* tag, const SkeletonData& rig, const CrowdFrameTimes& times)
{
    std::printf("[%s] median=%.3fms p95=%.3fms perChar=%.3fus characters=%u bones=%u channels=%u frames=%u\n", tag,
                times.MedianMs, times.P95Ms, 1000.0 * times.MedianMs / kCharacters, kCharacters, rig.BoneCount,
                2 * rig.BoneCount, kFrames);
}

// Binds the clip's channels before each sample.
CrowdFrameTimes SampleCrowdBindingEachSample(const SkeletonData& rig, const AnimationClip& clip)
{
    return SampleCrowd(
        [&rig, &clip](float time, GERender::PoseSampleWorkspace& workspace)
        {
            GERender::SampleAnimationPose(rig, &clip, BindClipChannels(rig, clip).Bones, time, nullptr, nullptr,
                                          workspace);
        });
}

// Asks the table for the clip's bones and samples with them on every call, as a system does.
CrowdFrameTimes SampleCrowdBound(const SkeletonData& rig, const AnimationClip& clip)
{
    GERender::ClipChannelBonesTable table;
    return SampleCrowd(
        [&rig, &clip, &table](float time, GERender::PoseSampleWorkspace& workspace)
        {
            GERender::SampleAnimationPose(rig, &clip, table.GetOrBind(kBenchSkeletonId, kBenchClipIndex, rig, clip).Bones,
                                          time, nullptr, nullptr, workspace);
        });
}

// Checks that both clips and the bound sample drive every bone to the same pose, then prints the by-name row, the
// bound row and the by-index row.
void SampleBothPlacements(uint32 boneCount)
{
    const SkeletonData rig = MakeNamedRig(boneCount);
    const SharedPtr<AnimationClip> byName = MakeClip(rig, /*byName=*/true);
    const SharedPtr<AnimationClip> byIndex = MakeClip(rig, /*byName=*/false);

    // The name, not the stored index, places each named channel, so both poses are equal on every bone.
    GERender::PoseSampleWorkspace byNamePose;
    GERender::PoseSampleWorkspace byIndexPose;
    GERender::SampleAnimationPose(rig, byName.get(), BindClipChannels(rig, *byName).Bones, 0.5f, nullptr, nullptr,
                                  byNamePose);
    GERender::SampleAnimationPose(rig, byIndex.get(), BindClipChannels(rig, *byIndex).Bones, 0.5f, nullptr, nullptr,
                                  byIndexPose);
    GERender::ClipChannelBonesTable table;
    GERender::PoseSampleWorkspace boundPose;
    GERender::SampleAnimationPose(rig, byName.get(), table.GetOrBind(kBenchSkeletonId, kBenchClipIndex, rig, *byName).Bones,
                                  0.5f, nullptr, nullptr, boundPose);
    ASSERT_EQ(boundPose.Pose.size(), boneCount);
    ASSERT_EQ(byNamePose.Pose.size(), boneCount);
    ASSERT_EQ(byIndexPose.Pose.size(), boneCount);
    for (uint32 bone = 0; bone < boneCount; ++bone)
    {
        EXPECT_FLOAT_EQ(byNamePose.Pose[bone].t.y, byIndexPose.Pose[bone].t.y)
            << "bones " << boneCount << " bone " << bone;
        EXPECT_FLOAT_EQ(byNamePose.Pose[bone].r.z, byIndexPose.Pose[bone].r.z)
            << "bones " << boneCount << " bone " << bone;
        EXPECT_EQ(boundPose.Pose[bone].t.y, byNamePose.Pose[bone].t.y) << "bones " << boneCount << " bone " << bone;
        EXPECT_EQ(boundPose.Pose[bone].r.z, byNamePose.Pose[bone].r.z) << "bones " << boneCount << " bone " << bone;
    }

    PrintRow("SAMPLE-BY-NAME", rig, SampleCrowdBindingEachSample(rig, *byName));
    PrintRow("SAMPLE-BOUND", rig, SampleCrowdBound(rig, *byName));
    PrintRow("SAMPLE-BY-INDEX", rig, SampleCrowdBindingEachSample(rig, *byIndex));
}

} // namespace

// Manual measurement only; run it by name with --gtest_also_run_disabled_tests.
TEST(AnimationSamplingBench, DISABLED_CrowdSampleMillisecondsByNameAndByIndex)
{
    SampleBothPlacements(kSmallRigBones);
    SampleBothPlacements(kLargeRigBones);
}
