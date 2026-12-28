#include "Panels/TimeComposite/TimeCompositeTimelineBridge.h"

#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineSerializer.h"
#include "AssetCore/GuidJson.h"
#include "Panels/TimeComposite/TimeCompositeModel.h"
#include "Serialization/JsonRead.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

using namespace Animation;

// The type of a video track in the file. The run time has no such type.
constexpr const char* kVideoTrackType = "video";

TimelineTrackType MapCompositeTrackType(CompositeTrackType type)
{
    switch (type)
    {
    case CompositeTrackType::Animation: return TimelineTrackType::Animation;
    case CompositeTrackType::Audio: return TimelineTrackType::Audio;
    case CompositeTrackType::Property: return TimelineTrackType::Property;
    case CompositeTrackType::Position3D: return TimelineTrackType::Position3D;
    case CompositeTrackType::Rotation3D: return TimelineTrackType::Rotation3D;
    case CompositeTrackType::Scale3D: return TimelineTrackType::Scale3D;
    case CompositeTrackType::BlendShape: return TimelineTrackType::BlendShape;
    case CompositeTrackType::Method: return TimelineTrackType::Method;
    case CompositeTrackType::Event: return TimelineTrackType::Event;
    case CompositeTrackType::Bezier: return TimelineTrackType::Bezier;
    case CompositeTrackType::Video:
        return TimelineTrackType::Animation;
    }
    return TimelineTrackType::Animation;
}

CompositeTrackType MapTimelineTrackType(TimelineTrackType type)
{
    switch (type)
    {
    case TimelineTrackType::Animation: return CompositeTrackType::Animation;
    case TimelineTrackType::Audio: return CompositeTrackType::Audio;
    case TimelineTrackType::Property: return CompositeTrackType::Property;
    case TimelineTrackType::Position3D: return CompositeTrackType::Position3D;
    case TimelineTrackType::Rotation3D: return CompositeTrackType::Rotation3D;
    case TimelineTrackType::Scale3D: return CompositeTrackType::Scale3D;
    case TimelineTrackType::BlendShape: return CompositeTrackType::BlendShape;
    case TimelineTrackType::Method: return CompositeTrackType::Method;
    case TimelineTrackType::Event: return CompositeTrackType::Event;
    case TimelineTrackType::Bezier: return CompositeTrackType::Bezier;
    }
    return CompositeTrackType::Animation;
}

TimelineBezierHandleMode MapHandleMode(CompositeBezierHandleMode mode)
{
    switch (mode)
    {
    case CompositeBezierHandleMode::Free: return TimelineBezierHandleMode::Free;
    case CompositeBezierHandleMode::Linear: return TimelineBezierHandleMode::Linear;
    case CompositeBezierHandleMode::Mirrored: return TimelineBezierHandleMode::Mirrored;
    case CompositeBezierHandleMode::Balanced:
    default:
        return TimelineBezierHandleMode::Balanced;
    }
}

CompositeBezierHandleMode MapHandleMode(TimelineBezierHandleMode mode)
{
    switch (mode)
    {
    case TimelineBezierHandleMode::Free: return CompositeBezierHandleMode::Free;
    case TimelineBezierHandleMode::Linear: return CompositeBezierHandleMode::Linear;
    case TimelineBezierHandleMode::Mirrored: return CompositeBezierHandleMode::Mirrored;
    case TimelineBezierHandleMode::Balanced:
    default:
        return CompositeBezierHandleMode::Balanced;
    }
}

TimelineTrackUpdateMode MapUpdateMode(CompositeTrackUpdateMode mode)
{
    switch (mode)
    {
    case CompositeTrackUpdateMode::Discrete: return TimelineTrackUpdateMode::Discrete;
    case CompositeTrackUpdateMode::Capture: return TimelineTrackUpdateMode::Capture;
    case CompositeTrackUpdateMode::Continuous:
    default:
        return TimelineTrackUpdateMode::Continuous;
    }
}

CompositeTrackUpdateMode MapUpdateMode(TimelineTrackUpdateMode mode)
{
    switch (mode)
    {
    case TimelineTrackUpdateMode::Discrete: return CompositeTrackUpdateMode::Discrete;
    case TimelineTrackUpdateMode::Capture: return CompositeTrackUpdateMode::Capture;
    case TimelineTrackUpdateMode::Continuous:
    default:
        return CompositeTrackUpdateMode::Continuous;
    }
}

