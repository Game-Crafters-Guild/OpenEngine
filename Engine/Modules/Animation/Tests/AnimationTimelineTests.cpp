#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineSerializer.h"

#include <cmath>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Animation;

TEST(AnimationTimeline, DiscreteValuesHoldUntilTheNextKey)
{
    Timeline timeline;
    TimelineTrack track;
    track.Type = TimelineTrackType::Property;
    track.UpdateMode = TimelineTrackUpdateMode::Discrete;
    TimelineValueKey first;
    first.Time = 0.0f;
    first.Value[0] = 2.0f;
    TimelineValueKey second;
    second.Time = 1.0f;
    second.Value[0] = 8.0f;
    TimelineValueKey third;
    third.Time = 2.0f;
    third.Value[0] = 14.0f;
    track.ValueKeys = {first, second, third};
    timeline.Tracks.push_back(track);
    for (const auto& [time, expected] : std::vector<std::pair<float, float>>{
             {0.0f, 2.0f}, {0.75f, 2.0f}, {0.999f, 2.0f},
             {1.0f, 8.0f}, {1.75f, 8.0f}, {2.0f, 14.0f}})
    {
        TimelineEvaluationResult result;
        EvaluateTimeline(timeline, time, time, result);
        ASSERT_EQ(result.ValueSamples.size(), 1u);
        EXPECT_FLOAT_EQ(result.ValueSamples.front().Value[0], expected) << time;
    }
    timeline.Tracks.front().UpdateMode = TimelineTrackUpdateMode::Continuous;
    timeline.Tracks.front().Interpolation = TimelineTrackInterpolation::Nearest;
    TimelineEvaluationResult nearest;
    EvaluateTimeline(timeline, 0.0f, 0.75f, nearest);
    ASSERT_EQ(nearest.ValueSamples.size(), 1u);
    EXPECT_FLOAT_EQ(nearest.ValueSamples.front().Value[0], 8.0f);
}

TEST(AnimationTimeline, InterpolatesPropertyTrack)
{
    const nlohmann::json doc = {
        {"schemaVersion", 1},
        {"assetType", "Timeline"},
        {"tracks", nlohmann::json::array({
            {
                {"type", "position3d"},
                {"name", "Move"},
                {"targetPath", "Root"},
                {"propertyPath", "Transform.position"},
                {"valueKeys", nlohmann::json::array({
                    {{"time", 0.0f}, {"value", nlohmann::json::array({0.0f, 0.0f, 0.0f})}, {"componentCount", 3u}},
                    {{"time", 1.0f}, {"value", nlohmann::json::array({10.0f, 2.0f, -4.0f})}, {"componentCount", 3u}}
                })}
            }
        })}
    };

    Timeline timeline;
    ASSERT_TRUE(LoadTimelineFromJson(doc, timeline));

    TimelineEvaluationResult result;
    EvaluateTimeline(timeline, 0.0f, 0.5f, result);
    ASSERT_EQ(result.ValueSamples.size(), 1u);
    EXPECT_EQ(result.ValueSamples[0].ComponentCount, 3u);
    EXPECT_FLOAT_EQ(result.ValueSamples[0].Value[0], 5.0f);
    EXPECT_FLOAT_EQ(result.ValueSamples[0].Value[1], 1.0f);
    EXPECT_FLOAT_EQ(result.ValueSamples[0].Value[2], -2.0f);
}

