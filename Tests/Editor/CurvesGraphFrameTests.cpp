// Frame All holds every value the curve view draws: a turn's arc between its keys and a curve's overshoot past its
// keys. Each test compares against the drawn line sampled densely.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "AssetCore/GUID.h"
#include "Panels/CurvesGraphView.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

using namespace GameEngine;

namespace
{

constexpr int kSamples = 2000;
// The view draws a curved key's segment in 64 pieces and the frame holds their ends. The curved turn below bends
// past them by 1e-4 at most.
constexpr float kPieceGap = 2e-4f;
// Frame and samples read the same line at different points in float.
constexpr float kRoundOff = 1e-6f;

Animation::AnimKeyframe MakeKey(float time, const glm::quat& rotation)
{
    Animation::AnimKeyframe keyframe{};
    keyframe.time = time;
    keyframe.rotation[0] = rotation.x;
    keyframe.rotation[1] = rotation.y;
    keyframe.rotation[2] = rotation.z;
    keyframe.rotation[3] = rotation.w;
    keyframe.scale[0] = keyframe.scale[1] = keyframe.scale[2] = 1.0f;
    for (int i = 0; i < 4; ++i)
        keyframe.inWeight[i] = keyframe.outWeight[i] = 1.0f / 3.0f;
    return keyframe;
}

// A turn of 170 degrees from -85 to +85 degrees around one axis: w is cos(42.5 degrees) at both keys and 1 halfway.
Animation::AnimChannel WideTurn(Animation::AnimInterp interp)
{
    const glm::vec3 axis = glm::normalize(glm::vec3(0.3f, 0.8f, 0.5f));
    Animation::AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = Animation::AnimPath::Rotation;
    channel.interp = interp;
    channel.keys.push_back(MakeKey(0.0f, glm::angleAxis(glm::radians(-85.0f), axis)));
    channel.keys.push_back(MakeKey(1.0f, glm::angleAxis(glm::radians(85.0f), axis)));
    return channel;
}

struct ValueRange
{
    float Min = std::numeric_limits<float>::infinity();
    float Max = -std::numeric_limits<float>::infinity();
};

// The values the view draws for one component, sampled densely from the first key to the last, and the line's end
// just before the last key. The channel has two keys.
ValueRange SampledRange(const CurvesGraphView& view, const Animation::AnimChannel& channel, uint32 component)
{
    ValueRange range;
    const float start = channel.keys.front().time;
    const float end = channel.keys.back().time;
    for (int i = 0; i <= kSamples + 1; ++i)
    {
        const float time = i <= kSamples ? start + (end - start) * i / kSamples : std::nextafter(end, start);
        const float value = view.GetShownValueForTest(0, component, time);
        range.Min = std::min(range.Min, value);
        range.Max = std::max(range.Max, value);
    }
    return range;
}

ValueRange FramedRange(const Animation::AnimChannel& channel, uint32 component)
{
    ValueRange range;
    CurvesGraphView::ExtendToShownValues(channel, component, range.Min, range.Max);
    return range;
}

uint32 ComponentCount(const Animation::AnimChannel& channel)
{
    return channel.path == Animation::AnimPath::Rotation ? 4u : 3u;
}

// The framed range of each component holds the sampled line, and is no wider than the line and its keys.
void ExpectFramedIsDrawn(const Animation::AnimChannel& channel)
{
    Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("frame.anim"));
    clip.SetChannelsAndDurationForTest({channel}, channel.keys.back().time);
    CurvesGraphView view;
    view.SetClip(&clip);
    for (uint32 component = 0; component < ComponentCount(channel); ++component)
    {
        SCOPED_TRACE(testing::Message() << "component " << component);
        const ValueRange sampled = SampledRange(view, channel, component);
        const ValueRange framed = FramedRange(channel, component);
        EXPECT_LE(framed.Min, sampled.Min + kPieceGap);
        EXPECT_GE(framed.Max, sampled.Max - kPieceGap);
        EXPECT_GE(framed.Min, sampled.Min - kRoundOff);
        EXPECT_LE(framed.Max, sampled.Max + kRoundOff);
    }
}

} // namespace

