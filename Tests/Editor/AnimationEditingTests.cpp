#include "Panels/Animation/TimelineTransport.h"
#include "Panels/Animation/CurveDisplayScope.h"
#include "Panels/Animation/CurveReduction.h"

#include <gtest/gtest.h>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <limits>

using namespace GameEngine;

TEST(AnimationTransport, RetainsOvershootAndMultipleLoopsInBothDirections)
{
    TimelineState state;
    state.rangeStart = 2.0f; state.rangeEnd = 3.0f;
    state.currentTime = 2.75f; state.playing = true;
    EXPECT_DOUBLE_EQ(AdvanceTimeline(state, 2.5), 2.5);
    EXPECT_FLOAT_EQ(state.currentTime, 2.25f);
    state.reverse = true;
    AdvanceTimeline(state, 3.5);
    EXPECT_FLOAT_EQ(state.currentTime, 2.75f);
    EXPECT_TRUE(state.playing);
}

TEST(AnimationTransport, NonLoopingPlaybackStopsAtEndpointsWithoutExtraScroll)
{
    TimelineState state;
    state.rangeStart = 2; state.rangeEnd = 3; state.currentTime = 2.75f;
    state.playing = true; state.loop = false;
    EXPECT_DOUBLE_EQ(AdvanceTimeline(state, 5), 0.25);
    EXPECT_FLOAT_EQ(state.currentTime, 3);
    EXPECT_FALSE(state.playing);
    state.playing = true; state.reverse = true;
    EXPECT_DOUBLE_EQ(AdvanceTimeline(state, 1), -1);
    EXPECT_FLOAT_EQ(state.currentTime, 2);
    EXPECT_FALSE(state.playing);
}

TEST(AnimationTransport, ExactLoopEndpointsRemainVisibleThenWrap)
{
    TimelineState state;
    state.rangeEnd = 1; state.currentTime = 0.75f; state.playing = true;
    AdvanceTimeline(state, 0.25);
    EXPECT_FLOAT_EQ(state.currentTime, 1);
    AdvanceTimeline(state, 0.25);
    EXPECT_FLOAT_EQ(state.currentTime, 0.25f);
    state.reverse = true;
    AdvanceTimeline(state, 0.25);
    EXPECT_FLOAT_EQ(state.currentTime, 0);
    AdvanceTimeline(state, 0.25);
    EXPECT_FLOAT_EQ(state.currentTime, 0.75f);
}

TEST(AnimationTransport, PauseInvalidDeltaAndEmptyRangeAreSafe)
{
    TimelineState state;
    state.playing = true; state.paused = true; state.currentTime = 4;
    EXPECT_DOUBLE_EQ(AdvanceTimeline(state, 1), 0);
    EXPECT_FLOAT_EQ(state.currentTime, 4);
    state.paused = false;
    AdvanceTimeline(state, std::numeric_limits<double>::quiet_NaN());
    EXPECT_FLOAT_EQ(state.currentTime, 4);
    state.rangeStart = state.rangeEnd = 2;
    AdvanceTimeline(state, 1);
    EXPECT_FLOAT_EQ(state.currentTime, 2);
    EXPECT_FALSE(state.playing);
}

TEST(AnimationCurveDisplay, PinsExtendDrawingWithoutChangingEditableChannels)
{
    const std::vector<int> editable{2};
    const std::vector<PinnedCurve> pins{{0, 1}, {0, 1}, {2, 0}};
    auto drawn = editable;
    drawn.reserve(8);
    const auto* storage = drawn.data();
    AppendPinnedChannels(drawn, pins);
    EXPECT_EQ(drawn, (std::vector<int>{2, 0}));
    EXPECT_EQ(drawn.data(), storage);
    EXPECT_EQ(editable, (std::vector<int>{2}));
    EXPECT_TRUE(IsCurvePinned(pins, 0, 1));
    EXPECT_FALSE(IsCurvePinned(pins, 0, 0));
    AppendPinnedChannels(drawn, pins);
    EXPECT_EQ(drawn, (std::vector<int>{2, 0}));
    EXPECT_EQ(drawn.data(), storage);
    drawn.assign(editable.begin(), editable.end());
    AppendPinnedChannels(drawn, {});
    EXPECT_EQ(drawn, editable);
}

namespace {
struct Key { float time; float value; };
float Sample(const std::vector<Key>& keys, float time)
{
    if (time <= keys.front().time) return keys.front().value;
    for (size_t i = 1; i < keys.size(); ++i)
        if (time <= keys[i].time)
        {
            const float fraction = (time - keys[i - 1].time) / (keys[i].time - keys[i - 1].time);
            return keys[i - 1].value + fraction * (keys[i].value - keys[i - 1].value);
        }
    return keys.back().value;
}
float Error(const std::vector<Key>& a, const std::vector<Key>& b, float time)
{
    return std::abs(Sample(a, time) - Sample(b, time));
}
}