TEST(AnimationTimeline, BezierUsesTimeAndValueHandlesAndRoundTrips)
{
    Timeline timeline;
    TimelineTrack track;
    track.Type = TimelineTrackType::Bezier;
    TimelineValueKey left;
    left.Time = 2.0f;
    left.OutHandle[0] = 0.1f;
    left.OutHandle[1] = 2.0f;
    left.HandleMode = TimelineBezierHandleMode::Free;
    TimelineValueKey right;
    right.Time = 3.0f;
    right.Value[0] = 1.0f;
    right.InHandle[0] = -0.4f;
    right.InHandle[1] = 1.0f;
    right.HandleMode = TimelineBezierHandleMode::Free;
    track.ValueKeys = {left, right};
    timeline.Tracks.push_back(track);
    // At curve parameter u=0.5, x=2.3875 and y=1.625.
    // Evaluating y directly at normalized time would produce a different value.
    TimelineEvaluationResult result;
    EvaluateTimeline(timeline, 2.0f, 2.3875f, result);
    ASSERT_EQ(result.ValueSamples.size(), 1u);
    EXPECT_NEAR(result.ValueSamples.front().Value[0], 1.625f, 0.00001f);
    const auto document = SaveTimelineToJson(timeline);
    Timeline loaded;
    ASSERT_TRUE(LoadTimelineFromJson(document, loaded));
    EvaluateTimeline(loaded, 2.0f, 2.3875f, result);
    ASSERT_EQ(result.ValueSamples.size(), 1u);
    EXPECT_NEAR(result.ValueSamples.front().Value[0], 1.625f, 0.00001f);

    for (auto& key : timeline.Tracks.front().ValueKeys)
        key.HandleMode = TimelineBezierHandleMode::Linear;
    EvaluateTimeline(timeline, 2.0f, 2.25f, result);
    ASSERT_EQ(result.ValueSamples.size(), 1u);
    EXPECT_NEAR(result.ValueSamples.front().Value[0], 0.25f, 0.00001f);
}

TEST(AnimationTimeline, BezierHandlesReachingOutsideTheSegmentStayTimeMonotonic)
{
    Timeline timeline;
    TimelineTrack track;
    track.Type = TimelineTrackType::Bezier;
    TimelineValueKey left;
    left.OutHandle[0] = 0.0f;
    left.OutHandle[1] = 0.0f;
    left.HandleMode = TimelineBezierHandleMode::Free;
    TimelineValueKey right;
    right.Time = 1.0f;
    right.Value[0] = 1.0f;
    // Reaches a whole second back past the left key. Clamped to the segment the
    // time control points are 0 and 0, so x(u) = u^3 and y(u) = 3u^2 - 2u^3;
    // x = 0.5 at u = 0.5^(1/3), where y = 0.8898816. Left unclamped the time
    // curve doubles back and the solve lands on a different, larger value.
    right.InHandle[0] = -2.0f;
    right.InHandle[1] = 0.0f;
    right.HandleMode = TimelineBezierHandleMode::Free;
    track.ValueKeys = {left, right};
    timeline.Tracks.push_back(track);
    TimelineEvaluationResult result;
    EvaluateTimeline(timeline, 0.0f, 0.5f, result);
    ASSERT_EQ(result.ValueSamples.size(), 1u);
    EXPECT_NEAR(result.ValueSamples.front().Value[0], 0.8898816f, 0.0001f);
}

TEST(AnimationTimeline, FiresMethodEventsAcrossForwardAndLoopRanges)
{
    const nlohmann::json doc = {
        {"schemaVersion", 1},
        {"tracks", nlohmann::json::array({
            {
                {"type", "method"},
                {"name", "Events"},
                {"methodKeys", nlohmann::json::array({
                    {{"time", 0.1f}, {"methodName", "OnLoop"}, {"arguments", "wrap"}},
                    {{"time", 0.4f}, {"methodName", "OnHit"}, {"arguments", "left"}}
                })}
            }
        })}
    };

    Timeline timeline;
    ASSERT_TRUE(LoadTimelineFromJson(doc, timeline));

    TimelineEvaluationResult result;
    EvaluateTimeline(timeline, 0.0f, 0.35f, result);
    ASSERT_EQ(result.MethodEvents.size(), 1u);
    EXPECT_EQ(result.MethodEvents[0].MethodName, "OnLoop");

    TimelineEvaluateOptions options;
    options.Loop = true;
    options.DurationOverride = 0.5f;
    EvaluateTimeline(timeline, 0.45f, 0.15f, result, options);
    ASSERT_EQ(result.MethodEvents.size(), 1u);
    EXPECT_EQ(result.MethodEvents[0].MethodName, "OnLoop");
}

