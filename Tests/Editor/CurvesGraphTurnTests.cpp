// The curve view draws a turn as the players play it. Each drawn component is the component of the players' sample
// (the shorter arc between two Linear keys), also for keys of opposite sign. A key put into the line lands on it and
// keeps the pose.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/ClipSampling.h"
#include "AssetCore/GUID.h"
#include "Panels/CurvesGraphView.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

using namespace GameEngine;

namespace
{

// Every component of a turn around this axis moves.
const glm::vec3 kSlantedAxis = glm::normalize(glm::vec3(0.3f, 0.8f, 0.5f));

// Two Linear keys at 0 and 1 s: a start pose, then the start pose turned by `degrees` around the slanted axis. With
// `otherSign` the end key holds the same pose with every component negated.
Animation::AnimChannel TwoTurnKeys(float degrees, bool otherSign)
{
    const glm::quat start = glm::angleAxis(glm::radians(20.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    const glm::quat turned = glm::angleAxis(glm::radians(degrees), kSlantedAxis) * start;
    const glm::quat end = otherSign ? -turned : turned;
    Animation::AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = Animation::AnimPath::Rotation;
    channel.interp = Animation::AnimInterp::Linear;
    for (const glm::quat& q : {start, end})
    {
        Animation::AnimKeyframe keyframe{};
        keyframe.time = static_cast<float>(channel.keys.size());
        keyframe.rotation[0] = q.x;
        keyframe.rotation[1] = q.y;
        keyframe.rotation[2] = q.z;
        keyframe.rotation[3] = q.w;
        keyframe.scale[0] = keyframe.scale[1] = keyframe.scale[2] = 1.0f;
        channel.keys.push_back(keyframe);
    }
    return channel;
}

glm::quat Played(const Animation::AnimChannel& channel, float time)
{
    Animation::PoseSampleWorkspace::TRS local{};
    Animation::SampleBoneChannel(channel, time, local);
    return local.r;
}

// The view's components 0 to 3 are the key's x, y, z, w.
glm::quat Drawn(const CurvesGraphView& view, float time)
{
    return glm::quat(view.GetShownValueForTest(0, 3, time), view.GetShownValueForTest(0, 0, time),
                     view.GetShownValueForTest(0, 1, time), view.GetShownValueForTest(0, 2, time));
}

// The angle in degrees between the poses of two quaternions. A quaternion and its negation are one pose.
float PoseDegrees(const glm::quat& a, const glm::quat& b)
{
    const float cosHalf = std::min(1.0f, std::abs(glm::dot(glm::normalize(a), glm::normalize(b))));
    return glm::degrees(2.0f * std::acos(cosHalf));
}

void ExpectSameComponents(const glm::quat& actual, const glm::quat& expected, const char* what)
{
    EXPECT_NEAR(actual.x, expected.x, 1e-5f) << what;
    EXPECT_NEAR(actual.y, expected.y, 1e-5f) << what;
    EXPECT_NEAR(actual.z, expected.z, 1e-5f) << what;
    EXPECT_NEAR(actual.w, expected.w, 1e-5f) << what;
}

} // namespace

TEST(CurvesGraphTurn, TheLineAtAThirdIsThePlayedTurn)
{
    for (const float degrees : {90.0f, 120.0f, 170.0f})
    {
        for (const bool otherSign : {false, true})
        {
            const Animation::AnimChannel channel = TwoTurnKeys(degrees, otherSign);
            Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("turn.anim"));
            clip.SetChannelsAndDurationForTest({channel}, 1.0f);
            CurvesGraphView view;
            view.SetClip(&clip);
            for (const float time : {1.0f / 3.0f, 2.0f / 3.0f})
            {
                SCOPED_TRACE(testing::Message() << degrees << " degrees, other sign " << otherSign << ", t " << time);
                ExpectSameComponents(Drawn(view, time), Played(channel, time), "drawn against played");
            }
        }
    }
}

// Keys 2 degrees apart with opposite signs: the players turn 2 degrees, so neighbor points of the line are poses
// a small part of a degree apart. A line through the stored components passes near zero and turns the pose around.
TEST(CurvesGraphTurn, NeighborPointsOfTheLineDoNotJump)
{
    const Animation::AnimChannel channel = TwoTurnKeys(2.0f, true);
    Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("turn.anim"));
    clip.SetChannelsAndDurationForTest({channel}, 1.0f);
    CurvesGraphView view;
    view.SetClip(&clip);
    constexpr int kSteps = 200;
    float largestStep = 0.0f;
    for (int step = 0; step + 1 < kSteps; ++step)
    {
        const float time0 = static_cast<float>(step) / kSteps;
        const float time1 = static_cast<float>(step + 1) / kSteps;
        largestStep = std::max(largestStep, PoseDegrees(Drawn(view, time0), Drawn(view, time1)));
    }
    EXPECT_LT(largestStep, 0.5f);
}

TEST(CurvesGraphTurn, AnInsertedKeyLandsOnTheLineAndKeepsThePose)
{
    const Animation::AnimChannel channel = TwoTurnKeys(120.0f, false);
    Animation::AnimationClip clip(GUID::Generate(), std::filesystem::path("turn.anim"));
    clip.SetChannelsAndDurationForTest({channel}, 1.0f);
    CurvesGraphView view;
    view.SetClip(&clip);

    constexpr float kInsertTime = 1.0f / 3.0f;
    const glm::quat drawnBefore = Drawn(view, kInsertTime);
    const float kPoseTimes[4] = {0.1f, 0.25f, 0.5f, 0.9f};
    glm::quat playedBefore[4];
    for (size_t i = 0; i < 4; ++i)
        playedBefore[i] = Played(channel, kPoseTimes[i]);

    ASSERT_TRUE(clip.AddKeyframe(0, kInsertTime));
    const Animation::AnimChannel& after = clip.GetChannels()[0];
    ASSERT_EQ(after.keys.size(), 3u);
    const Animation::AnimKeyframe& inserted = after.keys[1];
    ExpectSameComponents(glm::quat(inserted.rotation[3], inserted.rotation[0], inserted.rotation[1], inserted.rotation[2]),
                         drawnBefore, "the new key against the line drawn before it");
    for (size_t i = 0; i < 4; ++i)
    {
        SCOPED_TRACE(testing::Message() << "t " << kPoseTimes[i]);
        ExpectSameComponents(Played(after, kPoseTimes[i]), playedBefore[i], "the pose after the insert");
    }
}
