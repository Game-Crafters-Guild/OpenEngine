// The words and the track types of the timeline editor, and the reader and writer of the .clipset asset format. A clip
// is named by its GUID: the file holds no clip data. TimeCompositeTimelineBridge.cpp has the .timeline format.

#include "AssetCore/GuidJson.h"
#include "Panels/LaneClipModel.h"
#include "Panels/TimeComposite/TimeCompositeModel.h"
#include "Serialization/JsonRead.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{

namespace
{

constexpr int kClipSetSchemaVersion = 1;
constexpr const char* kClipSetAssetType = "ClipSet";

void WriteKeptFields(nlohmann::json& object, const std::string& keptFields)
{
    if (!keptFields.empty())
        object.update(nlohmann::json::parse(keptFields));
}

nlohmann::json LaneMarkersToJson(const std::vector<LaneMarker>& markers)
{
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : markers)
    {
        nlohmann::json marker{{"time", m.time}, {"name", m.name}};
        WriteKeptFields(marker, m.keptFields);
        arr.push_back(std::move(marker));
    }
    return arr;
}

} // namespace

// -------- Timeline (.timeline) ----------------------------------------------

const char* CompositeTrackTypeDisplayName(CompositeTrackType type)
{
    switch (type)
    {
    case CompositeTrackType::Animation:  return "Animation Playback";
    case CompositeTrackType::Audio:      return "Audio Playback";
    case CompositeTrackType::Video:      return "Video Playback";
    case CompositeTrackType::Property:   return "Property";
    case CompositeTrackType::Position3D: return "3D Position";
    case CompositeTrackType::Rotation3D: return "3D Rotation";
    case CompositeTrackType::Scale3D:    return "3D Scale";
    case CompositeTrackType::BlendShape: return "Blend Shape";
    case CompositeTrackType::Method:     return "Call Method";
    case CompositeTrackType::Event:      return "Event";
    case CompositeTrackType::Bezier:     return "Bezier Curve";
    }
    return "Animation Playback";
}

bool CompositeTrackTypeUsesClips(CompositeTrackType type)
{
    return type == CompositeTrackType::Animation || type == CompositeTrackType::Audio || type == CompositeTrackType::Video;
}

bool CompositeTrackTypeUsesValueKeys(CompositeTrackType type)
{
    return type == CompositeTrackType::Property ||
           type == CompositeTrackType::Position3D ||
           type == CompositeTrackType::Rotation3D ||
           type == CompositeTrackType::Scale3D ||
           type == CompositeTrackType::BlendShape ||
           type == CompositeTrackType::Bezier;
}

bool CompositeTrackTypeUsesAudioKeys(CompositeTrackType type)
{
    return type == CompositeTrackType::Audio;
}

bool CompositeTrackTypeUsesMethodKeys(CompositeTrackType type)
{
    return type == CompositeTrackType::Method || type == CompositeTrackType::Event;
}

bool CompositeTrackTypeUsesAnimationKeys(CompositeTrackType type)
{
    return type == CompositeTrackType::Animation;
}

uint8_t CompositeTrackTypeComponentCount(CompositeTrackType type)
{
    switch (type)
    {
    case CompositeTrackType::Position3D:
    case CompositeTrackType::Scale3D:
        return 3u;
    case CompositeTrackType::Rotation3D:
        return 4u;
    case CompositeTrackType::Property:
    case CompositeTrackType::BlendShape:
    case CompositeTrackType::Bezier:
    case CompositeTrackType::Animation:
    case CompositeTrackType::Audio:
    case CompositeTrackType::Video:
    case CompositeTrackType::Method:
    case CompositeTrackType::Event:
        return 1u;
    }
    return 1u;
}

const char* CompositeTrackUpdateModeToString(CompositeTrackUpdateMode mode)
{
    switch (mode)
    {
    case CompositeTrackUpdateMode::Continuous: return "continuous";
    case CompositeTrackUpdateMode::Discrete:   return "discrete";
    case CompositeTrackUpdateMode::Capture:    return "capture";
    }
    return "continuous";
}

CompositeTrackUpdateMode CompositeTrackUpdateModeFromString(const std::string& value)
{
    if (value == "discrete") return CompositeTrackUpdateMode::Discrete;
    if (value == "capture") return CompositeTrackUpdateMode::Capture;
    return CompositeTrackUpdateMode::Continuous;
}