TEST(AnimationTimeline, SkipsTheEditorOnlyBlockUnread)
{
    const nlohmann::json doc = {
        {"schemaVersion", 1},
        {"assetType", "Timeline"},
        {"tracks", nlohmann::json::array({
            {
                {"type", "position3d"},
                {"name", "Move"},
                {"targetPath", "Root"},
                {"editorOnly", {{"syncMode", 7}}},
                {"clips", nlohmann::json::array({{{"name", "Rain"}, {"editorOnly", {{"linkedMediaGroupGuid", 7}}}}})},
                {"valueKeys", nlohmann::json::array({
                    {{"time", 0.0f}, {"value", nlohmann::json::array({0.0f, 0.0f, 0.0f})}, {"componentCount", 3u}},
                    {{"time", 1.0f}, {"value", nlohmann::json::array({1.0f, 0.0f, 0.0f})}, {"componentCount", 3u}}
                })}
            }
        })},
        {"editorOnly", {{"videoTracks", nlohmann::json::array({{{"type", "video"}, {"syncMode", 7}}})}}}
    };

    Timeline timeline;
    std::string error;
    ASSERT_TRUE(LoadTimelineFromJson(doc, timeline, &error)) << error;
    ASSERT_EQ(timeline.Tracks.size(), 1u);
    EXPECT_EQ(timeline.Tracks[0].Type, TimelineTrackType::Position3D);
    EXPECT_EQ(timeline.Tracks[0].Clips.size(), 1u);
}

TEST(AnimationTimeline, SamplesClipLocalTimeAndFadeWeight)
{
    const auto clipGuid = GUID("01234567-89ab-cdef-0123-456789abcdef");
    const nlohmann::json doc = {
        {"schemaVersion", 1},
        {"tracks", nlohmann::json::array({
            {
                {"type", "animation"},
                {"name", "Base"},
                {"clips", nlohmann::json::array({
                    {
                        {"clipGuid", clipGuid.ToString()},
                        {"assetType", "Timeline"},
                        {"name", "Walk"},
                        {"offsetOnTimeline", 2.0f},
                        {"inTime", 0.25f},
                        {"outTime", 1.25f},
                        {"fadeInDuration", 0.5f},
                        {"fadeOutDuration", 0.25f}
                    }
                })}
            }
        })}
    };

    Timeline timeline;
    ASSERT_TRUE(LoadTimelineFromJson(doc, timeline));

    TimelineEvaluationResult result;
    EvaluateTimeline(timeline, 2.0f, 2.25f, result);
    ASSERT_EQ(result.ActiveClips.size(), 1u);
    EXPECT_EQ(result.ActiveClips[0].ClipGuid, clipGuid);
    EXPECT_EQ(result.ActiveClips[0].ClipAssetType, AssetType::Timeline);
    EXPECT_FLOAT_EQ(result.ActiveClips[0].LocalTime, 0.5f);
    EXPECT_FLOAT_EQ(result.ActiveClips[0].Weight, 0.5f);
}

