#include "Panels/Animation/KeyDrag.h"

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <random>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Animation;
using Editor::DraggedKey;
using Editor::KeyDrag;

namespace
{
constexpr float kFps = 30.0f;

// A move with a key on each of `count` frames. The value of a key is its number.
void MakeDenseClip(AnimationClip& clip, int count)
{
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    for (int number = 0; number < count; ++number)
    {
        AnimKeyframe key{};
        key.time = static_cast<float>(number) / kFps;
        key.translation[0] = static_cast<float>(number);
        channel.keys.push_back(key);
    }
    clip.SetChannelsAndDurationForTest({channel}, 2.0f);
}

float TimeOfValue(const AnimationClip& clip, float value)
{
    for (const AnimKeyframe& key : clip.GetChannels()[0].keys)
        if (key.translation[0] == value)
            return key.time;
    return -1.0f;
}
} // namespace

// A snapped drag that makes a region of keys shorter and longer again puts many keys on one frame for a moment. Each key
// keeps its value at each move, and at the time of the press the clip is as before.
TEST(KeyDragTests, KeysThatMeetInADragStayTheSameKeys)
{
    constexpr int kKeys = 31;
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://KeyDragTest"));
    MakeDenseClip(clip, kKeys);
    const std::vector<AnimKeyframe> start = clip.GetChannels()[0].keys;
    std::vector<DraggedKey> keys;
    for (const AnimKeyframe& key : start)
        keys.push_back({0, keys.size(), key.time, std::nullopt});

    std::mt19937 random(329u);
    std::uniform_real_distribution<float> anyScale(0.0f, 2.0f);
    KeyDrag drag;
    for (int move = 0; move < 50; ++move)
    {
        const float scale = anyScale(random);
        std::vector<DraggedKey> moved = keys;
        for (DraggedKey& key : moved)
            key.Time = std::round(key.Time * scale * kFps) / kFps;
        drag.Apply(clip, 0u, moved);
        ASSERT_EQ(clip.GetChannels()[0].keys.size(), start.size());
        for (const DraggedKey& key : moved)
            ASSERT_FLOAT_EQ(TimeOfValue(clip, static_cast<float>(key.Index)), key.Time) << "key " << key.Index;
    }

    drag.Restore(clip);
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.0f);
    for (std::size_t index = 0; index < start.size(); ++index)
    {
        EXPECT_FLOAT_EQ(clip.GetChannels()[0].keys[index].time, start[index].time);
        EXPECT_FLOAT_EQ(clip.GetChannels()[0].keys[index].translation[0], start[index].translation[0]);
    }
}

// A key of a drag that ends at the time of another key stands before it and both stay, so a search by time finds the dragged
// key. A key right beside another one is found by its own time.
TEST(KeyDragTests, ADraggedKeyIsFoundAgainAtTheTimeOfAnotherKey)
{
    for (const std::size_t dragged : {std::size_t{0}, std::size_t{2}})
    {
        SCOPED_TRACE(dragged);
        AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://KeyMeetTest"));
        MakeDenseClip(clip, 3);
        const float met = clip.GetChannels()[0].keys[1].time;
        KeyDrag drag;
        const DraggedKey atTheSameTime{0, dragged, met, 9.0f};
        drag.Apply(clip, 0u, {&atTheSameTime, 1u});
        const std::optional<DraggedKey> found = Editor::FindKeyToDrag(clip, 0, met);
        ASSERT_TRUE(found);
        EXPECT_FLOAT_EQ(clip.GetChannels()[0].keys[found->Index].translation[0], 9.0f);
        EXPECT_FLOAT_EQ(clip.GetChannels()[0].keys[found->Index + 1u].translation[0], 1.0f);

        const DraggedKey beside{0, dragged, met + 5e-6f, 9.0f};
        drag.Apply(clip, 0u, {&beside, 1u});
        const std::optional<DraggedKey> own = Editor::FindKeyToDrag(clip, 0, beside.Time);
        ASSERT_TRUE(own);
        EXPECT_FLOAT_EQ(clip.GetChannels()[0].keys[own->Index].translation[0], 9.0f);
    }
}

// Each move of a drag counts from its start: a key that went past the end of a clip which holds its last pose, and came back,
// leaves the end where it was.
TEST(KeyDragTests, ADragPastTheEndAndBackKeepsTheHeldPose)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://KeyHoldTest"));
    MakeDenseClip(clip, 3);
    KeyDrag drag;
    for (const auto& [time, end] : {std::pair{2.5f, 2.5f}, std::pair{1.0f, 2.0f}, std::pair{2.0f, 2.0f}, std::pair{0.5f, 2.0f}})
    {
        const DraggedKey last{0, 2u, time, std::nullopt};
        drag.Apply(clip, 0u, {&last, 1u});
        EXPECT_FLOAT_EQ(clip.GetDuration(), end) << "the key is at " << time;
    }
}

// A selection of two keys at one time names both of them.
TEST(KeyDragTests, TwoSelectedKeysAtOneTimeAreTwoKeys)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://KeyPairTest"));
    MakeDenseClip(clip, 3);
    std::vector<AnimKeyframe> keys = clip.GetChannels()[0].keys;
    keys[1].time = 0.0f;
    ASSERT_TRUE(clip.SetChannelKeys(0u, keys));

    std::vector<DraggedKey> taken;
    for (int time = 0; time < 3; ++time)
        if (const std::optional<DraggedKey> key = Editor::FindKeyToDrag(clip, 0, 0.0f, taken))
            taken.push_back(*key);
    ASSERT_EQ(taken.size(), 3u);
    EXPECT_EQ(taken[0].Index, 0u);
    EXPECT_EQ(taken[1].Index, 1u);
    EXPECT_EQ(taken[2].Index, 1u);
}
