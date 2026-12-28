// The curve view's lattice starts on the line the view draws: each control point at rest holds the drawn value at
// its time, so a drag of zero leaves the curve as it is. Step keys hold, Linear keys follow the line, curved keys
// follow the players' Bezier, for a move and a scale channel; a turn follows the players' own sample.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/ClipSampling.h"
#include "AssetCore/GUID.h"
#include "Mathematics/Interpolation.h"
#include "Panels/CurvesGraphView.h"

#include <filesystem>

using namespace GameEngine;

namespace
{

constexpr uint32 kComponent = 1;
constexpr float kKeyValues[3] = {0.25f, 0.75f, 0.5f};
// The first key leaves steeply, so the curve between the first two keys is not their line.
constexpr float kFirstOutSlope = 2.0f;
constexpr float kHandleWeight = 1.0f / 3.0f;

void SetComponent(Animation::AnimPath path, Animation::AnimKeyframe& keyframe, float value)
{
    if (path == Animation::AnimPath::Translation)
        keyframe.translation[kComponent] = value;
    else if (path == Animation::AnimPath::Rotation)
        keyframe.rotation[kComponent] = value;
    else
        keyframe.scale[kComponent] = value;
}

// Three keys at 0, 1 and 2 s on component 1 of one channel.
Animation::AnimChannel ThreeKeys(Animation::AnimPath path, Animation::AnimInterp interp)
{
    Animation::AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = path;
    channel.interp = interp;
    for (uint32 key = 0; key < 3; ++key)
    {
        Animation::AnimKeyframe keyframe{};
        keyframe.time = static_cast<float>(key);
        keyframe.rotation[3] = 1.0f;
        keyframe.scale[0] = keyframe.scale[1] = keyframe.scale[2] = 1.0f;
        SetComponent(path, keyframe, kKeyValues[key]);
        for (uint32 component = 0; component < 4; ++component)
            keyframe.inWeight[component] = keyframe.outWeight[component] = kHandleWeight;
        channel.keys.push_back(keyframe);
    }
    channel.keys[0].outTangent[kComponent] = kFirstOutSlope;
    return channel;
}

// The value the view draws at `t`, from the keys: the hold of the earlier key for Step, the line for Linear, the
// players' Bezier for curved keys, and at the last key that key's value. A turn shows the players' own sample.
float DrawnValue(const Animation::AnimChannel& channel, float t)
{
    if (channel.path == Animation::AnimPath::Rotation)
    {
        Animation::PoseSampleWorkspace::TRS local{};
        Animation::SampleBoneChannel(channel, t, local);
        return local.r.y; // component 1
    }
    if (t >= 2.0f)
        return kKeyValues[2];
    const size_t first = t < 1.0f ? 0u : 1u;
    const float u = t - static_cast<float>(first);
    const float v0 = kKeyValues[first];
    const float v1 = kKeyValues[first + 1u];
    if (channel.interp == Animation::AnimInterp::Step)
        return v0;
    if (channel.interp == Animation::AnimInterp::Linear)
        return v0 + (v1 - v0) * u;
    const Animation::AnimKeyframe& keyframe0 = channel.keys[first];
    const Animation::AnimKeyframe& keyframe1 = channel.keys[first + 1u];
    return Math::WeightedKeyBezier(v0, keyframe0.outTangent[kComponent], keyframe0.outWeight[kComponent], v1,
                                   keyframe1.inTangent[kComponent], keyframe1.inWeight[kComponent], 1.0f, u);
}

} // namespace

TEST(CurvesGraphLattice, TheRestLatticeSitsOnTheDrawnLine)
{
    for (const Animation::AnimPath path :
         {Animation::AnimPath::Translation, Animation::AnimPath::Rotation, Animation::AnimPath::Scale})
    {
        for (const Animation::AnimInterp interp :
             {Animation::AnimInterp::Step, Animation::AnimInterp::Linear, Animation::AnimInterp::CubicSpline})
        {
            const Animation::AnimChannel channel = ThreeKeys(path, interp);
            Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("lattice.anim"));
            clip.SetChannelsAndDurationForTest({channel}, 2.0f);

            CurvesGraphView view;
            view.SetClip(&clip);
            view.SetSelectedCurve(0, kComponent);
            view.SelectAllVisibleKeys();
            view.SetActiveTool(CurvesGraphView::CurveTool::Lattice);

            const auto& points = view.GetLatticePointsForTest();
            ASSERT_EQ(points.size(), 5u) << "path " << static_cast<int>(path) << ", interp " << static_cast<int>(interp);
            for (const CurvesGraphView::LatticeCP& point : points)
            {
                EXPECT_NEAR(point.Value, DrawnValue(channel, point.Time), 1e-5f)
                    << "path " << static_cast<int>(path) << ", interp " << static_cast<int>(interp) << ", t "
                    << point.Time;
                EXPECT_EQ(point.BaselineValue, point.Value);
            }
        }
    }
}

// A key's own segment interpolation wins over the channel's: a Step channel whose first key draws a line.
TEST(CurvesGraphLattice, AKeysSegmentInterpolationWinsOverTheChannels)
{
    Animation::AnimChannel channel = ThreeKeys(Animation::AnimPath::Translation, Animation::AnimInterp::Step);
    channel.keys[0].hasSegmentInterpOverride = true;
    channel.keys[0].segmentInterp = Animation::AnimInterp::Linear;
    Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("lattice.anim"));
    clip.SetChannelsAndDurationForTest({channel}, 2.0f);
    CurvesGraphView view;
    view.SetClip(&clip);
    view.SetSelectedCurve(0, kComponent);
    view.SelectAllVisibleKeys();
    view.SetActiveTool(CurvesGraphView::CurveTool::Lattice);
    const auto& points = view.GetLatticePointsForTest();
    ASSERT_EQ(points.size(), 5u);
    EXPECT_NEAR(points[1].Value, 0.5f * (kKeyValues[0] + kKeyValues[1]), 1e-5f) << "0.5 s is on the first key's line";
    EXPECT_NEAR(points[3].Value, kKeyValues[1], 1e-5f) << "1.5 s holds the second key";
}
