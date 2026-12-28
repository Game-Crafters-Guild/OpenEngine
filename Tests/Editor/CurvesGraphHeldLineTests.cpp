// Before the first key and after the last, the curve view draws a flat line, to the view's edges, at the value the
// players sample there.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/ClipSampling.h"
#include "AssetCore/GUID.h"
#include "Panels/CurvesGraphView.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIPrimitive.h"

#include <filesystem>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr float kClipLength = 2.0f;
constexpr float kViewStart = -1.0f;
constexpr float kViewEnd = 3.0f;
constexpr float kFirstKeyTime = 0.5f;
constexpr float kLastKeyTime = 1.0f;

// Two keys at 0.5 and 1 s. The turn is cubic and neither key is unit length, so the players hold another value than the
// key's on both sides: they normalize a cubic turn.
Animation::AnimChannel TwoKeys(Animation::AnimPath path)
{
    Animation::AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = path;
    channel.interp =
        path == Animation::AnimPath::Rotation ? Animation::AnimInterp::CubicSpline : Animation::AnimInterp::Linear;
    for (const float time : {kFirstKeyTime, kLastKeyTime})
    {
        const bool last = time == kLastKeyTime;
        Animation::AnimKeyframe keyframe{};
        keyframe.time = time;
        keyframe.translation[0] = last ? 4.0f : 0.25f;
        keyframe.translation[1] = last ? 5.0f : 2.0f;
        keyframe.translation[2] = last ? 6.0f : 3.0f;
        keyframe.rotation[0] = last ? 0.2f : 0.0f;
        keyframe.rotation[1] = last ? 0.4f : 0.0f;
        keyframe.rotation[2] = last ? 0.1f : 0.3f;
        keyframe.rotation[3] = last ? 0.5f : 0.8f;
        keyframe.scale[0] = last ? 2.0f : 1.0f;
        keyframe.scale[1] = last ? 3.0f : 1.0f;
        keyframe.scale[2] = last ? 0.5f : 1.0f;
        channel.keys.push_back(keyframe);
    }
    return channel;
}

uint32 ComponentCount(Animation::AnimPath path)
{
    return path == Animation::AnimPath::MorphWeight ? 1u : path == Animation::AnimPath::Rotation ? 4u : 3u;
}

// What the players sample at `time`. The view's components of a turn are x, y, z, w.
float Played(const Animation::AnimChannel& channel, uint32 component, float time)
{
    if (channel.path == Animation::AnimPath::MorphWeight)
        return Animation::SampleMorphWeight(channel, time);
    Animation::PoseSampleWorkspace::TRS local{};
    Animation::SampleBoneChannel(channel, time, local);
    if (channel.path == Animation::AnimPath::Translation)
        return local.t[static_cast<int>(component)];
    if (channel.path == Animation::AnimPath::Scale)
        return local.s[static_cast<int>(component)];
    const float turn[4] = {local.r.x, local.r.y, local.r.z, local.r.w};
    return turn[component];
}

} // namespace

TEST(CurvesGraphHeldLine, RunsToTheViewsEdgesAtThePlayedValue)
{
    for (const Animation::AnimPath path : {Animation::AnimPath::Translation, Animation::AnimPath::Rotation,
                                           Animation::AnimPath::Scale, Animation::AnimPath::MorphWeight})
    {
        Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("held.anim"));
        clip.SetChannelsAndDurationForTest({TwoKeys(path)}, kClipLength);
        CurvesGraphView view;
        view.SetClip(&clip);
        view.SetTimeRange(kViewStart, kViewEnd);
        const Animation::AnimChannel& channel = clip.GetChannels()[0];
        for (uint32 component = 0; component < ComponentCount(path); ++component)
        {
            SCOPED_TRACE(testing::Message() << "path " << static_cast<int>(path) << ", component " << component);
            const std::vector<CurvesGraphView::HeldLine> lines = view.GetHeldLinesForTest(0, component);
            ASSERT_EQ(lines.size(), 2u);
            EXPECT_FLOAT_EQ(lines[0].Start, kViewStart);
            EXPECT_FLOAT_EQ(lines[0].End, kFirstKeyTime);
            EXPECT_FLOAT_EQ(lines[1].Start, kLastKeyTime);
            EXPECT_FLOAT_EQ(lines[1].End, kViewEnd);
            for (const CurvesGraphView::HeldLine& line : lines)
            {
                for (const float time : {line.Start, 0.5f * (line.Start + line.End), line.End})
                    EXPECT_NEAR(line.Value, Played(channel, component, time), 1e-6f) << "at " << time << " s";
            }
        }
    }
}

TEST(CurvesGraphHeldLine, StaysInsideAViewThatShowsNoKeyOrNoHold)
{
    Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("held.anim"));
    clip.SetChannelsAndDurationForTest({TwoKeys(Animation::AnimPath::Translation)}, kClipLength);
    CurvesGraphView view;
    view.SetClip(&clip);

    view.SetTimeRange(0.6f, 0.9f);
    EXPECT_TRUE(view.GetHeldLinesForTest(0, 0).empty()) << "between the keys nothing is held";

    view.SetTimeRange(1.5f, 1.75f);
    const std::vector<CurvesGraphView::HeldLine> lines = view.GetHeldLinesForTest(0, 0);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_FLOAT_EQ(lines[0].Start, 1.5f);
    EXPECT_FLOAT_EQ(lines[0].End, 1.75f);
    EXPECT_FLOAT_EQ(lines[0].Value, 4.0f);
}

TEST(CurvesGraphHeldLine, IsDrawnFlatOnBothSidesOfTheKeys)
{
    Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("held.anim"));
    clip.SetChannelsAndDurationForTest({TwoKeys(Animation::AnimPath::Translation)}, kClipLength);
    CurvesGraphView view;
    view.SetClip(&clip);
    view.SetShowGrid(false);
    view.SetTimeRange(kViewStart, kViewEnd);
    view.SetValueRange(0.0f, 5.0f);

    constexpr float kWidth = 400.0f;
    std::vector<UI::UIPrimitive> primitives;
    UI::PrimitiveEmitContext context{primitives, /*ClipIndex=*/0, /*Opacity=*/1.0f};
    view.OnGeneratePrimitives(context, ResolvedStyle{}, 0.0f, 0.0f, kWidth, 200.0f);

    // A line keeps its two ends in UvRect. The held lines are the ones at 40% alpha.
    std::vector<UI::UIPrimitive> held;
    for (const UI::UIPrimitive& primitive : primitives)
        if (UI::GetMode(primitive.ModeAndFlags) == UI::PrimitiveMode::Line && (primitive.FillColor >> 24) == 0x66u)
            held.push_back(primitive);
    ASSERT_EQ(held.size(), 2u);
    EXPECT_NEAR(held[0].UvRect[0], 0.0f, 0.01f);
    EXPECT_NEAR(held[0].UvRect[2], 0.375f * kWidth, 0.01f) << "the first key is at 0.5 s of -1 to 3 s";
    EXPECT_NEAR(held[1].UvRect[0], 0.5f * kWidth, 0.01f) << "the last key is at 1 s of -1 to 3 s";
    EXPECT_NEAR(held[1].UvRect[2], kWidth, 0.01f);
    for (const UI::UIPrimitive& line : held)
        EXPECT_EQ(line.UvRect[1], line.UvRect[3]);
    EXPECT_GT(held[0].UvRect[1], held[1].UvRect[1]) << "0.25 is drawn below 4";
}
