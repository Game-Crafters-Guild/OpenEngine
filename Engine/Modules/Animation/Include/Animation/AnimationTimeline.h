#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Types/Types.h"

#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine
{
namespace Animation
{

inline constexpr const char* kTransformRotationPropertyPath = "Transform.rotation";

enum class TimelineTrackType : uint8
{
    Animation,
    Audio,
    Property,
    Position3D,
    Rotation3D,
    Scale3D,
    BlendShape,
    Method,
    Event,
    Bezier
};

enum class TimelineTrackUpdateMode : uint8
{
    Continuous,
    Discrete,
    Capture
};

enum class TimelineTrackInterpolation : uint8
{
    Nearest,
    Linear,
    Cubic
};

enum class TimelineBezierHandleMode : uint8
{
    Free,
    Linear,
    Balanced,
    Mirrored
};

struct TimelineMarker
{
    float32 Time = 0.0f;
    std::string Name;
};

struct TimelineValueKey
{
    float32 Time = 0.0f;
    // Position3D/Scale3D: x,y,z.
    // Rotation (Rotation3D, or Property/Bezier Transform.rotation):
    //   ComponentCount 4 — quaternion x,y,z,w, slerped on sample.
    //   ComponentCount 3 — Euler XYZ in degrees, lerped per-component.
    // Timeline playback consumes both layouts.
    Mathematics::Vector4 Value;
    uint8 ComponentCount = 1;
    std::string Label;
    // Bezier handles, as offsets from the key: x in seconds, y in the unit of the value.
    Mathematics::Vector2 InHandle{-0.1f, 0.0f};
    Mathematics::Vector2 OutHandle{0.1f, 0.0f};
    TimelineBezierHandleMode HandleMode = TimelineBezierHandleMode::Balanced;
};

struct TimelineMethodArgument
{
    std::string Type = "string";
    std::string Value;
};

struct TimelineMethodKey
{
    float32 Time = 0.0f;
    std::string MethodName;
    std::string Arguments;
    std::vector<TimelineMethodArgument> TypedArguments;
};

struct TimelineAudioKey
{
    float32 Time = 0.0f;
    GUID AudioGuid;
    std::filesystem::path SourcePath;
    std::string Name;
    float32 StartOffset = 0.0f;
    float32 EndOffset = 0.0f;
    float32 VolumeDb = 0.0f;
    float32 PitchScale = 1.0f;
};

struct TimelineAnimationKey
{
    float32 Time = 0.0f;
    std::string AnimationName;
    GUID AnimationGuid;
    std::filesystem::path SourcePath;
    float32 SpeedScale = 1.0f;
};

struct TimelineClip
{
    GUID ClipGuid;
    AssetType ClipAssetType = AssetType::Animation;
    std::string Name;
    std::filesystem::path SourcePath;
    float32 OffsetOnTimeline = 0.0f;
    float32 InTime = 0.0f;
    float32 OutTime = 0.0f;
    bool Muted = false;
    float32 FadeInDuration = 0.0f;
    float32 FadeOutDuration = 0.0f;
    std::vector<TimelineMarker> Markers;
};

struct TimelineTrack
{
    TimelineTrackType Type = TimelineTrackType::Animation;
    std::string Name;
    std::string TargetPath;
    std::string PropertyPath;
    std::vector<TimelineClip> Clips;
    std::vector<TimelineValueKey> ValueKeys;
    std::vector<TimelineMethodKey> MethodKeys;
    std::vector<TimelineAudioKey> AudioKeys;
    std::vector<TimelineAnimationKey> AnimationKeys;
    std::vector<TimelineMarker> Markers;
    TimelineTrackUpdateMode UpdateMode = TimelineTrackUpdateMode::Continuous;
    TimelineTrackInterpolation Interpolation = TimelineTrackInterpolation::Linear;
    bool LoopWrap = true;
    bool Enabled = true;
    bool Imported = false;
    bool UseBlend = true;
    uint32 Color = 0;
};

struct Timeline
{
    int32 SchemaVersion = 1;
    std::vector<TimelineTrack> Tracks;
};

/// A timeline that a TimelineAsset compiles once from its file. It does not change: a reload of
/// the file makes a new one.
struct CompiledTimeline
{
    Timeline Content;        ///< Checked; keys sorted by time, and keys at one time in file order.
    float32 Duration = 0.0f; ///< GetTimelineDuration(Content), in seconds.
};

struct TimelineEvaluateOptions
{
    bool Loop = false;
    float32 DurationOverride = 0.0f;
};

/// The value of one value track at the sample time. It names its track by index and holds no copy of the
/// track's strings: read the name and the paths from the timeline that the evaluation read.
struct TimelineValueSample
{
    uint32 TrackIndex = 0; ///< Index in Timeline::Tracks of the evaluated timeline.
    TimelineTrackType TrackType = TimelineTrackType::Property;
    // Same layout as TimelineValueKey::Value.
    Mathematics::Vector4 Value;
    uint8 ComponentCount = 1;
};

struct TimelineMethodEvent
{
    uint32 TrackIndex = 0;
    TimelineTrackType TrackType = TimelineTrackType::Method;
    std::string TrackName;
    float32 Time = 0.0f;
    std::string MethodName;
    std::string Arguments;
    std::vector<TimelineMethodArgument> TypedArguments;
};

struct TimelineAudioEvent
{
    uint32 TrackIndex = 0;
    std::string TrackName;
    float32 Time = 0.0f;
    GUID AudioGuid;
    std::filesystem::path SourcePath;
    std::string Name;
    float32 StartOffset = 0.0f;
    float32 EndOffset = 0.0f;
    float32 VolumeDb = 0.0f;
    float32 PitchScale = 1.0f;
    bool UseBlend = true;
};

/// The list of a track that holds the clip of a TimelineClipSample.
enum class TimelineClipSource : uint8
{
    Clip,        ///< TimelineTrack::Clips
    AnimationKey ///< TimelineTrack::AnimationKeys
};

/// A clip that plays at the sample time. It names its track and its clip or animation key by index and holds
/// no copy of their strings: read the name from the timeline that the evaluation read.
struct TimelineClipSample
{
    uint32 TrackIndex = 0; ///< Index in Timeline::Tracks of the evaluated timeline.
    TimelineTrackType TrackType = TimelineTrackType::Animation;
    TimelineClipSource Source = TimelineClipSource::Clip;
    uint32 SourceIndex = 0; ///< Index in the track's Clips or AnimationKeys, as Source says.
    GUID ClipGuid;
    AssetType ClipAssetType = AssetType::Animation;
    float32 LocalTime = 0.0f;
    float32 Weight = 1.0f;
};

struct TimelineEvaluationResult
{
    std::vector<TimelineValueSample> ValueSamples;
    std::vector<TimelineMethodEvent> MethodEvents;
    std::vector<TimelineAudioEvent> AudioEvents;
    std::vector<TimelineClipSample> ActiveClips;
};

const char* TimelineTrackTypeToString(TimelineTrackType type);
uint8 TimelineTrackTypeComponentCount(TimelineTrackType type);
bool TimelineTrackTypeUsesValueKeys(TimelineTrackType type);
bool TimelineTrackTypeUsesClips(TimelineTrackType type);
bool TimelineTrackTypeUsesAudioKeys(TimelineTrackType type);
bool TimelineTrackTypeUsesAnimationKeys(TimelineTrackType type);

/// The name of the clip or the animation key that `sample` names. `timeline` is the timeline of the
/// EvaluateTimeline call that made `sample`.
const std::string& GetTimelineClipName(const Timeline& timeline, const TimelineClipSample& sample);

float32 GetTimelineDuration(const Timeline& timeline);

/// Fills `outResult` with the samples at `currentTime` and the events of the keys that the time crosses
/// from `previousTime` to `currentTime`. It clears each list of `outResult` first and keeps its capacity,
/// so a result that a caller keeps from frame to frame asks no new memory for its lists.
void EvaluateTimeline(const Timeline& timeline,
                      float32 previousTime,
                      float32 currentTime,
                      TimelineEvaluationResult& outResult,
                      const TimelineEvaluateOptions& options = {});

} // namespace Animation
} // namespace GameEngine