TimelineTrackInterpolation MapInterpolation(CompositeTrackInterpolation interpolation)
{
    switch (interpolation)
    {
    case CompositeTrackInterpolation::Nearest: return TimelineTrackInterpolation::Nearest;
    case CompositeTrackInterpolation::Cubic: return TimelineTrackInterpolation::Cubic;
    case CompositeTrackInterpolation::Linear:
    default:
        return TimelineTrackInterpolation::Linear;
    }
}

CompositeTrackInterpolation MapInterpolation(TimelineTrackInterpolation interpolation)
{
    switch (interpolation)
    {
    case TimelineTrackInterpolation::Nearest: return CompositeTrackInterpolation::Nearest;
    case TimelineTrackInterpolation::Cubic: return CompositeTrackInterpolation::Cubic;
    case TimelineTrackInterpolation::Linear:
    default:
        return CompositeTrackInterpolation::Linear;
    }
}

void CopyClipToRuntime(const CompositeClip& src, TimelineClip& dst)
{
    dst.ClipGuid = src.clipGuid;
    dst.ClipAssetType = src.assetType;
    dst.Name = src.name;
    dst.SourcePath = src.sourcePath;
    dst.OffsetOnTimeline = src.offsetOnTimeline;
    dst.InTime = src.inTime;
    dst.OutTime = src.outTime;
    dst.Muted = src.muted;
    dst.FadeInDuration = src.fadeInDuration;
    dst.FadeOutDuration = src.fadeOutDuration;
    dst.Markers.clear();
    dst.Markers.reserve(src.markers.size());
    for (const auto& marker : src.markers)
    {
        Animation::TimelineMarker m;
        m.Time = marker.time;
        m.Name = marker.name;
        dst.Markers.push_back(std::move(m));
    }
}

void CopyClipToComposite(const TimelineClip& src, CompositeClip& dst)
{
    dst.clipGuid = src.ClipGuid;
    dst.assetType = src.ClipAssetType;
    dst.name = src.Name;
    dst.sourcePath = src.SourcePath;
    dst.offsetOnTimeline = src.OffsetOnTimeline;
    dst.inTime = src.InTime;
    dst.outTime = src.OutTime;
    dst.muted = src.Muted;
    dst.fadeInDuration = src.FadeInDuration;
    dst.fadeOutDuration = src.FadeOutDuration;
    dst.markers.clear();
    dst.markers.reserve(src.Markers.size());
    for (const auto& marker : src.Markers)
    {
        ::GameEngine::TimelineMarker m;
        m.time = marker.Time;
        m.name = marker.Name;
        dst.markers.push_back(std::move(m));
    }
}