const char* CompositeTrackInterpolationToString(CompositeTrackInterpolation interpolation)
{
    switch (interpolation)
    {
    case CompositeTrackInterpolation::Nearest: return "nearest";
    case CompositeTrackInterpolation::Linear:  return "linear";
    case CompositeTrackInterpolation::Cubic:   return "cubic";
    }
    return "linear";
}

CompositeTrackInterpolation CompositeTrackInterpolationFromString(const std::string& value)
{
    if (value == "nearest") return CompositeTrackInterpolation::Nearest;
    if (value == "cubic") return CompositeTrackInterpolation::Cubic;
    return CompositeTrackInterpolation::Linear;
}

const char* CompositeBezierHandleModeToString(CompositeBezierHandleMode mode)
{
    switch (mode)
    {
    case CompositeBezierHandleMode::Free:     return "free";
    case CompositeBezierHandleMode::Linear:   return "linear";
    case CompositeBezierHandleMode::Balanced: return "balanced";
    case CompositeBezierHandleMode::Mirrored: return "mirrored";
    }
    return "balanced";
}

CompositeBezierHandleMode CompositeBezierHandleModeFromString(const std::string& value)
{
    if (value == "free") return CompositeBezierHandleMode::Free;
    if (value == "linear") return CompositeBezierHandleMode::Linear;
    if (value == "mirrored") return CompositeBezierHandleMode::Mirrored;
    return CompositeBezierHandleMode::Balanced;
}

const char* CompositeMediaSyncModeToString(CompositeMediaSyncMode mode)
{
    switch (mode)
    {
    case CompositeMediaSyncMode::Lock:       return "lock";
    case CompositeMediaSyncMode::KeepOffset: return "keepOffset";
    }
    return "lock";
}

CompositeMediaSyncMode CompositeMediaSyncModeFromString(const std::string& value)
{
    if (value == "keepOffset") return CompositeMediaSyncMode::KeepOffset;
    return CompositeMediaSyncMode::Lock;
}

// -------- ClipSet (.clipset) ------------------------------------------------

nlohmann::json SerializeLaneClipModel(const LaneClipModel& model)
{
    nlohmann::json j;
    j["schemaVersion"] = kClipSetSchemaVersion;
    j["assetType"] = kClipSetAssetType;
    nlohmann::json lanes = nlohmann::json::array();
    for (const auto& lane : model.lanes)
    {
        nlohmann::json l;
        l["name"] = lane.name;
        if (lane.color != kDefaultLaneRowColorArgb) l["color"] = lane.color;
        l["markers"] = LaneMarkersToJson(lane.markers);
        nlohmann::json clips = nlohmann::json::array();
        for (const auto& clip : lane.clips)
        {
            nlohmann::json c;
            c["clipGuid"] = clip.clipGuid.ToString();
            c["name"] = clip.name;
            c["startTimeOnLane"] = clip.startTimeOnLane;
            c["scale"] = clip.scale;
            c["sourceDuration"] = clip.sourceDuration;
            c["loopCount"] = clip.loopCount;
            c["muted"] = clip.muted;
            c["fadeInDuration"] = clip.fadeInDuration;
            c["fadeOutDuration"] = clip.fadeOutDuration;
            c["markers"] = LaneMarkersToJson(clip.markers);
            WriteKeptFields(c, clip.keptFields);
            clips.push_back(std::move(c));
        }
        l["clips"] = std::move(clips);
        WriteKeptFields(l, lane.keptFields);
        lanes.push_back(std::move(l));
    }
    j["lanes"] = std::move(lanes);
    WriteKeptFields(j, model.keptFields);
    return j;
}

