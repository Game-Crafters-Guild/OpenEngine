#include "Animation/TimelineSerializer.h"

#include "Animation/AnimationTimeline.h"
#include "Mathematics/Vector2.h"
#include "Serialization/JsonRead.h"
#include "Types/NearestName.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>

namespace GameEngine
{
namespace Animation
{

namespace
{

using json = nlohmann::json;
using Serialization::JsonFieldReader;
using Serialization::Quoted;

constexpr int64 kTimelineSchemaVersion = 1;
constexpr size_t kMaxComponentCount = 4;
constexpr size_t kHandleComponentCount = 2;

constexpr std::array<std::string_view, 4> kRootFields = {"schemaVersion", "assetType", "tracks", "editorOnly"};
constexpr std::array<std::string_view, 17> kTrackFields = {
    "type", "name", "targetPath", "propertyPath", "color", "enabled", "imported", "updateMode", "interpolation",
    "loopWrap", "useBlend", "markers", "clips", "valueKeys", "methodKeys", "audioKeys", "animationKeys"};
constexpr std::array<std::string_view, 2> kMarkerFields = {"time", "name"};
constexpr std::array<std::string_view, 7> kValueKeyFields = {
    "time", "value", "componentCount", "label", "inHandle", "outHandle", "handleMode"};
constexpr std::array<std::string_view, 4> kMethodKeyFields = {"time", "methodName", "arguments", "typedArguments"};
constexpr std::array<std::string_view, 2> kMethodArgumentFields = {"type", "value"};
constexpr std::array<std::string_view, 8> kAudioKeyFields = {
    "time", "audioGuid", "sourcePath", "name", "startOffset", "endOffset", "volumeDb", "pitchScale"};
constexpr std::array<std::string_view, 5> kAnimationKeyFields = {
    "time", "animationName", "animationGuid", "sourcePath", "speedScale"};
constexpr std::array<std::string_view, 11> kClipFields = {
    "clipGuid", "assetType", "name", "sourcePath", "offsetOnTimeline", "inTime", "outTime", "muted",
    "fadeInDuration", "fadeOutDuration", "markers"};

constexpr std::array<TimelineTrackType, 10> kTrackTypes = {
    TimelineTrackType::Animation, TimelineTrackType::Audio, TimelineTrackType::Property,
    TimelineTrackType::Position3D, TimelineTrackType::Rotation3D, TimelineTrackType::Scale3D,
    TimelineTrackType::BlendShape, TimelineTrackType::Method, TimelineTrackType::Event, TimelineTrackType::Bezier};
constexpr std::array<std::string_view, 1> kTimelineAssetTypes = {"Timeline"};
constexpr std::array<std::string_view, 3> kUpdateModes = {"continuous", "discrete", "capture"};
constexpr std::array<std::string_view, 3> kInterpolations = {"nearest", "linear", "cubic"};
constexpr std::array<std::string_view, 4> kHandleModes = {"free", "linear", "balanced", "mirrored"};
constexpr std::array<std::string_view, 5> kClipAssetTypes = {
    "Animation", "Timeline", "ClipSet", "Audio", "AnimationController"};

// The first refusal of one load. `Where` names the track a refusal is in, and each field name is
// written after the context of the object that holds it ("valueKeys[3].").
struct TimelineLoad
{
    JsonFieldReader Fields;
    std::string Where;
    std::string Error;

    bool Refused() const { return !Error.empty() || Fields.Refused(); }

    void Refuse(std::string reason)
    {
        if (!Refused())
            Error = Where + std::move(reason);
    }