namespace
{

nlohmann::json MakeQuaternionRotationTrack(const char* type)
{
    return {
        {"schemaVersion", 1},
        {"tracks", nlohmann::json::array({
            {
                {"type", type},
                {"name", "Spin"},
                {"targetPath", "Root"},
                {"propertyPath", "Transform.rotation"},
                {"valueKeys", nlohmann::json::array({
                    {{"time", 0.0f}, {"value", nlohmann::json::array({0.0f, 0.0f, 0.0f, 1.0f})}, {"componentCount", 4u}},
                    {{"time", 1.0f}, {"value", nlohmann::json::array({0.0f, 0.8660254f, 0.0f, 0.5f})}, {"componentCount", 4u}}
                })}
            }
        })}
    };
}

void ExpectSlerped120DegreeY(const Timeline& timeline)
{
    TimelineEvaluationResult result;
    EvaluateTimeline(timeline, 0.0f, 0.5f, result);
    ASSERT_EQ(result.ValueSamples.size(), 1u);
    const auto& sample = result.ValueSamples[0];
    ASSERT_EQ(sample.ComponentCount, 4u);

    const float magnitude = std::sqrt(sample.Value[0] * sample.Value[0] + sample.Value[1] * sample.Value[1] +
                                       sample.Value[2] * sample.Value[2] + sample.Value[3] * sample.Value[3]);
    EXPECT_NEAR(magnitude, 1.0f, 1e-5f);

    // Halfway between 0 and 120 degrees about +Y is exactly 60 degrees about +Y.
    EXPECT_NEAR(sample.Value[0], 0.0f, 1e-5f);
    EXPECT_NEAR(sample.Value[1], 0.5f, 1e-4f);
    EXPECT_NEAR(sample.Value[2], 0.0f, 1e-5f);
    EXPECT_NEAR(sample.Value[3], 0.8660254f, 1e-4f);
}

} // namespace

TEST(AnimationTimeline, SlerpsRotation3DTrackInsteadOfLerping)
{
    // Identity at t=0, a 120-degree rotation about +Y at t=1 (Value is quaternion x,y,z,w).
    // A raw per-component lerp at t=0.5 lands at magnitude ~0.866 (shrunk, not
    // unit-length); slerp lands exactly on the 60-degree rotation about +Y.
    Timeline timeline;
    ASSERT_TRUE(LoadTimelineFromJson(MakeQuaternionRotationTrack("rotation3d"), timeline));
    ExpectSlerped120DegreeY(timeline);
}

TEST(AnimationTimeline, SlerpsPropertyRotationTrackInsteadOfLerping)
{
    Timeline timeline;
    ASSERT_TRUE(LoadTimelineFromJson(MakeQuaternionRotationTrack("property"), timeline));
    ExpectSlerped120DegreeY(timeline);
}

TEST(AnimationTimeline, SlerpsBezierRotationTrackInsteadOfLerping)
{
    Timeline timeline;
    ASSERT_TRUE(LoadTimelineFromJson(MakeQuaternionRotationTrack("bezier"), timeline));
    ExpectSlerped120DegreeY(timeline);
}

TEST(AnimationTimeline, DiscreteQuaternionTracksHoldBeforeNextKey)
{
    for (const char* type : {"rotation3d", "property", "bezier"})
    {
        SCOPED_TRACE(type);
        Timeline timeline;
        ASSERT_TRUE(LoadTimelineFromJson(MakeQuaternionRotationTrack(type), timeline));
        timeline.Tracks[0].UpdateMode = TimelineTrackUpdateMode::Discrete;
        TimelineEvaluationResult held;
        EvaluateTimeline(timeline, 0.0f, 0.75f, held);
        ASSERT_EQ(held.ValueSamples.size(), 1u);
        EXPECT_FLOAT_EQ(held.ValueSamples[0].Value[1], 0.0f);
        EXPECT_FLOAT_EQ(held.ValueSamples[0].Value[3], 1.0f);
        TimelineEvaluationResult next;
        EvaluateTimeline(timeline, 0.75f, 1.0f, next);
        ASSERT_EQ(next.ValueSamples.size(), 1u);
        EXPECT_NEAR(next.ValueSamples[0].Value[1], 0.8660254f, 1e-5f);
        EXPECT_FLOAT_EQ(next.ValueSamples[0].Value[3], 0.5f);
    }
}

