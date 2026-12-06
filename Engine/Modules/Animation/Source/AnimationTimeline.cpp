#include "Animation/AnimationTimeline.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/Quaternion.h"

#include <algorithm>

namespace GameEngine
{
namespace Animation
{

namespace
{

constexpr uint8 kQuaternionComponentCount = 4;

bool TrackSlerpsAsQuaternion(const TimelineTrack& track, uint8 componentCount)
{
    if (componentCount != kQuaternionComponentCount)
        return false;
    if (track.Type == TimelineTrackType::Rotation3D)
        return true;
    return track.PropertyPath == kTransformRotationPropertyPath
        && (track.Type == TimelineTrackType::Property || track.Type == TimelineTrackType::Bezier);
}

void SlerpQuaternionKeys(const TimelineValueKey& left,
                         const TimelineValueKey& right,
                         float32 t,
                         TimelineValueSample& sample)
{
    using Mathematics::Quaternion;
    const Quaternion leftRotation(left.Value[3], left.Value[0], left.Value[1], left.Value[2]);
    const Quaternion rightRotation(right.Value[3], right.Value[0], right.Value[1], right.Value[2]);
    const glm::quat blended = Quaternion::Slerp(leftRotation, rightRotation, t).GetGLM();
    sample.Value[0] = blended.x;
    sample.Value[1] = blended.y;
    sample.Value[2] = blended.z;
    sample.Value[3] = blended.w;
}

bool IsTrackEventInRange(float32 keyTime, float32 previousTime, float32 currentTime, float32 duration, bool loop)
{
    if (loop && duration > 0.0f)
    {
        const float32 wrappedPrevious = Math::Wrap(previousTime, duration);
        const float32 wrappedCurrent = Math::Wrap(currentTime, duration);
        if (wrappedPrevious <= wrappedCurrent)
            return keyTime > wrappedPrevious && keyTime <= wrappedCurrent;
        return keyTime > wrappedPrevious || keyTime <= wrappedCurrent;
    }

    if (previousTime <= currentTime)
        return keyTime > previousTime && keyTime <= currentTime;
    return keyTime > currentTime && keyTime <= previousTime;
}

// Handles are offsets in (seconds, value). Clamp their time coordinates to
// this segment so the curve remains a single-valued function of time.
float32 SampleBezierSegment(const TimelineValueKey& left, const TimelineValueKey& right,
                           uint8 component, float32 time)
{
    const double duration = static_cast<double>(right.Time) - left.Time;
    auto cubic = [](double a, double b, double c, double d, double t) {
        const double s = 1.0 - t;
        return s * s * s * a + 3.0 * s * s * t * b + 3.0 * s * t * t * c + t * t * t * d;
    };
    double x1 = std::clamp(static_cast<double>(left.OutHandle[0]), 0.0, duration);
    double x2 = std::clamp(duration + right.InHandle[0], 0.0, duration);
    double y1 = left.Value[component] + left.OutHandle[1];
    double y2 = right.Value[component] + right.InHandle[1];
    if (left.HandleMode == TimelineBezierHandleMode::Linear)
    {
        x1 = duration / 3.0;
        y1 = left.Value[component] + (right.Value[component] - left.Value[component]) / 3.0;
    }
    if (right.HandleMode == TimelineBezierHandleMode::Linear)
    {
        x2 = duration * 2.0 / 3.0;
        y2 = left.Value[component] + (right.Value[component] - left.Value[component]) * 2.0 / 3.0;
    }
    double low = 0.0;
    double high = 1.0;
    const double target = static_cast<double>(time) - left.Time;
    for (int iteration = 0; iteration < 40; ++iteration)
    {
        const double t = (low + high) * 0.5;
        if (cubic(0.0, x1, x2, duration, t) < target) low = t;
        else high = t;
    }
    return static_cast<float32>(cubic(left.Value[component], y1, y2, right.Value[component], (low + high) * 0.5));
}

void SampleValueTrack(const TimelineTrack& track, uint32 trackIndex, float32 time, TimelineEvaluationResult& result)
{
    if (track.ValueKeys.empty())
        return;

    TimelineValueSample sample;
    sample.TrackIndex = trackIndex;
    sample.TrackType = track.Type;

    const auto& keys = track.ValueKeys;
    if (time <= keys.front().Time || keys.size() == 1)
    {
        sample.ComponentCount = keys.front().ComponentCount;
        sample.Value = keys.front().Value;
        result.ValueSamples.push_back(std::move(sample));
        return;
    }
    if (time >= keys.back().Time)
    {
        sample.ComponentCount = keys.back().ComponentCount;
        sample.Value = keys.back().Value;
        result.ValueSamples.push_back(std::move(sample));
        return;
    }

    auto upper = std::upper_bound(keys.begin(), keys.end(), time,
        [](float32 value, const TimelineValueKey& key) { return value < key.Time; });
    const TimelineValueKey& right = *upper;
    const TimelineValueKey& left = *(upper - 1);
    const float32 denom = std::max(0.00001f, right.Time - left.Time);
    float32 t = Math::Clamp01((time - left.Time) / denom);
    if (track.UpdateMode == TimelineTrackUpdateMode::Discrete)
        t = 0.0f;
    else if (track.Interpolation == TimelineTrackInterpolation::Nearest)
        t = (t < 0.5f) ? 0.0f : 1.0f;
    else if (track.Interpolation == TimelineTrackInterpolation::Cubic)
        t = Math::SmoothStep(0.0f, 1.0f, t);
    sample.ComponentCount = std::max<uint8>(1, std::min<uint8>(4, std::max(left.ComponentCount, right.ComponentCount)));
    if (TrackSlerpsAsQuaternion(track, sample.ComponentCount))
    {
        // Four-component rotation is quaternion x,y,z,w. Slerp, not
        // per-component lerp: a raw lerp of the four floats does not stay
        // unit-length and visibly shrinks and wobbles mid-turn.
        SlerpQuaternionKeys(left, right, t, sample);
    }
    else
    {
        for (uint8 component = 0; component < sample.ComponentCount; ++component)
        {
            if (track.Type == TimelineTrackType::Bezier && track.UpdateMode != TimelineTrackUpdateMode::Discrete)
                sample.Value[component] = SampleBezierSegment(left, right, component, time);
            else
                sample.Value[component] = Math::Lerp(left.Value[component], right.Value[component], t);
        }
    }
    result.ValueSamples.push_back(std::move(sample));
}

void SampleAnimationKeyTrack(const TimelineTrack& track, uint32 trackIndex, float32 time, TimelineEvaluationResult& result)
{
    if (track.AnimationKeys.empty())
        return;

    const TimelineAnimationKey* active = nullptr;
    uint32 activeIndex = 0;
    for (uint32 keyIndex = 0; keyIndex < static_cast<uint32>(track.AnimationKeys.size()); ++keyIndex)
    {
        const TimelineAnimationKey& key = track.AnimationKeys[keyIndex];
        if (key.Time <= time)
        {
            active = &key;
            activeIndex = keyIndex;
        }
        else
            break;
    }
    if (!active)
        return;

    TimelineClipSample sample;
    sample.TrackIndex = trackIndex;
    sample.TrackType = TimelineTrackType::Animation;
    sample.Source = TimelineClipSource::AnimationKey;
    sample.SourceIndex = activeIndex;
    sample.ClipGuid = active->AnimationGuid;
    sample.ClipAssetType = AssetType::Animation;
    sample.LocalTime = std::max(0.0f, (time - active->Time) * std::max(0.0f, active->SpeedScale));
    sample.Weight = 1.0f;
    result.ActiveClips.push_back(std::move(sample));
}

void SampleClipTrack(const TimelineTrack& track, uint32 trackIndex, float32 time, TimelineEvaluationResult& result)
{
    for (uint32 clipIndex = 0; clipIndex < static_cast<uint32>(track.Clips.size()); ++clipIndex)
    {
        const TimelineClip& clip = track.Clips[clipIndex];
        if (clip.Muted)
            continue;

        const float32 length = std::max(0.0f, clip.OutTime - clip.InTime);
        const float32 clipStart = clip.OffsetOnTimeline;
        const float32 clipEnd = clipStart + length;
        if (length <= 0.0f || time < clipStart || time > clipEnd)
            continue;

        const float32 elapsed = time - clipStart;
        const float32 remaining = clipEnd - time;
        float32 weight = 1.0f;
        if (clip.FadeInDuration > 0.0f)
            weight = std::min(weight, elapsed / clip.FadeInDuration);
        if (clip.FadeOutDuration > 0.0f)
            weight = std::min(weight, remaining / clip.FadeOutDuration);

        TimelineClipSample sample;
        sample.TrackIndex = trackIndex;
        sample.TrackType = track.Type;
        sample.Source = TimelineClipSource::Clip;
        sample.SourceIndex = clipIndex;
        sample.ClipGuid = clip.ClipGuid;
        sample.ClipAssetType = clip.ClipAssetType;
        sample.LocalTime = clip.InTime + elapsed;
        sample.Weight = Math::Clamp01(weight);
        result.ActiveClips.push_back(std::move(sample));
    }
}

} // namespace

const char* TimelineTrackTypeToString(TimelineTrackType type)
{
    switch (type)
    {
        case TimelineTrackType::Animation: return "animation";
        case TimelineTrackType::Audio: return "audio";
        case TimelineTrackType::Property: return "property";
        case TimelineTrackType::Position3D: return "position3d";
        case TimelineTrackType::Rotation3D: return "rotation3d";
        case TimelineTrackType::Scale3D: return "scale3d";
        case TimelineTrackType::BlendShape: return "blendShape";
        case TimelineTrackType::Method: return "method";
        case TimelineTrackType::Event: return "event";
        case TimelineTrackType::Bezier: return "bezier";
    }
    return "animation";
}

uint8 TimelineTrackTypeComponentCount(TimelineTrackType type)
{
    switch (type)
    {
        case TimelineTrackType::Position3D:
        case TimelineTrackType::Scale3D:
            return 3;
        case TimelineTrackType::Rotation3D:
            return 4;
        case TimelineTrackType::Property:
        case TimelineTrackType::BlendShape:
        case TimelineTrackType::Bezier:
            return 1;
        default:
            return 0;
    }
}

bool TimelineTrackTypeUsesValueKeys(TimelineTrackType type)
{
    return type == TimelineTrackType::Property ||
           type == TimelineTrackType::Position3D ||
           type == TimelineTrackType::Rotation3D ||
           type == TimelineTrackType::Scale3D ||
           type == TimelineTrackType::BlendShape ||
           type == TimelineTrackType::Bezier;
}

bool TimelineTrackTypeUsesClips(TimelineTrackType type)
{
    return type == TimelineTrackType::Animation || type == TimelineTrackType::Audio;
}

bool TimelineTrackTypeUsesAudioKeys(TimelineTrackType type)
{
    return type == TimelineTrackType::Audio;
}

bool TimelineTrackTypeUsesAnimationKeys(TimelineTrackType type)
{
    return type == TimelineTrackType::Animation;
}

const std::string& GetTimelineClipName(const Timeline& timeline, const TimelineClipSample& sample)
{
    const TimelineTrack& track = timeline.Tracks[sample.TrackIndex];
    if (sample.Source == TimelineClipSource::AnimationKey)
        return track.AnimationKeys[sample.SourceIndex].AnimationName;
    return track.Clips[sample.SourceIndex].Name;
}

float32 GetTimelineDuration(const Timeline& timeline)
{
    float32 duration = 0.0f;
    for (const auto& track : timeline.Tracks)
    {
        for (const auto& key : track.ValueKeys)
            duration = std::max(duration, key.Time);
        for (const auto& key : track.MethodKeys)
            duration = std::max(duration, key.Time);
        for (const auto& key : track.AudioKeys)
            duration = std::max(duration, key.Time);
        for (const auto& key : track.AnimationKeys)
            duration = std::max(duration, key.Time);
        for (const auto& marker : track.Markers)
            duration = std::max(duration, marker.Time);
        for (const auto& clip : track.Clips)
            duration = std::max(duration, clip.OffsetOnTimeline + std::max(0.0f, clip.OutTime - clip.InTime));
    }
    return duration;
}

void EvaluateTimeline(const Timeline& timeline,
                      float32 previousTime,
                      float32 currentTime,
                      TimelineEvaluationResult& outResult,
                      const TimelineEvaluateOptions& options)
{
    outResult.ValueSamples.clear();
    outResult.MethodEvents.clear();
    outResult.AudioEvents.clear();
    outResult.ActiveClips.clear();
    const float32 duration = options.DurationOverride > 0.0f ? options.DurationOverride : GetTimelineDuration(timeline);
    const float32 sampleTime = options.Loop ? Math::Wrap(currentTime, duration) : currentTime;

    for (uint32 trackIndex = 0; trackIndex < static_cast<uint32>(timeline.Tracks.size()); ++trackIndex)
    {
        const TimelineTrack& track = timeline.Tracks[trackIndex];
        if (!track.Enabled)
            continue;

        if (TimelineTrackTypeUsesValueKeys(track.Type))
            SampleValueTrack(track, trackIndex, sampleTime, outResult);

        if (TimelineTrackTypeUsesClips(track.Type))
            SampleClipTrack(track, trackIndex, sampleTime, outResult);

        if (TimelineTrackTypeUsesAnimationKeys(track.Type))
            SampleAnimationKeyTrack(track, trackIndex, sampleTime, outResult);

        if (track.Type == TimelineTrackType::Method || track.Type == TimelineTrackType::Event)
        {
            for (const auto& key : track.MethodKeys)
            {
                if (!IsTrackEventInRange(key.Time, previousTime, currentTime, duration, options.Loop))
                    continue;
                TimelineMethodEvent event;
                event.TrackIndex = trackIndex;
                event.TrackType = track.Type;
                event.TrackName = track.Name;
                event.Time = key.Time;
                event.MethodName = key.MethodName;
                event.Arguments = key.Arguments;
                event.TypedArguments = key.TypedArguments;
                outResult.MethodEvents.push_back(std::move(event));
            }
        }
        if (TimelineTrackTypeUsesAudioKeys(track.Type))
        {
            for (const auto& key : track.AudioKeys)
            {
                if (!IsTrackEventInRange(key.Time, previousTime, currentTime, duration, options.Loop))
                    continue;
                TimelineAudioEvent event;
                event.TrackIndex = trackIndex;
                event.TrackName = track.Name;
                event.Time = key.Time;
                event.AudioGuid = key.AudioGuid;
                event.SourcePath = key.SourcePath;
                event.Name = key.Name;
                event.StartOffset = key.StartOffset;
                event.EndOffset = key.EndOffset;
                event.VolumeDb = key.VolumeDb;
                event.PitchScale = key.PitchScale;
                event.UseBlend = track.UseBlend;
                outResult.AudioEvents.push_back(std::move(event));
            }
        }
    }
}

} // namespace Animation
} // namespace GameEngine