namespace
{
using Serialization::JsonFieldReader;

struct ClipSetReader : JsonFieldReader
{
    std::vector<std::string> UnknownFields; // their places in the file
};

constexpr std::array<std::string_view, 3> kClipSetFields = {"schemaVersion", "assetType", "lanes"};
constexpr std::array<std::string_view, 4> kLaneFields = {"name", "color", "markers", "clips"};
constexpr std::array<std::string_view, 10> kLaneClipFields = {
    "clipGuid", "name", "startTimeOnLane", "scale", "sourceDuration", "loopCount", "muted", "fadeInDuration",
    "fadeOutDuration", "markers"};
constexpr std::array<std::string_view, 2> kLaneMarkerFields = {"time", "name"};

// The fields of `object` that `known` does not have, for `keptFields`. An `object` that is no JSON object is refused.
std::string KeepUnknownFields(ClipSetReader& reader, const nlohmann::json& object, std::span<const std::string_view> known,
                              std::string_view kind, const std::string& context)
{
    if (!object.is_object())
    {
        reader.RefuseUnknownFields(object, known, kind);
        return {};
    }
    nlohmann::json kept;
    for (const auto& field : object.items())
    {
        if (std::ranges::find(known, field.key()) != known.end())
            continue;
        kept[field.key()] = field.value();
        reader.UnknownFields.push_back(context + field.key());
    }
    return kept.empty() ? std::string() : kept.dump();
}

// Reads each element of the array `key` of `object` through `read`. `context` is the name of `object` in the file, and `read`
// gets the one of its element ("lanes[0].clips[2].").
template <typename Element>
std::vector<Element> ReadElements(ClipSetReader& reader, const nlohmann::json& object, const std::string& context,
                                  std::string_view key,
                                  Element (*read)(ClipSetReader&, const nlohmann::json&, const std::string&))
{
    std::vector<Element> elements;
    const auto field = object.find(key);
    if (field == object.end())
        return elements;
    if (!field->is_array())
    {
        reader.SetContext(context);
        reader.RefuseValue(*field, key, "[...]");
        return elements;
    }
    for (std::size_t index = 0; index < field->size() && !reader.Refused(); ++index)
    {
        const std::string name = std::format("{}{}[{}].", context, key, index);
        reader.SetContext(name);
        elements.push_back(read(reader, (*field)[index], name));
    }
    return elements;
}

LaneMarker ReadLaneMarker(ClipSetReader& reader, const nlohmann::json& object, const std::string& context)
{
    LaneMarker marker;
    marker.keptFields = KeepUnknownFields(reader, object, kLaneMarkerFields, "a marker", context);
    reader.Read(object, "time", marker.time);
    reader.Read(object, "name", marker.name);
    return marker;
}

LaneClipInstance ReadLaneClip(ClipSetReader& reader, const nlohmann::json& object, const std::string& context)
{
    LaneClipInstance clip;
    clip.keptFields = KeepUnknownFields(reader, object, kLaneClipFields, "a clip of a lane", context);
    clip.clipGuid = ReadGuid(reader, object, "clipGuid");
    reader.Read(object, "name", clip.name);
    reader.Read(object, "startTimeOnLane", clip.startTimeOnLane);
    reader.Read(object, "scale", clip.scale);
    reader.Read(object, "sourceDuration", clip.sourceDuration);
    reader.Read(object, "loopCount", clip.loopCount);
    reader.Read(object, "muted", clip.muted);
    reader.Read(object, "fadeInDuration", clip.fadeInDuration);
    reader.Read(object, "fadeOutDuration", clip.fadeOutDuration);
    clip.markers = ReadElements(reader, object, context, "markers", ReadLaneMarker);
    return clip;
}

LaneClipLane ReadLane(ClipSetReader& reader, const nlohmann::json& object, const std::string& context)
{
    LaneClipLane lane;
    lane.keptFields = KeepUnknownFields(reader, object, kLaneFields, "a lane", context);
    reader.Read(object, "name", lane.name);
    reader.Read(object, "color", lane.color);
    lane.markers = ReadElements(reader, object, context, "markers", ReadLaneMarker);
    lane.clips = ReadElements(reader, object, context, "clips", ReadLaneClip);
    return lane;
}
} // namespace

bool DeserializeLaneClipModel(const nlohmann::json& doc, LaneClipModel& outModel, std::string& outError)
{
    ClipSetReader reader;
    int version = kClipSetSchemaVersion;
    reader.Read(doc, "schemaVersion", version);
    if (version != kClipSetSchemaVersion)
    {
        outError = std::format("'schemaVersion' is {}; write it as {}", version, kClipSetSchemaVersion);
        return false;
    }
    std::string keptFields = KeepUnknownFields(reader, doc, kClipSetFields, "a clip set", std::string());
    std::string assetType = kClipSetAssetType;
    reader.Read(doc, "assetType", assetType);
    if (assetType != kClipSetAssetType)
        reader.RefuseText(assetType, "assetType", std::format("\"{}\"", kClipSetAssetType));

    std::vector<LaneClipLane> lanes = ReadElements(reader, doc, std::string(), "lanes", ReadLane);
    if (reader.Refused())
    {
        outError = reader.Refusal();
        return false;
    }
    outModel = {std::move(lanes), std::move(keptFields), std::move(reader.UnknownFields)};
    return true;
}

} // namespace GameEngine