    // Keeps the field reader's refusal with the track it is in.
    void TakeFieldRefusal()
    {
        if (Error.empty() && Fields.Refused())
            Error = Where + Fields.Refusal();
    }
};

std::string FieldName(std::string_view context, std::string_view key)
{
    return std::format("'{}{}'", context, key);
}

// The object a context names, as a refusal writes it: 'valueKeys[3]', or the file for the root.
std::string ObjectName(std::string_view context)
{
    if (context.ends_with('.'))
        context.remove_suffix(1);
    return context.empty() ? std::string("the file's JSON") : std::format("'{}'", context);
}

// Refuses a field of `object` that `allowed` does not name.
template <size_t Count>
void RefuseUnknownFields(TimelineLoad& load, const json& object, const std::array<std::string_view, Count>& allowed,
                         std::string_view context, std::string_view kind)
{
    for (const auto& item : object.items())
    {
        const std::string& key = item.key();
        if (std::find(allowed.begin(), allowed.end(), key) != allowed.end())
            continue;
        const std::string where = context.empty() ? std::string() : " in " + ObjectName(context);
        load.Refuse(std::format("{}{} is not a field of {}{}; the fields are: {}", Quoted(key), where, kind,
                                NearestNameSuffix(key, allowed), Join(allowed, ", ")));
        return;
    }
}

// True when `value` is a JSON object; refuses it otherwise.
bool RequireObject(TimelineLoad& load, const json& value, std::string_view context, std::string_view kind)
{
    if (value.is_object())
        return true;
    load.Refuse(std::format("{} is not an object; write it as {}", ObjectName(context), kind));
    return false;
}

// The array field `key` of `object`, or null when it is absent; a field of another kind is refused.
const json* ArrayField(TimelineLoad& load, const json& object, std::string_view key, std::string_view context)
{
    const auto field = object.find(key);
    if (field == object.end())
        return nullptr;
    if (field->is_array())
        return &*field;
    load.Refuse(std::format("{} is not an array; write it as [...]", FieldName(context, key)));
    return nullptr;
}

// Reads the string field `key` into `out` when it names one of `choices`; refuses any other text.
template <size_t Count>
void ReadChoice(TimelineLoad& load, const json& object, std::string_view key,
                const std::array<std::string_view, Count>& choices, std::string_view context, std::string& out)
{
    std::string value = out;
    load.Fields.Read(object, key, value);
    if (load.Fields.Refused())
        return;
    if (std::find(choices.begin(), choices.end(), value) == choices.end())
    {
        load.Refuse(std::format("{} is {}{}; write one of: {}", FieldName(context, key), Quoted(value),
                                NearestNameSuffix(value, choices), Join(choices, ", ")));
        return;
    }
    out = std::move(value);
}

// Reads `value`, named `name` after `context`, as a number. True or false is refused: the field
// reader takes it as 1 or 0.
std::optional<float64> ReadNumber(TimelineLoad& load, const json& value, std::string_view context,
                                  std::string_view name)
{
    if (value.is_boolean())
    {
        load.Refuse(std::format("{} is true or false; write it as a number", FieldName(context, name)));
        return std::nullopt;
    }
    float64 number = 0.0;
    load.Fields.ReadValue(value, name, number);
    if (load.Fields.Refused())
        return std::nullopt;
    return number;
}

// Reads `value` into `out` as a float32. A number outside the float32 range is refused, so no
// field loads as infinity.
void ReadFloat(TimelineLoad& load, const json& value, std::string_view context, std::string_view name,
               float32& out)
{
    const std::optional<float64> number = ReadNumber(load, value, context, name);
    if (!number)
        return;
    constexpr float32 kLargest = std::numeric_limits<float32>::max();
    if (std::abs(*number) > kLargest)
    {
        load.Refuse(std::format("{} is {}; write a number from {} to {}", FieldName(context, name), value.dump(),
                                -kLargest, kLargest));
        return;
    }
    out = static_cast<float32>(*number);
}

// Reads the field `key` of `object` into `out` as a float32 when it is present.
void ReadFloatField(TimelineLoad& load, const json& object, std::string_view key, std::string_view context,
                    float32& out)
{
    if (const auto field = object.find(key); field != object.end())
        ReadFloat(load, *field, context, key, out);
}

// A time on the timeline starts at 0 seconds; a negative time is refused.
void RefuseNegativeTime(TimelineLoad& load, std::string_view context, std::string_view key, float32 time)
{
    if (time < 0.0f)
        load.Refuse(std::format("{} is {}; write a time of 0 or more", FieldName(context, key), time));
}

// Reads `time`, which every key and marker holds.
float32 ReadTime(TimelineLoad& load, const json& object, std::string_view context)
{
    float32 time = 0.0f;
    if (!object.contains("time"))
        load.Refuse(std::format("{} is missing; write it as a number of seconds", FieldName(context, "time")));
    else
        ReadFloatField(load, object, "time", context, time);
    RefuseNegativeTime(load, context, "time", time);
    return time;
}

// Reads a GUID text. An empty text and the null GUID's own text give the null GUID; any other
// text that does not parse is refused.
GUID ReadGuid(TimelineLoad& load, const json& object, std::string_view key, std::string_view context)
{
    std::string text;
    load.Fields.Read(object, key, text);
    if (text.empty())
        return GUID();
    const GUID guid(text);
    if (guid.IsNull() && text != GUID::Null().ToString())
        load.Refuse(std::format("{} is {}; write it as xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", FieldName(context, key),
                                Quoted(text)));
    return guid;
}

// Reads the array field `key` of numbers into `out`; refuses an array of another size or a
// non-number. Returns how many numbers it read.
template <size_t Capacity>
size_t ReadNumbers(TimelineLoad& load, const json& array, size_t minimum, size_t maximum, std::string_view context,
                   std::string_view key, float32 (&out)[Capacity])
{
    static_assert(Capacity > 0);
    if (array.size() < minimum || array.size() > maximum || maximum > Capacity)
    {
        load.Refuse(std::format("{} holds {} numbers; write {} to {} numbers", FieldName(context, key),
                                array.size(), minimum, maximum));
        return 0;
    }
    for (size_t index = 0; index < array.size(); ++index)
        ReadFloat(load, array[index], context, std::format("{}[{}]", key, index), out[index]);
    return array.size();
}

TimelineMarker LoadMarker(TimelineLoad& load, const json& doc, std::string_view context)
{
    TimelineMarker marker;
    if (!RequireObject(load, doc, context, "a marker"))
        return marker;
    load.Fields.SetContext(std::string(context));
    RefuseUnknownFields(load, doc, kMarkerFields, context, "a marker");
    marker.Time = ReadTime(load, doc, context);
    load.Fields.Read(doc, "name", marker.Name);
    return marker;
}

json SaveMarker(const TimelineMarker& marker)
{
    return json{
        {"time", marker.Time},
        {"name", marker.Name}
    };
}

void LoadMarkers(TimelineLoad& load, const json& object, std::string_view context,
                 std::vector<TimelineMarker>& out)
{
    const json* markers = ArrayField(load, object, "markers", context);
    if (!markers)
        return;
    for (size_t index = 0; index < markers->size() && !load.Refused(); ++index)
        out.push_back(LoadMarker(load, (*markers)[index], std::format("{}markers[{}].", context, index)));
}

void ReadHandle(TimelineLoad& load, const json& doc, std::string_view key, std::string_view context,
                Mathematics::Vector2& out)
{
    const json* handle = ArrayField(load, doc, key, context);
    if (handle)
        ReadNumbers(load, *handle, kHandleComponentCount, kHandleComponentCount, context, key, out.v);
}

TimelineValueKey LoadValueKey(TimelineLoad& load, const json& doc, TimelineTrackType trackType,
                              std::string_view context)
{
    TimelineValueKey key;
    if (!RequireObject(load, doc, context, "a key"))
        return key;
    load.Fields.SetContext(std::string(context));
    RefuseUnknownFields(load, doc, kValueKeyFields, context, "a value key");
    key.Time = ReadTime(load, doc, context);
    key.ComponentCount = TimelineTrackTypeComponentCount(trackType);
    load.Fields.Read(doc, "label", key.Label);

    std::optional<size_t> valueCount;
    if (const auto value = doc.find("value"); value != doc.end())
    {
        if (value->is_array())
        {
            valueCount = value->size();
            key.ComponentCount = static_cast<uint8>(
                std::max<size_t>(1, ReadNumbers(load, *value, 1, kMaxComponentCount, context, "value", key.Value.v)));
        }
        else if (value->is_number() || value->is_boolean())
        {
            valueCount = 1;
            ReadFloat(load, *value, context, "value", key.Value[0]);
            key.ComponentCount = 1;
        }
        else
            load.Refuse(std::format("{} is {}; write it as a number or an array of 1 to {} numbers",
                                    FieldName(context, "value"),
                                    value->is_string() ? Quoted(value->get_ref<const std::string&>())
                                                       : std::string(value->is_object() ? "an object" : "null"),
                                    kMaxComponentCount));
    }
    if (const auto countField = doc.find("componentCount"); countField != doc.end())
    {
        const std::optional<float64> count = ReadNumber(load, *countField, context, "componentCount");
        if (!count)
            return key;
        if (*count < 1.0 || *count > static_cast<float64>(kMaxComponentCount) || *count != std::floor(*count))
            load.Refuse(std::format("{} is {}; write it as 1 to {}", FieldName(context, "componentCount"),
                                    countField->dump(), kMaxComponentCount));
        else if (valueCount && *count != static_cast<float64>(*valueCount))
            load.Refuse(std::format("{} is {}; write it as {}, the count of numbers in {}",
                                    FieldName(context, "componentCount"), countField->dump(), *valueCount,
                                    FieldName(context, "value")));
        else
            key.ComponentCount = static_cast<uint8>(*count);
    }

    ReadHandle(load, doc, "inHandle", context, key.InHandle);
    ReadHandle(load, doc, "outHandle", context, key.OutHandle);
    std::string handleMode = "balanced";
    ReadChoice(load, doc, "handleMode", kHandleModes, context, handleMode);
    if (handleMode == "free") key.HandleMode = TimelineBezierHandleMode::Free;
    else if (handleMode == "linear") key.HandleMode = TimelineBezierHandleMode::Linear;
    else if (handleMode == "mirrored") key.HandleMode = TimelineBezierHandleMode::Mirrored;
    else key.HandleMode = TimelineBezierHandleMode::Balanced;
    return key;
}

json SaveValueKey(const TimelineValueKey& key)
{
    json value = json::array();
    for (uint8 i = 0; i < key.ComponentCount && i < kMaxComponentCount; ++i)
        value.push_back(key.Value[i]);

    json doc;
    doc["time"] = key.Time;
    doc["value"] = std::move(value);
    doc["componentCount"] = key.ComponentCount;
    if (!key.Label.empty())
        doc["label"] = key.Label;
    doc["inHandle"] = {key.InHandle[0], key.InHandle[1]};
    doc["outHandle"] = {key.OutHandle[0], key.OutHandle[1]};
    switch (key.HandleMode)
    {
        case TimelineBezierHandleMode::Free: doc["handleMode"] = "free"; break;
        case TimelineBezierHandleMode::Linear: doc["handleMode"] = "linear"; break;
        case TimelineBezierHandleMode::Mirrored: doc["handleMode"] = "mirrored"; break;
        case TimelineBezierHandleMode::Balanced: default: doc["handleMode"] = "balanced"; break;
    }
    return doc;
}

TimelineMethodKey LoadMethodKey(TimelineLoad& load, const json& doc, std::string_view context)
{
    TimelineMethodKey key;
    if (!RequireObject(load, doc, context, "a key"))
        return key;
    load.Fields.SetContext(std::string(context));
    RefuseUnknownFields(load, doc, kMethodKeyFields, context, "a method key");
    key.Time = ReadTime(load, doc, context);
    load.Fields.Read(doc, "methodName", key.MethodName);
    load.Fields.Read(doc, "arguments", key.Arguments);
    const json* arguments = ArrayField(load, doc, "typedArguments", context);
    for (size_t index = 0; arguments && index < arguments->size() && !load.Refused(); ++index)
    {
        const std::string argumentContext = std::format("{}typedArguments[{}].", context, index);
        const json& argumentJson = (*arguments)[index];
        if (!RequireObject(load, argumentJson, argumentContext, "{\"type\": ..., \"value\": ...}"))
            break;
        RefuseUnknownFields(load, argumentJson, kMethodArgumentFields, argumentContext, "an argument");
        load.Fields.SetContext(argumentContext);
        TimelineMethodArgument argument;
        load.Fields.Read(argumentJson, "type", argument.Type);
        load.Fields.Read(argumentJson, "value", argument.Value);
        key.TypedArguments.push_back(std::move(argument));
    }
    return key;
}

json SaveMethodKey(const TimelineMethodKey& key)
{
    json doc{
        {"time", key.Time},
        {"methodName", key.MethodName},
        {"arguments", key.Arguments}
    };
    if (!key.TypedArguments.empty())
    {
        json args = json::array();
        for (const auto& arg : key.TypedArguments)
            args.push_back({{"type", arg.Type}, {"value", arg.Value}});
        doc["typedArguments"] = std::move(args);
    }
    return doc;
}

TimelineAudioKey LoadAudioKey(TimelineLoad& load, const json& doc, std::string_view context)
{
    TimelineAudioKey key;
    if (!RequireObject(load, doc, context, "a key"))
        return key;
    load.Fields.SetContext(std::string(context));
    RefuseUnknownFields(load, doc, kAudioKeyFields, context, "an audio key");
    key.Time = ReadTime(load, doc, context);
    key.AudioGuid = ReadGuid(load, doc, "audioGuid", context);
    std::string sourcePath;
    load.Fields.Read(doc, "sourcePath", sourcePath);
    key.SourcePath = sourcePath;
    load.Fields.Read(doc, "name", key.Name);
    ReadFloatField(load, doc, "startOffset", context, key.StartOffset);
    ReadFloatField(load, doc, "endOffset", context, key.EndOffset);
    key.StartOffset = std::max(0.0f, key.StartOffset);
    key.EndOffset = std::max(0.0f, key.EndOffset);
    ReadFloatField(load, doc, "volumeDb", context, key.VolumeDb);
    ReadFloatField(load, doc, "pitchScale", context, key.PitchScale);
    return key;
}

json SaveAudioKey(const TimelineAudioKey& key)
{
    return json{
        {"time", key.Time},
        {"audioGuid", key.AudioGuid.ToString()},
        {"sourcePath", key.SourcePath.string()},
        {"name", key.Name},
        {"startOffset", key.StartOffset},
        {"endOffset", key.EndOffset},
        {"volumeDb", key.VolumeDb},
        {"pitchScale", key.PitchScale}
    };
}

TimelineAnimationKey LoadAnimationKey(TimelineLoad& load, const json& doc, std::string_view context)
{
    TimelineAnimationKey key;
    if (!RequireObject(load, doc, context, "a key"))
        return key;
    load.Fields.SetContext(std::string(context));
    RefuseUnknownFields(load, doc, kAnimationKeyFields, context, "an animation key");
    key.Time = ReadTime(load, doc, context);
    load.Fields.Read(doc, "animationName", key.AnimationName);
    key.AnimationGuid = ReadGuid(load, doc, "animationGuid", context);
    std::string sourcePath;
    load.Fields.Read(doc, "sourcePath", sourcePath);
    key.SourcePath = sourcePath;
    ReadFloatField(load, doc, "speedScale", context, key.SpeedScale);
    return key;
}

json SaveAnimationKey(const TimelineAnimationKey& key)
{
    return json{
        {"time", key.Time},
        {"animationName", key.AnimationName},
        {"animationGuid", key.AnimationGuid.ToString()},
        {"sourcePath", key.SourcePath.string()},
        {"speedScale", key.SpeedScale}
    };
}

TimelineClip LoadClip(TimelineLoad& load, const json& doc, std::string_view context)
{
    TimelineClip clip;
    if (!RequireObject(load, doc, context, "a clip"))
        return clip;
    load.Fields.SetContext(std::string(context));
    RefuseUnknownFields(load, doc, kClipFields, context, "a clip");
    load.Fields.Read(doc, "name", clip.Name);
    std::string sourcePath;
    load.Fields.Read(doc, "sourcePath", sourcePath);
    clip.SourcePath = sourcePath;
    ReadFloatField(load, doc, "offsetOnTimeline", context, clip.OffsetOnTimeline);
    RefuseNegativeTime(load, context, "offsetOnTimeline", clip.OffsetOnTimeline);
    ReadFloatField(load, doc, "inTime", context, clip.InTime);
    clip.OutTime = clip.InTime;
    ReadFloatField(load, doc, "outTime", context, clip.OutTime);
    load.Fields.Read(doc, "muted", clip.Muted);
    ReadFloatField(load, doc, "fadeInDuration", context, clip.FadeInDuration);
    ReadFloatField(load, doc, "fadeOutDuration", context, clip.FadeOutDuration);
    clip.FadeInDuration = std::max(0.0f, clip.FadeInDuration);
    clip.FadeOutDuration = std::max(0.0f, clip.FadeOutDuration);
    clip.ClipGuid = ReadGuid(load, doc, "clipGuid", context);
    std::string assetType = "Animation";
    ReadChoice(load, doc, "assetType", kClipAssetTypes, context, assetType);
    clip.ClipAssetType = AssetTypeFromString(assetType);
    LoadMarkers(load, doc, context, clip.Markers);
    return clip;
}

json SaveClip(const TimelineClip& clip)
{
    json doc;
    doc["clipGuid"] = clip.ClipGuid.ToString();
    doc["assetType"] = AssetTypeToString(clip.ClipAssetType);
    doc["name"] = clip.Name;
    doc["sourcePath"] = clip.SourcePath.string();
    doc["offsetOnTimeline"] = clip.OffsetOnTimeline;
    doc["inTime"] = clip.InTime;
    doc["outTime"] = clip.OutTime;
    doc["muted"] = clip.Muted;
    doc["fadeInDuration"] = clip.FadeInDuration;
    doc["fadeOutDuration"] = clip.FadeOutDuration;

    json markers = json::array();
    for (const auto& marker : clip.Markers)
        markers.push_back(SaveMarker(marker));
    doc["markers"] = std::move(markers);
    return doc;
}

// Reads the array field `key` of a track, one element at a time, through `loadElement`.
template <typename Element, typename LoadElement>
void LoadTrackList(TimelineLoad& load, const json& trackJson, std::string_view key, std::vector<Element>& out,
                   LoadElement loadElement)
{
    const json* elements = ArrayField(load, trackJson, key, "");
    if (!elements)
        return;
    out.reserve(elements->size());
    for (size_t index = 0; index < elements->size() && !load.Refused(); ++index)
        out.push_back(loadElement((*elements)[index], std::format("{}[{}].", key, index)));
}

TimelineTrackType ReadTrackType(TimelineLoad& load, const json& trackJson)
{
    std::array<std::string_view, kTrackTypes.size()> names{};
    std::transform(kTrackTypes.begin(), kTrackTypes.end(), names.begin(), TimelineTrackTypeToString);
    std::string name = TimelineTrackTypeToString(TimelineTrackType::Animation);
    ReadChoice(load, trackJson, "type", names, "", name);
    const auto found = std::find(names.begin(), names.end(), name);
    return found == names.end() ? TimelineTrackType::Animation : kTrackTypes[found - names.begin()];
}

// Keys at one time keep their order in the file.
template <typename Element>
void SortByTime(std::vector<Element>& elements)
{
    std::stable_sort(elements.begin(), elements.end(),
                     [](const Element& a, const Element& b) { return a.Time < b.Time; });
}

void SortTrackKeys(TimelineTrack& track)
{
    SortByTime(track.ValueKeys);
    SortByTime(track.MethodKeys);
    SortByTime(track.AudioKeys);
    SortByTime(track.AnimationKeys);
    SortByTime(track.Markers);
    for (auto& clip : track.Clips)
        SortByTime(clip.Markers);
}

TimelineTrack LoadTrack(TimelineLoad& load, const json& trackJson, size_t index)
{
    TimelineTrack track;
    load.Where = std::format("track {}: ", index);
    if (!RequireObject(load, trackJson, std::format("tracks[{}]", index), "a track"))
        return track;
    load.Fields.SetContext("");
    load.Fields.Read(trackJson, "name", track.Name);
    if (!load.Refused())
        load.Where = std::format("track {} {}: ", index, Quoted(track.Name));
    RefuseUnknownFields(load, trackJson, kTrackFields, "", "a track");
    track.Type = ReadTrackType(load, trackJson);
    load.Fields.Read(trackJson, "targetPath", track.TargetPath);
    load.Fields.Read(trackJson, "propertyPath", track.PropertyPath);
    if (const auto colorField = trackJson.find("color"); colorField != trackJson.end())
    {
        const std::optional<float64> color = ReadNumber(load, *colorField, "", "color");
        if (color && (*color < 0.0 || *color > std::numeric_limits<uint32>::max() || *color != std::floor(*color)))
            load.Refuse(std::format("'color' is {}; write it as a 32-bit ARGB number", colorField->dump()));
        else if (color)
            track.Color = static_cast<uint32>(*color);
    }
    load.Fields.Read(trackJson, "enabled", track.Enabled);
    load.Fields.Read(trackJson, "imported", track.Imported);
    std::string updateMode = "continuous";
    ReadChoice(load, trackJson, "updateMode", kUpdateModes, "", updateMode);
    if (updateMode == "discrete") track.UpdateMode = TimelineTrackUpdateMode::Discrete;
    else if (updateMode == "capture") track.UpdateMode = TimelineTrackUpdateMode::Capture;
    else track.UpdateMode = TimelineTrackUpdateMode::Continuous;
    std::string interpolation = "linear";
    ReadChoice(load, trackJson, "interpolation", kInterpolations, "", interpolation);
    if (interpolation == "nearest") track.Interpolation = TimelineTrackInterpolation::Nearest;
    else if (interpolation == "cubic") track.Interpolation = TimelineTrackInterpolation::Cubic;
    else track.Interpolation = TimelineTrackInterpolation::Linear;
    load.Fields.Read(trackJson, "loopWrap", track.LoopWrap);
    load.Fields.Read(trackJson, "useBlend", track.UseBlend);
    load.TakeFieldRefusal();

    LoadMarkers(load, trackJson, "", track.Markers);
    LoadTrackList(load, trackJson, "clips", track.Clips,
                  [&load](const json& doc, std::string_view context) { return LoadClip(load, doc, context); });
    LoadTrackList(load, trackJson, "valueKeys", track.ValueKeys,
                  [&load, &track](const json& doc, std::string_view context) {
                      return LoadValueKey(load, doc, track.Type, context);
                  });
    LoadTrackList(load, trackJson, "methodKeys", track.MethodKeys,
                  [&load](const json& doc, std::string_view context) { return LoadMethodKey(load, doc, context); });
    LoadTrackList(load, trackJson, "audioKeys", track.AudioKeys,
                  [&load](const json& doc, std::string_view context) { return LoadAudioKey(load, doc, context); });
    LoadTrackList(load, trackJson, "animationKeys", track.AnimationKeys,
                  [&load](const json& doc, std::string_view context) { return LoadAnimationKey(load, doc, context); });
    load.TakeFieldRefusal();
    SortTrackKeys(track);
    return track;
}

} // namespace

bool LoadTimelineFromJson(const nlohmann::json& doc, Timeline& outTimeline, std::string* outError)
{
    TimelineLoad load;
    Timeline timeline;
    if (RequireObject(load, doc, "", "an object holding a \"tracks\" array"))
    {
        RefuseUnknownFields(load, doc, kRootFields, "", "a timeline");
        if (const auto version = doc.find("schemaVersion"); version != doc.end())
        {
            const std::optional<float64> schemaVersion = ReadNumber(load, *version, "", "schemaVersion");
            if (schemaVersion && *schemaVersion != static_cast<float64>(kTimelineSchemaVersion))
                load.Refuse(std::format("'schemaVersion' is {}; write it as {}", version->dump(), kTimelineSchemaVersion));
        }
        std::string assetType = "Timeline";
        ReadChoice(load, doc, "assetType", kTimelineAssetTypes, "", assetType);
        load.TakeFieldRefusal();
        timeline.SchemaVersion = static_cast<int32>(kTimelineSchemaVersion);

        // editorOnly holds the editor's view of the file; the run time does not read it.
        const json* tracks = ArrayField(load, doc, "tracks", "");
        for (size_t index = 0; tracks && index < tracks->size() && !load.Refused(); ++index)
            timeline.Tracks.push_back(LoadTrack(load, (*tracks)[index], index));
    }

    load.TakeFieldRefusal();
    if (load.Refused())
    {
        if (outError)
            *outError = load.Error;
        return false;
    }
    outTimeline = std::move(timeline);
    return true;
}

nlohmann::json SaveTimelineToJson(const Timeline& timeline)
{
    json doc;
    doc["schemaVersion"] = timeline.SchemaVersion;
    doc["assetType"] = "Timeline";

    json tracks = json::array();
    for (const auto& track : timeline.Tracks)
    {
        json trackJson;
        trackJson["type"] = TimelineTrackTypeToString(track.Type);
        trackJson["name"] = track.Name;
        if (!track.TargetPath.empty())
            trackJson["targetPath"] = track.TargetPath;
        if (!track.PropertyPath.empty())
            trackJson["propertyPath"] = track.PropertyPath;
        if (track.Color != 0)
            trackJson["color"] = track.Color;
        trackJson["enabled"] = track.Enabled;
        trackJson["imported"] = track.Imported;
        switch (track.UpdateMode)
        {
            case TimelineTrackUpdateMode::Discrete: trackJson["updateMode"] = "discrete"; break;
            case TimelineTrackUpdateMode::Capture: trackJson["updateMode"] = "capture"; break;
            case TimelineTrackUpdateMode::Continuous: default: trackJson["updateMode"] = "continuous"; break;
        }
        switch (track.Interpolation)
        {
            case TimelineTrackInterpolation::Nearest: trackJson["interpolation"] = "nearest"; break;
            case TimelineTrackInterpolation::Cubic: trackJson["interpolation"] = "cubic"; break;
            case TimelineTrackInterpolation::Linear: default: trackJson["interpolation"] = "linear"; break;
        }
        trackJson["loopWrap"] = track.LoopWrap;
        if (track.Type == TimelineTrackType::Audio)
            trackJson["useBlend"] = track.UseBlend;

        json markers = json::array();
        for (const auto& marker : track.Markers)
            markers.push_back(SaveMarker(marker));
        trackJson["markers"] = std::move(markers);

        json clips = json::array();
        for (const auto& clip : track.Clips)
            clips.push_back(SaveClip(clip));
        trackJson["clips"] = std::move(clips);

        json valueKeys = json::array();
        for (const auto& key : track.ValueKeys)
            valueKeys.push_back(SaveValueKey(key));
        trackJson["valueKeys"] = std::move(valueKeys);

        json methodKeys = json::array();
        for (const auto& key : track.MethodKeys)
            methodKeys.push_back(SaveMethodKey(key));
        trackJson["methodKeys"] = std::move(methodKeys);

        json audioKeys = json::array();
        for (const auto& key : track.AudioKeys)
            audioKeys.push_back(SaveAudioKey(key));
        trackJson["audioKeys"] = std::move(audioKeys);

        json animationKeys = json::array();
        for (const auto& key : track.AnimationKeys)
            animationKeys.push_back(SaveAnimationKey(key));
        trackJson["animationKeys"] = std::move(animationKeys);

        tracks.push_back(std::move(trackJson));
    }
    doc["tracks"] = std::move(tracks);
    return doc;
}

} // namespace Animation
} // namespace GameEngine