void CopyTrackToRuntime(const CompositeTrack& src, TimelineTrack& dst)
{
    dst.Type = MapCompositeTrackType(src.type);
    dst.Name = src.name;
    dst.TargetPath = src.targetPath;
    dst.PropertyPath = src.propertyPath;
    dst.UpdateMode = MapUpdateMode(src.updateMode);
    dst.Interpolation = MapInterpolation(src.interpolation);
    dst.LoopWrap = src.loopWrap;
    dst.Enabled = src.enabled;
    dst.Imported = src.imported;
    dst.UseBlend = src.useBlend;
    dst.Color = src.color;

    dst.Clips.clear();
    for (const auto& clip : src.clips)
    {
        TimelineClip runtimeClip;
        CopyClipToRuntime(clip, runtimeClip);
        dst.Clips.push_back(std::move(runtimeClip));
    }

    dst.ValueKeys.clear();
    for (const auto& key : src.valueKeys)
    {
        TimelineValueKey runtimeKey;
        runtimeKey.Time = key.time;
        runtimeKey.ComponentCount = key.componentCount;
        for (uint8_t i = 0; i < 4; ++i)
            runtimeKey.Value[i] = key.value[i];
        runtimeKey.Label = key.label;
        runtimeKey.InHandle[0] = key.inHandle[0];
        runtimeKey.InHandle[1] = key.inHandle[1];
        runtimeKey.OutHandle[0] = key.outHandle[0];
        runtimeKey.OutHandle[1] = key.outHandle[1];
        runtimeKey.HandleMode = MapHandleMode(key.handleMode);
        dst.ValueKeys.push_back(std::move(runtimeKey));
    }

    dst.MethodKeys.clear();
    for (const auto& key : src.methodKeys)
    {
        TimelineMethodKey runtimeKey;
        runtimeKey.Time = key.time;
        runtimeKey.MethodName = key.methodName;
        runtimeKey.Arguments = key.arguments;
        for (const auto& arg : key.typedArguments)
        {
            TimelineMethodArgument typed;
            typed.Type = arg.type;
            typed.Value = arg.value;
            runtimeKey.TypedArguments.push_back(std::move(typed));
        }
        dst.MethodKeys.push_back(std::move(runtimeKey));
    }

    dst.AudioKeys.clear();
    for (const auto& key : src.audioKeys)
    {
        TimelineAudioKey runtimeKey;
        runtimeKey.Time = key.time;
        runtimeKey.AudioGuid = key.audioGuid;
        runtimeKey.SourcePath = key.sourcePath;
        runtimeKey.Name = key.name;
        runtimeKey.StartOffset = key.startOffset;
        runtimeKey.EndOffset = key.endOffset;
        runtimeKey.VolumeDb = key.volumeDb;
        runtimeKey.PitchScale = key.pitchScale;
        dst.AudioKeys.push_back(std::move(runtimeKey));
    }

    dst.AnimationKeys.clear();
    for (const auto& key : src.animationKeys)
    {
        TimelineAnimationKey runtimeKey;
        runtimeKey.Time = key.time;
        runtimeKey.AnimationName = key.animationName;
        runtimeKey.AnimationGuid = key.animationGuid;
        runtimeKey.SourcePath = key.sourcePath;
        runtimeKey.SpeedScale = key.speedScale;
        dst.AnimationKeys.push_back(std::move(runtimeKey));
    }

    dst.Markers.clear();
    for (const auto& marker : src.markers)
    {
        Animation::TimelineMarker runtimeMarker;
        runtimeMarker.Time = marker.time;
        runtimeMarker.Name = marker.name;
        dst.Markers.push_back(std::move(runtimeMarker));
    }
}

void CopyTrackToComposite(const TimelineTrack& src, CompositeTrack& dst)
{
    dst.type = MapTimelineTrackType(src.Type);
    dst.name = src.Name;
    dst.targetPath = src.TargetPath;
    dst.propertyPath = src.PropertyPath;
    dst.updateMode = MapUpdateMode(src.UpdateMode);
    dst.interpolation = MapInterpolation(src.Interpolation);
    dst.loopWrap = src.LoopWrap;
    dst.enabled = src.Enabled;
    dst.imported = src.Imported;
    dst.useBlend = src.UseBlend;
    dst.color = src.Color;

    dst.clips.clear();
    for (const auto& clip : src.Clips)
    {
        CompositeClip compositeClip;
        CopyClipToComposite(clip, compositeClip);
        dst.clips.push_back(std::move(compositeClip));
    }

    dst.valueKeys.clear();
    for (const auto& key : src.ValueKeys)
    {
        CompositeValueKey compositeKey;
        compositeKey.time = key.Time;
        compositeKey.componentCount = key.ComponentCount;
        for (uint8_t i = 0; i < 4; ++i)
            compositeKey.value[i] = key.Value[i];
        compositeKey.label = key.Label;
        compositeKey.inHandle[0] = key.InHandle[0];
        compositeKey.inHandle[1] = key.InHandle[1];
        compositeKey.outHandle[0] = key.OutHandle[0];
        compositeKey.outHandle[1] = key.OutHandle[1];
        compositeKey.handleMode = MapHandleMode(key.HandleMode);
        dst.valueKeys.push_back(std::move(compositeKey));
    }

    dst.methodKeys.clear();
    for (const auto& key : src.MethodKeys)
    {
        CompositeMethodKey compositeKey;
        compositeKey.time = key.Time;
        compositeKey.methodName = key.MethodName;
        compositeKey.arguments = key.Arguments;
        for (const auto& arg : key.TypedArguments)
            compositeKey.typedArguments.push_back({arg.Type, arg.Value});
        dst.methodKeys.push_back(std::move(compositeKey));
    }

    dst.audioKeys.clear();
    for (const auto& key : src.AudioKeys)
    {
        CompositeAudioKey compositeKey;
        compositeKey.time = key.Time;
        compositeKey.audioGuid = key.AudioGuid;
        compositeKey.sourcePath = key.SourcePath;
        compositeKey.name = key.Name;
        compositeKey.startOffset = key.StartOffset;
        compositeKey.endOffset = key.EndOffset;
        compositeKey.volumeDb = key.VolumeDb;
        compositeKey.pitchScale = key.PitchScale;
        dst.audioKeys.push_back(std::move(compositeKey));
    }

    dst.animationKeys.clear();
    for (const auto& key : src.AnimationKeys)
    {
        CompositeAnimationKey compositeKey;
        compositeKey.time = key.Time;
        compositeKey.animationName = key.AnimationName;
        compositeKey.animationGuid = key.AnimationGuid;
        compositeKey.sourcePath = key.SourcePath;
        compositeKey.speedScale = key.SpeedScale;
        dst.animationKeys.push_back(std::move(compositeKey));
    }

    dst.markers.clear();
    for (const auto& marker : src.Markers)
    {
        ::GameEngine::TimelineMarker compositeMarker;
        compositeMarker.time = marker.Time;
        compositeMarker.name = marker.Name;
        dst.markers.push_back(std::move(compositeMarker));
    }
}