TEST(AnimationTimeline, LerpsThreeComponentEulerRotationTracks)
{
    for (const char* type : {"rotation3d", "property", "bezier"})
    {
        SCOPED_TRACE(type);
        auto doc = MakeQuaternionRotationTrack(type);
        auto& keys = doc["tracks"][0]["valueKeys"];
        keys[0]["value"] = nlohmann::json::array({10.0f, 20.0f, -30.0f});
        keys[1]["value"] = nlohmann::json::array({30.0f, 140.0f, 10.0f});
        for (auto& key : keys)
            key["componentCount"] = 3u;

        Timeline timeline;
        ASSERT_TRUE(LoadTimelineFromJson(doc, timeline));
        TimelineEvaluationResult result;
        EvaluateTimeline(timeline, 0.0f, 0.5f, result);
        ASSERT_EQ(result.ValueSamples.size(), 1u);
        const auto& sample = result.ValueSamples[0];
        ASSERT_EQ(sample.ComponentCount, 3u);
        EXPECT_FLOAT_EQ(sample.Value[0], 20.0f);
        EXPECT_FLOAT_EQ(sample.Value[1], 80.0f);
        EXPECT_FLOAT_EQ(sample.Value[2], -10.0f);
    }
}

// A call clears each list of the result first, so a result that a caller keeps holds only the samples
// and the events of the last timeline.
TEST(AnimationTimeline, AResultFilledAgainHoldsOnlyTheLastTimeline)
{
    TimelineTrack move;
    move.Type = TimelineTrackType::Position3D;
    move.Name = "Move";
    TimelineValueKey origin;
    origin.ComponentCount = 3;
    move.ValueKeys = {origin};
    TimelineTrack calls;
    calls.Type = TimelineTrackType::Method;
    calls.Name = "Calls";
    TimelineMethodKey call;
    call.Time = 0.25f;
    call.MethodName = "OnHit";
    calls.MethodKeys = {call};
    TimelineTrack sounds;
    sounds.Type = TimelineTrackType::Audio;
    sounds.Name = "Sounds";
    TimelineAudioKey sound;
    sound.Time = 0.25f;
    sounds.AudioKeys = {sound};
    TimelineTrack clips;
    clips.Type = TimelineTrackType::Animation;
    clips.Name = "Base";
    TimelineClip walk;
    walk.OutTime = 1.0f;
    clips.Clips = {walk};
    Timeline first;
    first.Tracks = {move, move, calls, sounds, clips};

    TimelineTrack fade;
    fade.Type = TimelineTrackType::Property;
    fade.Name = "Fade";
    TimelineValueKey level;
    level.Value[0] = 0.5f;
    fade.ValueKeys = {level};
    Timeline second;
    second.Tracks = {fade};

    TimelineEvaluationResult result;
    EvaluateTimeline(first, 0.0f, 0.5f, result);
    ASSERT_EQ(result.ValueSamples.size(), 2u);
    ASSERT_EQ(result.MethodEvents.size(), 1u);
    ASSERT_EQ(result.AudioEvents.size(), 1u);
    ASSERT_EQ(result.ActiveClips.size(), 1u);

    EvaluateTimeline(second, 0.0f, 0.5f, result);
    ASSERT_EQ(result.ValueSamples.size(), 1u);
    EXPECT_EQ(second.Tracks[result.ValueSamples[0].TrackIndex].Name, "Fade");
    EXPECT_FLOAT_EQ(result.ValueSamples[0].Value[0], 0.5f);
    EXPECT_TRUE(result.MethodEvents.empty());
    EXPECT_TRUE(result.AudioEvents.empty());
    EXPECT_TRUE(result.ActiveClips.empty());
}