TEST(CurvesGraphFrame, AWideTurnLiesInsideTheFrame)
{
    const Animation::AnimChannel channel = WideTurn(Animation::AnimInterp::Linear);
    ExpectFramedIsDrawn(channel);
    EXPECT_NEAR(FramedRange(channel, 3u).Max, 1.0f, 1e-5f);

    Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("turn.anim"));
    clip.SetChannelsAndDurationForTest({channel}, 1.0f);
    CurvesGraphView view;
    view.SetClip(&clip);
    view.SetShowAllComponents(true);
    view.SetVisibleChannels({0});
    float frameMin = 0.0f;
    float frameMax = 0.0f;
    view.GetValueRange(frameMin, frameMax);
    for (uint32 component = 0; component < 4u; ++component)
    {
        const ValueRange sampled = SampledRange(view, channel, component);
        EXPECT_GE(sampled.Min, frameMin) << "component " << component;
        EXPECT_LE(sampled.Max, frameMax) << "component " << component;
    }
}

// Keys of opposite sign: the players' line ends at the negated end key, away from the key itself.
TEST(CurvesGraphFrame, ATurnToAKeyOfOppositeSignLiesInsideTheFrame)
{
    Animation::AnimChannel channel = WideTurn(Animation::AnimInterp::Linear);
    const glm::quat start = glm::angleAxis(glm::radians(20.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    for (Animation::AnimKeyframe& keyframe : channel.keys)
    {
        const glm::quat turned =
            glm::quat(keyframe.rotation[3], keyframe.rotation[0], keyframe.rotation[1], keyframe.rotation[2]) * start;
        keyframe = MakeKey(keyframe.time, keyframe.time > 0.0f ? -turned : turned);
    }
    ExpectFramedIsDrawn(channel);
}

// Curved keys with tangents: the players draw the normalized Bezier of the four components.
TEST(CurvesGraphFrame, ACurvedTurnLiesInsideTheFrame)
{
    Animation::AnimChannel channel = WideTurn(Animation::AnimInterp::CubicSpline);
    channel.keys[0].outTangent[0] = 1.5f;
    channel.keys[0].outTangent[3] = -0.8f;
    channel.keys[1].inTangent[1] = 2.0f;
    channel.keys[1].inTangent[2] = -1.2f;
    ExpectFramedIsDrawn(channel);
}

// A curved move whose tangents carry the line past both keys: up past the end key in x, down past the start key in y.
TEST(CurvesGraphFrame, ACurveThatOvershootsItsKeysLiesInsideTheFrame)
{
    Animation::AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = Animation::AnimPath::Translation;
    channel.interp = Animation::AnimInterp::CubicSpline;
    for (const float time : {0.0f, 1.0f})
    {
        Animation::AnimKeyframe keyframe = MakeKey(time, glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        keyframe.translation[0] = time;
        keyframe.translation[1] = time;
        keyframe.translation[2] = time;
        channel.keys.push_back(keyframe);
    }
    channel.keys[1].inTangent[0] = -6.0f;
    channel.keys[0].outTangent[1] = -6.0f;
    ExpectFramedIsDrawn(channel);
    EXPECT_GT(FramedRange(channel, 0u).Max, 1.5f);
    EXPECT_LT(FramedRange(channel, 1u).Min, -0.5f);
}

// The frame of a Linear move is its keys' range, to the bit.
TEST(CurvesGraphFrame, ALinearMoveFramesItsKeys)
{
    Animation::AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = Animation::AnimPath::Translation;
    channel.interp = Animation::AnimInterp::Linear;
    const float values[3] = {0.3f, -1.2f, 0.7f};
    for (int i = 0; i < 3; ++i)
    {
        Animation::AnimKeyframe keyframe = MakeKey(static_cast<float>(i), glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        keyframe.translation[0] = values[i];
        channel.keys.push_back(keyframe);
    }
    const ValueRange framed = FramedRange(channel, 0u);
    EXPECT_EQ(framed.Min, -1.2f);
    EXPECT_EQ(framed.Max, 0.7f);
}

// A morph weight has one curve: it is framed whichever component is selected.
TEST(CurvesGraphFrame, AMorphWeightIsFramedWhicheverComponentIsSelected)
{
    Animation::AnimChannel channel{};
    channel.path = Animation::AnimPath::MorphWeight;
    channel.interp = Animation::AnimInterp::Linear;
    const float weights[2] = {0.2f, 0.8f};
    for (int i = 0; i < 2; ++i)
    {
        Animation::AnimKeyframe keyframe = MakeKey(static_cast<float>(i), glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        keyframe.translation[0] = weights[i];
        channel.keys.push_back(keyframe);
    }
    for (uint32 component = 0; component < 3u; ++component)
    {
        const ValueRange framed = FramedRange(channel, component);
        EXPECT_EQ(framed.Min, 0.2f) << "component " << component;
        EXPECT_EQ(framed.Max, 0.8f) << "component " << component;
    }
}