using Serialization::JsonFieldReader;

// The fields that only the editor reads. The next save would drop another field, so the reader refuses the file.
constexpr std::array<std::string_view, 1> kEditorOnlyFields = {"videoTracks"};
constexpr std::array<std::string_view, 2> kEditorOnlyTrackFields = {"syncLinkedVideo", "syncMode"};
constexpr std::array<std::string_view, 2> kEditorOnlyClipFields = {"linkedMediaGroupGuid", "linkedMediaOffsetSeconds"};
constexpr std::array<std::string_view, 18> kVideoTrackFields = {
    "type", "row", "name", "targetPath", "propertyPath", "color", "enabled", "imported", "updateMode", "interpolation",
    "loopWrap", "useBlend", "markers", "clips", "valueKeys", "methodKeys", "audioKeys", "animationKeys"};
constexpr std::array<std::string_view, 12> kVideoClipFields = {
    "clipGuid", "name", "sourcePath", "linkedMediaGroupGuid", "linkedMediaOffsetSeconds", "offsetOnTimeline", "inTime",
    "outTime", "muted", "fadeInDuration", "fadeOutDuration", "markers"};

void WriteMediaLink(const CompositeClip& clip, nlohmann::json& object)
{
    object["linkedMediaGroupGuid"] = clip.linkedMediaGroupGuid.ToString();
    object["linkedMediaOffsetSeconds"] = clip.linkedMediaOffsetSeconds;
}

void ReadMediaLink(JsonFieldReader& reader, const nlohmann::json& object, CompositeClip& clip)
{
    clip.linkedMediaGroupGuid = ReadGuid(reader, object, "linkedMediaGroupGuid");
    reader.Read(object, "linkedMediaOffsetSeconds", clip.linkedMediaOffsetSeconds);
}

// Adds to `out`, the object of `track` in the file, how its clips follow the video that they are linked to.
void WriteEditorOnlyParts(const CompositeTrack& track, nlohmann::json& out)
{
    if (!track.syncLinkedVideo || track.mediaSyncMode != CompositeMediaSyncMode::Lock)
        out["editorOnly"] = {{"syncLinkedVideo", track.syncLinkedVideo},
                             {"syncMode", CompositeMediaSyncModeToString(track.mediaSyncMode)}};
    for (std::size_t index = 0; index < track.clips.size(); ++index)
        if (!track.clips[index].linkedMediaGroupGuid.IsNull() || track.clips[index].linkedMediaOffsetSeconds != 0.0f)
            WriteMediaLink(track.clips[index], out["clips"][index]["editorOnly"]);
}