TEST(AnimationCurveReduction, DensePeakCannotBypassValueTolerance)
{
    const std::vector<Key> keys{{0, 0}, {0.01f, 10}, {0.02f, 0}};
    const auto result = ReduceCurveKeys(keys, 0.1f, 0.001f, Error, [](auto&) { return true; });
    ASSERT_EQ(result.size(), 3u);
    EXPECT_FLOAT_EQ(result[1].value, 10);
}

TEST(AnimationCurveReduction, RemovesRedundantKeysWithoutRemovingEndpoints)
{
    const std::vector<Key> keys{{0, 0}, {0.25f, 0.25f}, {0.5f, 0.5f}, {1, 1}};
    const auto result = ReduceCurveKeys(keys, 0, 0.0001f, Error, [](auto&) { return true; });
    ASSERT_EQ(result.size(), 2u);
    EXPECT_FLOAT_EQ(result.front().time, 0);
    EXPECT_FLOAT_EQ(result.back().time, 1);
}

TEST(AnimationCurveReduction, HonorsSelectedKeysAndSpacingLimit)
{
    const std::vector<Key> keys{{0, 0}, {0.25f, 0.25f}, {0.5f, 0.5f}, {1, 1}};
    auto result = ReduceCurveKeys(keys, 0, 0.001f, Error, [](auto& key) { return key.time == 0.25f; });
    ASSERT_EQ(result.size(), 3u);
    EXPECT_FLOAT_EQ(result[1].time, 0.5f);
    EXPECT_EQ(ReduceCurveKeys(keys, 0.1f, 0.001f, Error, [](auto&) { return true; }).size(), keys.size());
}

TEST(AnimationCurveReduction, ChecksBetweenKeysNotJustMidpoints)
{
    const std::vector<Key> keys{{0, 0}, {0.5f, 0}, {1, 0}};
    const auto result = ReduceCurveKeys(keys, 0, 0.01f,
        [](const auto&, const auto&, float t) { return std::abs(t * (t - 0.25f) * (t - 0.5f) * 100.0f); },
        [](auto&) { return true; });
    EXPECT_EQ(result.size(), 3u);
}

// A drawn spline can bow between its keys, so error that exists only strictly
// inside an original segment still has to block the removal.
TEST(AnimationCurveReduction, SamplesInsideOriginalSegmentsNotOnlyAtTheirEnds)
{
    const std::vector<Key> keys{{0, 0}, {0.5f, 0}, {1, 0}};
    const auto result = ReduceCurveKeys(keys, 0, 0.01f,
        [](const auto&, const auto&, float time) { return time > 0.02f && time < 0.48f ? 5.0f : 0.0f; },
        [](auto&) { return true; });
    EXPECT_EQ(result.size(), 3u);
}

TEST(AnimationCurveReduction, RejectsNonFiniteErrorAndInvalidTimes)
{
    const std::vector<Key> keys{{0, 0}, {0.5f, 0}, {1, 0}};
    EXPECT_EQ(ReduceCurveKeys(keys, 0, 0.1f,
        [](const auto&, const auto&, float) { return std::numeric_limits<float>::quiet_NaN(); },
        [](auto&) { return true; }).size(), 3u);
    const std::vector<Key> duplicate{{0, 0}, {0, 1}, {1, 0}};
    EXPECT_EQ(ReduceCurveKeys(duplicate, 0, 100, Error, [](auto&) { return true; }).size(), 3u);
}

TEST(AnimationCurveReduction, LimitsErrorSamplingToTheAffectedLateSegments)
{
    std::vector<Key> keys;
    for (int i = 0; i < 200; ++i) keys.push_back({float(i), float(i)});
    int samples = 0;
    const auto result = ReduceCurveKeys(keys, 0, 0.001f,
        [&](const auto& original, const auto& candidate, float time) {
            ++samples;
            EXPECT_GE(time, 188.0f);
            EXPECT_LE(time, 192.0f);
            return Error(original, candidate, time);
        }, [](const Key& key) { return key.time == 190.0f; });
    EXPECT_EQ(result.size(), 199u);
    EXPECT_EQ(keys.size(), 200u);
    EXPECT_GT(samples, 0);
    EXPECT_LE(samples, 72);
    EXPECT_FLOAT_EQ(result[190].time, 191.0f);
}