// Two timelines fill one kept result in turn. Each sample of the second fill names its own track, and its own
// clip or animation key, in the second timeline.
TEST(AnimationTimeline, EachSampleNamesItsTrackInTheTimelineThatFilledTheResult)
{
    TimelineValueKey level;
    level.Value[0] = 1.0f;
    TimelineTrack hinge;
    hinge.Type = TimelineTrackType::Property;
    hinge.TargetPath = "Door/Hinge";
    hinge.ValueKeys = {level};
    TimelineTrack latch = hinge;
    latch.TargetPath = "Door/Latch";
    Timeline door;
    door.Tracks = {hinge, latch};

    TimelineTrack calls;
    calls.Type = TimelineTrackType::Method;
    TimelineTrack off = hinge;
    off.TargetPath = "Lamp/Off";
    off.Enabled = false;
    TimelineTrack bulb = hinge;
    bulb.TargetPath = "Lamp/Bulb";
    bulb.ValueKeys[0].Value[0] = 4.0f;
    TimelineTrack shade = hinge;
    shade.TargetPath = "Lamp/Shade";
    shade.ValueKeys[0].Value[0] = 5.0f;
    TimelineTrack flicker;
    flicker.Type = TimelineTrackType::Animation;
    TimelineClip ended;
    ended.Name = "Ended";
    ended.OutTime = 0.25f;
    TimelineClip glow;
    glow.Name = "Glow";
    glow.OutTime = 1.0f;
    flicker.Clips = {ended, glow};
    TimelineAnimationKey first;
    first.AnimationName = "First";
    TimelineAnimationKey steady;
    steady.Time = 0.25f;
    steady.AnimationName = "Steady";
    flicker.AnimationKeys = {first, steady};
    Timeline lamp;
    lamp.Tracks = {calls, off, bulb, shade, flicker};

    TimelineEvaluationResult result;
    EvaluateTimeline(door, 0.0f, 0.5f, result);
    EvaluateTimeline(lamp, 0.0f, 0.5f, result);

    ASSERT_EQ(result.ValueSamples.size(), 2u);
    EXPECT_EQ(lamp.Tracks[result.ValueSamples[0].TrackIndex].TargetPath, "Lamp/Bulb");
    EXPECT_FLOAT_EQ(result.ValueSamples[0].Value[0], 4.0f);
    EXPECT_EQ(lamp.Tracks[result.ValueSamples[1].TrackIndex].TargetPath, "Lamp/Shade");
    EXPECT_FLOAT_EQ(result.ValueSamples[1].Value[0], 5.0f);

    ASSERT_EQ(result.ActiveClips.size(), 2u);
    const TimelineClipSample& clip = result.ActiveClips[0];
    ASSERT_EQ(clip.TrackIndex, 4u);
    ASSERT_EQ(clip.Source, TimelineClipSource::Clip);
    EXPECT_EQ(GetTimelineClipName(lamp, clip), "Glow");
    const TimelineClipSample& key = result.ActiveClips[1];
    ASSERT_EQ(key.TrackIndex, 4u);
    ASSERT_EQ(key.Source, TimelineClipSource::AnimationKey);
    EXPECT_EQ(GetTimelineClipName(lamp, key), "Steady");
}

namespace
{

nlohmann::json DocumentWithTrack(nlohmann::json track)
{
    return {{"schemaVersion", 1}, {"assetType", "Timeline"}, {"tracks", nlohmann::json::array({std::move(track)})}};
}

} // namespace

TEST(AnimationTimelineLoad, AFieldOfTheWrongTypeIsRefusedWithItsError)
{
    const nlohmann::json doc = DocumentWithTrack({{"type", "property"}, {"name", "Glow"}, {"enabled", "yes"}});

    Timeline timeline;
    std::string error;
    EXPECT_FALSE(LoadTimelineFromJson(doc, timeline, &error));
    EXPECT_NE(error.find("Glow"), std::string::npos) << error;
    EXPECT_NE(error.find("'enabled'"), std::string::npos) << error;
    EXPECT_NE(error.find("true or false"), std::string::npos) << error;
}