// Reads what WriteEditorOnlyParts wrote to `object`, the track with the name `context` in the file. `track` holds the
// same clips already.
void ReadEditorOnlyParts(JsonFieldReader& reader, const nlohmann::json& object, const std::string& context,
                         CompositeTrack& track)
{
    if (const auto part = object.find("editorOnly"); part != object.end())
    {
        reader.SetContext(context + ".editorOnly.");
        reader.RefuseUnknownFields(*part, kEditorOnlyTrackFields, "the editor's part of a track");
        reader.Read(*part, "syncLinkedVideo", track.syncLinkedVideo);
        std::string mode = CompositeMediaSyncModeToString(track.mediaSyncMode);
        reader.Read(*part, "syncMode", mode);
        track.mediaSyncMode = CompositeMediaSyncModeFromString(mode);
        if (!reader.Refused() && mode != CompositeMediaSyncModeToString(track.mediaSyncMode))
            reader.RefuseText(mode, "syncMode", "\"lock\" or \"keepOffset\"");
    }
    for (std::size_t index = 0; index < track.clips.size(); ++index)
    {
        const nlohmann::json& clip = object["clips"][index];
        const auto part = clip.find("editorOnly");
        if (part == clip.end())
            continue;
        reader.SetContext(std::format("{}.clips[{}].editorOnly.", context, index));
        reader.RefuseUnknownFields(*part, kEditorOnlyClipFields, "the editor's part of a clip");
        ReadMediaLink(reader, *part, track.clips[index]);
    }
}

bool IsPlayed(const CompositeTrack& track)
{
    return track.type != CompositeTrackType::Video;
}

// A video track has the form of the other tracks but for its type, and its clips hold their link beside the other fields. It
// has its row in the window when one of them does not stand behind all other tracks.
nlohmann::json WriteVideoTracks(const TimeCompositeModel& model)
{
    Timeline videos;
    std::vector<const CompositeTrack*> tracks;
    const bool isBehind = std::ranges::is_partitioned(model.tracks, IsPlayed);
    for (const CompositeTrack& track : model.tracks)
    {
        if (IsPlayed(track))
            continue;
        CopyTrackToRuntime(track, videos.Tracks.emplace_back());
        tracks.push_back(&track);
    }
    nlohmann::json out = std::move(SaveTimelineToJson(videos)["tracks"]);
    for (std::size_t index = 0; index < tracks.size(); ++index)
    {
        nlohmann::json& object = out[index];
        object["type"] = kVideoTrackType;
        if (!isBehind)
            object["row"] = tracks[index] - model.tracks.data();
        // A video track without this field has the default color. Each other track has 0 then, which is no tint.
        if (tracks[index]->color == kDefaultSequencerRowColorArgb)
            object.erase("color");
        else
            object["color"] = tracks[index]->color;
        for (std::size_t clip = 0; clip < tracks[index]->clips.size(); ++clip)
        {
            object["clips"][clip].erase("assetType");
            WriteMediaLink(tracks[index]->clips[clip], object["clips"][clip]);
        }
    }
    return out;
}