namespace
{

// A rotation key at `time`: `degrees` about `axis`.
Animation::AnimKeyframe TurnKey(float time, float degrees, const glm::vec3& axis)
{
    const glm::quat q = glm::angleAxis(glm::radians(degrees), axis);
    Animation::AnimKeyframe key{};
    key.time = time;
    key.rotation[0] = q.x;
    key.rotation[1] = q.y;
    key.rotation[2] = q.z;
    key.rotation[3] = q.w;
    return key;
}

std::vector<Animation::AnimKeyframe> SimplifyRotation(const std::vector<Animation::AnimKeyframe>& keys,
                                                      Animation::AnimInterp interp, float tolerance)
{
    return ReduceCurveKeys(keys, 0.1f, tolerance,
        [interp](const auto& original, const auto& candidate, float time) {
            return PlaybackKeyError(original, candidate, Animation::AnimPath::Rotation, interp, time);
        }, [](const Animation::AnimKeyframe&) { return true; });
}

} // namespace

// Playback slerps a linear rotation, so a key on the arc of its neighbours changes nothing and goes.
TEST(AnimationCurveReduction, RemovesARotationKeyThatPlaybackDoesNotNeed)
{
    const glm::vec3 up(0.0f, 1.0f, 0.0f);
    const std::vector keys{TurnKey(0.0f, 0.0f, up), TurnKey(1.0f / 30.0f, 45.0f, up), TurnKey(2.0f / 30.0f, 90.0f, up)};
    EXPECT_EQ(SimplifyRotation(keys, Animation::AnimInterp::Linear, 0.001f).size(), 2u);
}

TEST(AnimationCurveReduction, KeepsARotationKeyThatPlaybackNeeds)
{
    const glm::vec3 up(0.0f, 1.0f, 0.0f);
    const std::vector keys{TurnKey(0.0f, 0.0f, up), TurnKey(1.0f / 30.0f, 10.0f, glm::vec3(1.0f, 0.0f, 0.0f)),
                           TurnKey(2.0f / 30.0f, 20.0f, up)};
    EXPECT_EQ(SimplifyRotation(keys, Animation::AnimInterp::Linear, 0.001f).size(), 3u);
}

// Simplify reads a stepped and a curved rotation between keys as playback does: held, and eased then normalized.
TEST(AnimationCurveReduction, ReadsSteppedAndCurvedRotationsAsPlayback)
{
    const glm::vec3 side(1.0f, 0.0f, 0.0f);
    const std::vector keys{TurnKey(0.0f, 30.0f, side), TurnKey(1.0f, 120.0f, side)};
    const std::vector held{TurnKey(0.0f, 30.0f, side)};
    EXPECT_LT(PlaybackKeyError(keys, held, Animation::AnimPath::Rotation, Animation::AnimInterp::Step, 0.5f), 1e-6f);

    // Flat tangents: each component eases by 3a^2 - 2a^3, then the rotation is normalized.
    const float a = 0.25f;
    const float ease = 3.0f * a * a - 2.0f * a * a * a;
    const glm::quat from = glm::angleAxis(glm::radians(30.0f), side);
    const glm::quat to = glm::angleAxis(glm::radians(120.0f), side);
    const glm::quat eased = glm::normalize(from + (to - from) * ease);
    Animation::AnimKeyframe easedKey{};
    easedKey.rotation[0] = eased.x;
    easedKey.rotation[1] = eased.y;
    easedKey.rotation[2] = eased.z;
    easedKey.rotation[3] = eased.w;
    const std::vector curved{easedKey};
    EXPECT_LT(PlaybackKeyError(keys, curved, Animation::AnimPath::Rotation, Animation::AnimInterp::CubicSpline, a),
              1e-5f);
}

// A key that is not a number in one component keeps its key, whichever component it is.
TEST(AnimationCurveReduction, AKeyThatIsNotANumberInItsSecondComponentGivesNoFiniteError)
{
    std::vector<Animation::AnimKeyframe> keys(3);
    for (size_t i = 0; i < keys.size(); ++i)
        keys[i].time = static_cast<float>(i) / 30.0f;
    keys[1].translation[1] = std::numeric_limits<float>::quiet_NaN();
    const std::vector candidate{keys[0], keys[2]};
    EXPECT_FALSE(std::isfinite(PlaybackKeyError(keys, candidate, Animation::AnimPath::Translation,
                                                Animation::AnimInterp::Linear, keys[1].time)));
}

// A morph weight is read by the weight sampler: a peak that playback shows stays.
TEST(AnimationCurveReduction, KeepsAMorphWeightKeyThatPlaybackNeeds)
{
    std::vector<Animation::AnimKeyframe> keys(3);
    for (size_t i = 0; i < keys.size(); ++i)
        keys[i].time = static_cast<float>(i) / 30.0f;
    keys[1].translation[0] = 1.0f;
    const auto result = ReduceCurveKeys(keys, 0.1f, 0.001f,
        [](const auto& original, const auto& candidate, float time) {
            return PlaybackKeyError(original, candidate, Animation::AnimPath::MorphWeight,
                                    Animation::AnimInterp::Linear, time);
        }, [](const Animation::AnimKeyframe&) { return true; });
    EXPECT_EQ(result.size(), 3u);
}