TEST(AnimationTimelineLoad, EachRefusedFormGivesItsMessage)
{
    struct RefusedForm
    {
        const char* Form;
        nlohmann::json Document;
        std::vector<std::string> Message;
    };
    const std::vector<RefusedForm> forms = {
        {"an unknown track type", DocumentWithTrack({{"type", "positon3d"}, {"name", "Move"}}),
         {"\"positon3d\"", "position3d", "rotation3d", "bezier"}},
        {"an unknown update mode",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"}, {"updateMode", "sometimes"}}),
         {"'updateMode'", "\"sometimes\"", "continuous", "discrete"}},
        {"an unknown interpolation",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"}, {"interpolation", "smooth"}}),
         {"'interpolation'", "\"smooth\"", "nearest", "linear", "cubic"}},
        {"an unknown field", DocumentWithTrack({{"type", "property"}, {"name", "Glow"}, {"enabld", true}}),
         {"\"enabld\"", "enabled"}},
        {"a key without time",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"},
                            {"valueKeys", nlohmann::json::array({{{"value", 1.0f}}})}}),
         {"Glow", "'valueKeys[0].time'", "missing"}},
        {"another schema version", {{"schemaVersion", 2}, {"tracks", nlohmann::json::array()}},
         {"'schemaVersion'", "2", "1"}},
        {"a component count outside 1 to 4",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"},
                            {"valueKeys", nlohmann::json::array({{{"time", 0.0f},
                                                                   {"value", nlohmann::json::array({1.0f})},
                                                                   {"componentCount", 260}}})}}),
         {"'valueKeys[0].componentCount'", "260", "1 to 4"}},
        {"a component count that differs from the values",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"},
                            {"valueKeys", nlohmann::json::array({{{"time", 0.0f},
                                                                   {"value", nlohmann::json::array({1.0f})},
                                                                   {"componentCount", 4}}})}}),
         {"'valueKeys[0].componentCount' is 4", "write it as 1", "'valueKeys[0].value'"}},
        {"a time out of range",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"},
                            {"valueKeys", nlohmann::json::array({{{"time", 1e300}, {"value", 1.0f}}})}}),
         {"'valueKeys[0].time' is 1e+300", "3.4028235e+38"}},
        {"a value out of range",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"},
                            {"valueKeys", nlohmann::json::array({{{"time", 0.0f}, {"value", 1e300}}})}}),
         {"'valueKeys[0].value' is 1e+300", "3.4028235e+38"}},
        {"a value in an array out of range",
         DocumentWithTrack({{"type", "position3d"}, {"name", "Move"},
                            {"valueKeys", nlohmann::json::array({{{"time", 0.0f},
                                                                  {"value", nlohmann::json::array({0.0f, 1e300, 0.0f})}}})}}),
         {"'valueKeys[0].value[1]' is 1e+300", "3.4028235e+38"}},
        {"a negative time",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"},
                            {"valueKeys", nlohmann::json::array({{{"time", -5}, {"value", 1.0f}}})}}),
         {"'valueKeys[0].time' is -5", "write a time of 0 or more"}},
        {"a negative clip start",
         DocumentWithTrack({{"type", "animation"}, {"name", "Walk"},
                            {"clips", nlohmann::json::array({{{"offsetOnTimeline", -2}}})}}),
         {"'clips[0].offsetOnTimeline' is -2", "write a time of 0 or more"}},
        {"true or false where a number goes",
         DocumentWithTrack({{"type", "property"}, {"name", "Glow"},
                            {"valueKeys", nlohmann::json::array({{{"time", true}, {"value", 1.0f}}})}}),
         {"'valueKeys[0].time' is true or false", "write it as a number"}},
        {"a fractional schema version", {{"schemaVersion", 1.9}, {"tracks", nlohmann::json::array()}},
         {"'schemaVersion' is 1.9", "write it as 1"}},
        {"a GUID text that does not parse",
         DocumentWithTrack({{"type", "audio"}, {"name", "Music"},
                            {"audioKeys", nlohmann::json::array({{{"time", 0.0f}, {"audioGuid", "not-a-guid"}}})}}),
         {"'audioKeys[0].audioGuid' is \"not-a-guid\"", "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"}},
        {"a typed argument that is not an object",
         DocumentWithTrack({{"type", "method"}, {"name", "Calls"},
                            {"methodKeys", nlohmann::json::array({{{"time", 0.0f},
                                                                    {"typedArguments", nlohmann::json::array({1})}}})}}),
         {"'methodKeys[0].typedArguments[0]' is not an object", "{\"type\": ..., \"value\": ...}"}},
    };

    for (const RefusedForm& refused : forms)
    {
        SCOPED_TRACE(refused.Form);
        Timeline timeline;
        std::string error;
        EXPECT_FALSE(LoadTimelineFromJson(refused.Document, timeline, &error));
        for (const std::string& part : refused.Message)
            EXPECT_NE(error.find(part), std::string::npos) << "'" << part << "' is not in: " << error;
    }
}