// Adds the video tracks in `list` to `model`. This function checks the names of the fields and reads the links. The reader of
// the other tracks checks the other values.
void ReadVideoTracks(JsonFieldReader& reader, const nlohmann::json& list, TimeCompositeModel& model, std::string& outError)
{
    // A track without a row stands behind all others.
    struct VideoRow
    {
        uint32 Row = std::numeric_limits<uint32>::max();
        CompositeTrack Track;
    };
    nlohmann::json tracks = list;
    std::vector<VideoRow> rows;
    for (std::size_t index = 0; index < tracks.size() && !reader.Refused(); ++index)
    {
        nlohmann::json& object = tracks[index];
        VideoRow& row = rows.emplace_back();
        std::vector<CompositeClip>& links = row.Track.clips;
        const std::string context = std::format("editorOnly.videoTracks[{}]", index);
        reader.SetContext(context + ".");
        reader.RefuseUnknownFields(object, kVideoTrackFields, "a video track");
        std::string type = kVideoTrackType;
        reader.Read(object, "type", type);
        if (reader.Refused())
            return;
        if (type != kVideoTrackType)
            reader.RefuseText(type, "type", "\"video\"");
        reader.Read(object, "row", row.Row);
        object.erase("type");
        object.erase("row");
        const auto clips = object.find("clips");
        if (clips == object.end() || !clips->is_array())
            continue;
        for (nlohmann::json& clip : *clips)
        {
            reader.SetContext(std::format("{}.clips[{}].", context, links.size()));
            reader.RefuseUnknownFields(clip, kVideoClipFields, "a clip of a video track");
            ReadMediaLink(reader, clip, links.emplace_back());
            if (reader.Refused())
                return;
            for (const std::string_view field : kEditorOnlyClipFields)
                clip.erase(std::string(field));
        }
    }
    Timeline videos;
    if (reader.Refused())
        return;
    if (!LoadTimelineFromJson({{"tracks", tracks}}, videos, &outError))
    {
        outError = "editorOnly.videoTracks: " + outError;
        return;
    }
    for (std::size_t index = 0; index < videos.Tracks.size(); ++index)
    {
        CompositeTrack track;
        CopyTrackToComposite(videos.Tracks[index], track);
        track.type = CompositeTrackType::Video;
        if (!tracks[index].contains("color"))
            track.color = kDefaultSequencerRowColorArgb;
        for (std::size_t clip = 0; clip < track.clips.size(); ++clip)
        {
            const CompositeClip& link = rows[index].Track.clips[clip];
            track.clips[clip].linkedMediaGroupGuid = link.linkedMediaGroupGuid;
            track.clips[clip].linkedMediaOffsetSeconds = link.linkedMediaOffsetSeconds;
        }
        rows[index].Track = std::move(track);
    }
    // From the first row down: the tracks above a row are there when it gets its place.
    std::ranges::stable_sort(rows, {}, &VideoRow::Row);
    for (VideoRow& row : rows)
    {
        const std::size_t place = std::min<std::size_t>(row.Row, model.tracks.size());
        model.tracks.insert(model.tracks.begin() + static_cast<std::ptrdiff_t>(place), std::move(row.Track));
    }
}

} // namespace

nlohmann::json SaveTimelineDocumentFromCompositeModel(const TimeCompositeModel& model)
{
    Timeline played;
    std::vector<const CompositeTrack*> tracks;
    for (const CompositeTrack& track : model.tracks)
    {
        if (!IsPlayed(track))
            continue;
        CopyTrackToRuntime(track, played.Tracks.emplace_back());
        tracks.push_back(&track);
    }
    nlohmann::json doc = SaveTimelineToJson(played);
    for (std::size_t index = 0; index < tracks.size(); ++index)
        WriteEditorOnlyParts(*tracks[index], doc["tracks"][index]);
    if (nlohmann::json videoTracks = WriteVideoTracks(model); !videoTracks.empty())
        doc["editorOnly"]["videoTracks"] = std::move(videoTracks);
    return doc;
}

bool LoadCompositeModelFromTimelineDocument(const nlohmann::json& doc, TimeCompositeModel& outModel, std::string* outError)
{
    std::string error;
    Timeline played;
    TimeCompositeModel model;
    JsonFieldReader reader;
    if (LoadTimelineFromJson(doc, played, &error))
    {
        for (std::size_t index = 0; index < played.Tracks.size(); ++index)
        {
            CopyTrackToComposite(played.Tracks[index], model.tracks.emplace_back());
            ReadEditorOnlyParts(reader, doc["tracks"][index], std::format("tracks[{}]", index), model.tracks.back());
        }
        if (const auto editorOnly = doc.find("editorOnly"); editorOnly != doc.end())
        {
            reader.SetContext("editorOnly.");
            reader.RefuseUnknownFields(*editorOnly, kEditorOnlyFields, "the editor's part of a timeline");
            const auto videoTracks = editorOnly->find("videoTracks");
            if (!reader.Refused() && videoTracks != editorOnly->end())
            {
                if (videoTracks->is_array())
                    ReadVideoTracks(reader, *videoTracks, model, error);
                else
                    reader.RefuseValue(*videoTracks, "videoTracks", "[...]");
            }
        }
    }
    if (reader.Refused())
        error = reader.Refusal();
    if (!error.empty())
    {
        if (outError)
            *outError = std::move(error);
        return false;
    }
    outModel = std::move(model);
    return true;
}

} // namespace GameEngine::Editor