TEST(AnimationTimelineLoad, ADeeplyNestedValueIsRefusedByItsKindWithoutPrintingIt)
{
    constexpr int kDepthPastTheStack = 20000;
    nlohmann::json nested = 1;
    for (int depth = 0; depth < kDepthPastTheStack; ++depth)
        nested = nlohmann::json{{"a", std::move(nested)}};
    const nlohmann::json doc = DocumentWithTrack(
        {{"type", "property"}, {"name", "Glow"},
         {"valueKeys", nlohmann::json::array({{{"time", 0.0f}, {"value", std::move(nested)}}})}});

    Timeline timeline;
    std::string error;
    EXPECT_FALSE(LoadTimelineFromJson(doc, timeline, &error));
    EXPECT_NE(error.find("'valueKeys[0].value' is an object"), std::string::npos) << error;
}

TEST(AnimationTimelineLoad, AKeyWithoutAnAssetGuidLoadsAgainAfterASave)
{
    // The writer writes the null GUID as its text, all zeros.
    Timeline timeline;
    TimelineTrack track;
    track.Type = TimelineTrackType::Audio;
    TimelineAudioKey key;
    key.SourcePath = "Audio/Step.wav";
    track.AudioKeys.push_back(key);
    timeline.Tracks.push_back(track);

    Timeline loaded;
    std::string error;
    ASSERT_TRUE(LoadTimelineFromJson(SaveTimelineToJson(timeline), loaded, &error)) << error;
    ASSERT_EQ(loaded.Tracks.size(), 1u);
    ASSERT_EQ(loaded.Tracks[0].AudioKeys.size(), 1u);
    EXPECT_TRUE(loaded.Tracks[0].AudioKeys[0].AudioGuid.IsNull());
}

TEST(AnimationTimelineLoad, KeysAtOneTimeFireInFileOrderAfterTenRoundsOfSaveAndLoad)
{
    // The file alternates keys at 2 s and keys at 1 s, so sorting by time moves every key.
    constexpr int kKeysAtOneTime = 100;
    nlohmann::json methodKeys = nlohmann::json::array();
    for (int index = 0; index < kKeysAtOneTime; ++index)
    {
        methodKeys.push_back({{"time", 2.0f}, {"methodName", "Later"}});
        methodKeys.push_back({{"time", 1.0f}, {"methodName", "Call" + std::to_string(index)}});
    }

    Timeline timeline;
    std::string error;
    ASSERT_TRUE(LoadTimelineFromJson(
        DocumentWithTrack({{"type", "method"}, {"name", "Calls"}, {"methodKeys", methodKeys}}), timeline, &error))
        << error;
    for (int round = 0; round < 10; ++round)
    {
        const nlohmann::json saved = SaveTimelineToJson(timeline);
        ASSERT_TRUE(LoadTimelineFromJson(saved, timeline, &error)) << error;
    }

    TimelineEvaluationResult result;
    EvaluateTimeline(timeline, 0.5f, 1.5f, result);
    ASSERT_EQ(result.MethodEvents.size(), static_cast<size_t>(kKeysAtOneTime));
    for (int index = 0; index < kKeysAtOneTime; ++index)
        EXPECT_EQ(result.MethodEvents[index].MethodName, "Call" + std::to_string(index));
}
