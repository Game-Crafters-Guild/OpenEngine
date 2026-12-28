#include "Scene/ReflectionSceneSchema.h"

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/SceneKeys.h"
#include "ECS/FieldAccess.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Scene/FieldSerializerRegistry.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneValue.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"

#include "Logger/Logger.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
namespace
{
using Rendering::EffectFieldIO;
using Rendering::PostProcessEffectDescriptor;
using Rendering::PostProcessEffectRegistry;

// The kind of a field that has no scene form, in the words a user knows the field by.
std::string_view NoSceneFormKindText(const ECS::FieldInfo& f)
{
    const std::uint32_t elementSize = ECS::FieldElementSize(f.Type);
    if (f.Type == ECS::FieldTypeId::Unknown)
        return "a value of a type with no reflected fields";
    if (f.Type == ECS::FieldTypeId::Bytes)
        return "a block of raw bytes";
    if (f.Type == ECS::FieldTypeId::Text)
        return "a text that only this run of the engine can read";
    if (elementSize != 0 && f.Size % elementSize != 0)
        return "an array whose size is not a whole number of elements";
    if (f.Type == ECS::FieldTypeId::Mat4)
        return f.Size > elementSize ? "an array of 4x4 matrices" : "a 4x4 matrix";
    if (f.Type == ECS::FieldTypeId::AssetGuid)
        return "an array of asset references inside an element of a struct array";
    return "a field";
}

// Warns once per field in a process that a save leaves the field out because its kind has no scene
// form. The field's key in the scene is "<component>.<prefix><name>": "Component.Field",
// "Component.Table1.Field".
void ReportFieldWithNoSceneForm(ECS::ComponentTypeId owner, const ECS::FieldInfo& f, std::string_view component,
                                std::string_view prefix, std::string_view name)
{
    static std::mutex mutex;
    static FlatSet<std::pair<ECS::ComponentTypeId, std::uint32_t>> reported;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (!reported.Insert({owner, f.Offset}))
            return;
    }
    Logger::Log::Warning("Scene: '{}.{}{}' is {}, which has no scene form: its value is not saved, and a load "
                         "gives it the component's default. Mark the field [DoNotSerialize] when it is runtime "
                         "state, or give it a kind a scene saves: a number, a vector, a color, an asset or entity "
                         "reference, text, a reflected struct, or a fixed array of one of them",
                         component, prefix, name, NoSceneFormKindText(f));
}

// An AssetGuid C-array field (e.g. a ModelRef pool on SplinePlacement): one
// "<Name><index> = [path=... guid=...]" line per non-null element, so a pool round-trips its exact
// slot layout.
bool IsAssetGuidArrayField(const ECS::FieldInfo& f)
{
    if (f.Type != ECS::FieldTypeId::AssetGuid)
        return false;
    const std::uint32_t elem = ECS::FieldElementSize(f.Type);
    return f.Size > elem && (f.Size % elem) == 0;
}

// A sub-field one element line can carry: a single value with a codec. A struct array inside an
// element is not one of these; it nests (WriteStructArrayLines).
bool IsSerializableElementField(const ECS::FieldInfo& f)
{
    return ECS::HasSceneLines(f) && f.ElementStruct == 0 && !IsAssetGuidArrayField(f);
}

bool IsNestedStructArrayField(const ECS::FieldInfo& f)
{
    return !ECS::HasAnyFlag(f.Flags, ECS::FieldFlags::Transient) &&
           !ECS::HasAnyFlag(f.Flags, ECS::FieldFlags::Hidden) && f.ElementStruct != 0;
}

// One "suffix = value" line of a struct array, the suffix being everything after the field's
// own key: "3.SpanOrdinal", "1.Leaves0.A".
struct StructArrayLine
{
    std::string Suffix;
    std::string Value;
};

// The layout of the struct array `f`: from `replaced`, the struct tables of a layout that a reload replaces, or from
// the registry when that is null.
bool ResolveStructArrayIn(const std::vector<ECS::StructTable>* replaced, const ECS::FieldInfo& f,
                          ECS::StructArrayLayout& out)
{
    if (!replaced)
        return ECS::ComponentFieldRegistry::ResolveStructArray(f, out);
    const auto table = std::find_if(replaced->begin(), replaced->end(),
                                    [&f](const ECS::StructTable& entry) { return entry.Struct == f.ElementStruct; });
    if (table == replaced->end())
        return false;
    out = {table->Fields, table->Stride, f.Size / table->Stride};
    return true;
}

// Writes each struct-array element as one line per sub-field (nesting inner struct arrays), skipping
// elements equal to the owning component's default bytes unless WriteEveryField is set so untouched
// tables cost nothing on disk; opaque element structs without a field table log a warning.
void WriteStructArrayLines(const std::vector<ECS::StructTable>* replaced, const ECS::FieldInfo& f,
                           const std::uint8_t* field, const std::uint8_t* defaults, const SceneWriteContext& ctx,
                           std::string_view componentName, const std::string& prefix, std::vector<StructArrayLine>& out)
{
    ECS::StructArrayLayout layout;
    if (!ResolveStructArrayIn(replaced, f, layout))
    {
        Logger::Log::Warning("Scene: '{}.{}' holds a struct array whose element type has no reflected field "
                             "table; it is not saved",
                             componentName, prefix);
        return;
    }
    for (std::uint32_t i = 0; i < layout.Count; ++i)
    {
        const std::uint8_t* element = field + static_cast<std::size_t>(i) * layout.Stride;
        const std::uint8_t* elementDefault = defaults + static_cast<std::size_t>(i) * layout.Stride;
        if (!ctx.WriteEveryField && std::memcmp(element, elementDefault, layout.Stride) == 0)
            continue;
        const std::string index = prefix + std::to_string(i) + ".";
        for (const ECS::FieldInfo& sub : layout.ElementFields)
        {
            if (sub.Offset + sub.Size > layout.Stride)
                continue;
            if (IsNestedStructArrayField(sub))
            {
                WriteStructArrayLines(replaced, sub, element + sub.Offset, elementDefault + sub.Offset, ctx,
                                      componentName, index + std::string(sub.Name), out);
                continue;
            }
            if (ECS::HasAnyFlag(sub.Flags, ECS::FieldFlags::Transient) ||
                ECS::HasAnyFlag(sub.Flags, ECS::FieldFlags::Hidden))
                continue;
            const IFieldSerializer* ser =
                IsSerializableElementField(sub) ? FieldSerializerRegistry::Resolve(sub) : nullptr;
            if (!ser)
            {
                ReportFieldWithNoSceneForm(f.ElementStruct, sub, componentName, index, sub.Name);
                continue;
            }
            std::string value = ser->Write(reinterpret_cast<const std::byte*>(element + sub.Offset), sub, ctx);
            if (value.empty())
                continue;
            out.push_back({index + std::string(sub.Name), std::move(value)});
        }
    }
}

// --- Effect-descriptor metadata (PP-ARCH Phase 1) -------------------------------------------
// A registered PostProcessEffectDescriptor supplies per-field scene-IO metadata the plain
// reflection path cannot express: float[3] encodings (split R/G/B keys or one tuple), load-time
// clamps, enum-as-int on-disk contracts, and legacy key renames. Non-effect components resolve a
// null descriptor and take the plain path untouched.

bool IsFloat3Field(const ECS::FieldInfo& f)
{
    return f.Type == ECS::FieldTypeId::Float && f.Size == 3 * sizeof(float);
}

// The on-disk key for a field: its reflected name unless the descriptor renames it.
std::string_view SerializedKeyFor(const ECS::FieldInfo& f, const EffectFieldIO* io)
{
    return (io && !io->SerializedKey.empty()) ? io->SerializedKey : f.Name;
}

// A SceneValue that may be a Float or an Int (the file writes "1" for a whole-number float).
double EffectSceneValueAsNumber(const SceneValue& v)
{
    if (v.Kind == SceneValueKind::Float) return v.FloatValue;
    if (v.Kind == SceneValueKind::Int) return static_cast<double>(v.IntValue);
    return 0.0;
}

// Clamp `value` to the descriptor's declared load range. Non-finite values (NaN and +/-infinity)
// cannot satisfy a finite load range and are refused so the field keeps the value it held before
// the line.
bool ClampFloatToLoadRange(float& value, const EffectFieldIO& fieldIO, std::string* outError)
{
    if (!fieldIO.HasClamp)
        return true;
    return ClampFiniteFloat(value, value, fieldIO.ClampMin, fieldIO.ClampMax, outError);
}

// Apply the descriptor's load clamp to a just-parsed field. Integer/enum fields honor the
// enum fallback: an out-of-range value snaps to it (a future enum mode) instead of clamping.
// Returns false when a float field with a declared load range received a non-finite value.
bool ApplyLoadClamp(std::span<std::byte> component, const ECS::FieldInfo& field, const EffectFieldIO& fieldIO,
                    std::string* outError)
{
    if (!fieldIO.HasClamp)
        return true;
    if (field.Type == ECS::FieldTypeId::Float && field.Size == sizeof(float))
    {
        float value{};
        ECS::ReadFieldElement(field, std::span<const std::byte>(component), 0, value);
        if (!ClampFloatToLoadRange(value, fieldIO, outError))
            return false;
        ECS::WriteFieldElement(field, component, 0, value);
        return true;
    }
    // An integer or enum field; any other kind has no clamp to apply.
    std::int64_t value = 0;
    if (!ECS::ReadFieldInteger(field, std::span<const std::byte>(component), 0, value))
        return true;
    // Beyond this the float bound is a sentinel (FLT_MAX = unbounded), never a real limit.
    constexpr float kIntBoundLimit = 9.0e18f;
    const std::int64_t lowest = fieldIO.ClampMin <= -kIntBoundLimit
                                    ? std::numeric_limits<std::int64_t>::min()
                                    : static_cast<std::int64_t>(std::llround(fieldIO.ClampMin));
    const std::int64_t highest = fieldIO.ClampMax >= kIntBoundLimit
                                     ? std::numeric_limits<std::int64_t>::max()
                                     : static_cast<std::int64_t>(std::llround(fieldIO.ClampMax));
    if (fieldIO.HasEnumFallback && (value < lowest || value > highest))
        value = fieldIO.EnumFallbackValue;
    else
        value = std::clamp(value, lowest, highest);
    ECS::WriteFieldInteger(field, component, 0, value);
    return true;
}

// One property key resolved against the reflected field table + descriptor metadata.
struct ResolvedProperty
{
    const ECS::FieldInfo* Field = nullptr;
    const EffectFieldIO* IO = nullptr;
    int SplitElement = -1; // 0..2 when the key is a split-vector element (e.g. colorG)
    int ArrayIndex = -1;   // element index when the key is "<Name><index>" of an AssetGuid array
                           // or "<Name><index>.<SubField>" of a struct array
    // The struct-array sub-field a "<Name><index>.<SubField>" key names (nested arrays walk one
    // more "<Inner><index>." per level), and its byte offset from the start of the component.
    const ECS::FieldInfo* ElementField = nullptr;
    std::uint32_t ElementOffset = 0;
};

// The values of a component that one key names. The name of an array field can be that of another one with a number, so
// "Layer20.Mesh" can be of the elements Layer[20] and Layer2[0].
struct KeyReadings
{
    ResolvedProperty First;
    ResolvedProperty Second; // set when a save writes the key for First and for this value
    bool IsFirstSaved = false;

    // Adds the value `reading`. `isSaved` is whether a save writes the key for it: such a value goes before one that a
    // save leaves out.
    void Add(const ResolvedProperty& reading, bool isSaved)
    {
        if (!First.Field || (isSaved && !IsFirstSaved))
        {
            First = reading;
            IsFirstSaved = isSaved;
        }
        else if (isSaved && !Second.Field)
        {
            Second = reading;
        }
    }
};

// The index of the element of the array `array`, one of `fields`, that `segment` names. Nullopt when it has no such
// element. An array that a save leaves out takes no key that starts with the name of a saved array of its kind: that
// line can be of a saved element that is gone.
std::optional<std::uint32_t> ElementIndexIn(std::span<const ECS::FieldInfo> fields, const ECS::FieldInfo& array,
                                            std::string_view segment)
{
    const std::optional<std::uint32_t> index = ECS::SceneKeyIndexAfter(segment, array.Name);
    if (!index || *index >= ECS::CountElementsWithKeys(array))
        return std::nullopt;
    const auto fitsSavedArray = [&](const ECS::FieldInfo& other)
    {
        return ECS::HasSceneLines(other) && ECS::CountElementsWithKeys(other) != 0 &&
               (other.ElementStruct != 0) == (array.ElementStruct != 0) &&
               ECS::SceneKeyIndexAfter(segment, other.Name).has_value();
    };
    if (!ECS::HasSceneLines(array) && std::ranges::any_of(fields, fitsSavedArray))
        return std::nullopt;
    return index;
}

// Adds the values that `key` names in the struct arrays of `fields`, whose bytes start at `offset`. `outer` is the
// element of the component's own array, and empty at the first level. `isSaved` is whether a save writes lines for
// `fields`: ElementIndexIn cannot tell, because it sees one field table only.
void AddStructArrayReadings(std::span<const ECS::FieldInfo> fields, std::string_view key, std::uint32_t offset,
                            const ResolvedProperty& outer, bool isSaved, KeyReadings& out)
{
    const std::size_t dot = key.find('.');
    if (dot == std::string_view::npos)
    {
        const auto sub =
            std::ranges::find_if(fields, [key](const ECS::FieldInfo& f)
                                 { return EqualsIgnoreCase(f.Name, key) && IsSerializableElementField(f); });
        if (sub == fields.end())
            return;
        ResolvedProperty reading = outer;
        reading.ElementField = &*sub;
        reading.ElementOffset = offset + sub->Offset;
        out.Add(reading, isSaved);
        return;
    }
    for (const ECS::FieldInfo& array : fields)
    {
        const std::optional<std::uint32_t> index = ElementIndexIn(fields, array, key.substr(0, dot));
        ECS::StructArrayLayout layout;
        if (!index || !ECS::ComponentFieldRegistry::ResolveStructArray(array, layout))
            continue;
        ResolvedProperty element = outer;
        if (!element.Field)
        {
            element.Field = &array;
            element.ArrayIndex = static_cast<int>(*index);
        }
        AddStructArrayReadings(layout.ElementFields, key.substr(dot + 1),
                               offset + array.Offset + *index * layout.Stride, element,
                               isSaved && ECS::HasSceneLines(array), out);
    }
}

// The field of a component that `property` names, or one channel of a split color.
// The .scene parser lowercases component and property names (the format is case-insensitive), but
// reflected field names keep their authored case, so a key matches a field name by EqualsIgnoreCase.
ResolvedProperty ResolveFieldName(ECS::ComponentTypeId typeId, const PostProcessEffectDescriptor* desc,
                                  std::string_view property)
{
    for (const ECS::FieldInfo& f : ECS::ComponentFieldRegistry::Get(typeId))
    {
        const EffectFieldIO* io = desc ? PostProcessEffectRegistry::FindFieldIO(*desc, f.Name) : nullptr;
        const std::string_view key = SerializedKeyFor(f, io);
        if (io && io->SplitRgb)
        {
            if (property.size() == key.size() + 1 && EqualsIgnoreCase(property.substr(0, key.size()), key))
            {
                static constexpr char kSuffixes[3] = {'r', 'g', 'b'};
                const char last = static_cast<char>(std::tolower(static_cast<unsigned char>(property.back())));
                for (int i = 0; i < 3; ++i)
                {
                    if (last == kSuffixes[i])
                        return {&f, io, i, -1};
                }
            }
            continue;
        }
        if (EqualsIgnoreCase(key, property))
            return {&f, io, -1, -1};
        // A renamed field still accepts its reflected name (harmless superset of the hand schema).
        if (io && !io->SerializedKey.empty() && EqualsIgnoreCase(f.Name, property))
            return {&f, io, -1, -1};
    }
    return {};
}

// The values that `property` names: a field by its name, or one element of an array of assets or of structs. The number
// of elements and the fields of an element tell two arrays apart.
KeyReadings ResolveProperty(ECS::ComponentTypeId typeId, const PostProcessEffectDescriptor* desc,
                            std::string_view property)
{
    const std::span<const ECS::FieldInfo> fields = ECS::ComponentFieldRegistry::Get(typeId);
    KeyReadings readings;
    if (property.find('.') != std::string_view::npos)
    {
        AddStructArrayReadings(fields, property, 0, {}, true, readings);
        return readings;
    }
    if (const ResolvedProperty named = ResolveFieldName(typeId, desc, property); named.Field)
    {
        // An array whose elements have a key each has no line under its own name.
        readings.Add(named, ECS::HasSceneLines(*named.Field) && ECS::CountElementsWithKeys(*named.Field) == 0);
        // The name decides against an element of an asset array, except when the field is one asset too.
        if (readings.IsFirstSaved && named.Field->Type != ECS::FieldTypeId::AssetGuid)
            return readings;
    }
    for (const ECS::FieldInfo& f : fields)
    {
        if (!IsAssetGuidArrayField(f))
            continue;
        if (const std::optional<std::uint32_t> index = ElementIndexIn(fields, f, property))
            readings.Add({&f, nullptr, -1, static_cast<int>(*index)}, ECS::HasSceneLines(f));
    }
    return readings;
}

// `value` as code names it: "Layer2[0].Mesh".
std::string CodeNameOf(const ResolvedProperty& value)
{
    if (!value.ElementField)
        return value.ArrayIndex < 0 ? std::string(value.Field->Name)
                                    : std::format("{}[{}]", value.Field->Name, value.ArrayIndex);
    std::string name;
    const ECS::FieldInfo* field = value.Field;
    std::uint32_t offset = value.ElementOffset;
    ECS::StructArrayLayout layout;
    while (field != value.ElementField && ECS::ComponentFieldRegistry::ResolveStructArray(*field, layout))
    {
        offset -= field->Offset;
        name += std::format("{}[{}].", field->Name, offset / layout.Stride);
        offset %= layout.Stride;
        field = &*std::ranges::find_if(layout.ElementFields, [offset](const ECS::FieldInfo& f)
                                       { return offset >= f.Offset && offset < f.Offset + f.Size; });
    }
    return name.append(field->Name);
}

enum class PropertyApply
{
    Applied, // value written into the component bytes
    Skipped, // tolerated no-op (unknown/transient/no-serializer key)
    Failed   // malformed value; outError set to the bare parse error
};

// The authored keys a component block names and the component has no field for (renamed or removed
// since the file was written, or misspelled). A scene load takes them for its load report; any other
// apply gets one warning for all of them.
void ReportUnknownFields(const SceneReadContext& ctx, const std::string& componentName,
                         std::span<const std::string_view> unknown)
{
    if (unknown.empty())
        return;
    if (ctx.UnknownFields)
    {
        ctx.UnknownFields->insert(ctx.UnknownFields->end(), unknown.begin(), unknown.end());
        return;
    }
    std::string names;
    for (const std::string_view key : unknown)
        names += (names.empty() ? "'" : ", '") + std::string(key) + "'";
    const bool one = unknown.size() == 1;
    Logger::Log::Warning("Scene: '{}' has no reflected field named {}: {} skipped, and the next save leaves {} out",
                         componentName, names, one ? "its value is" : "their values are", one ? "it" : "them");
}

// Parse `value` into `bytes` for one property. Shared by ApplyProperty and ApplyProperties so
// the skip/error rules cannot drift between the two. On Failed, outError holds the bare error;
// callers prefix "Component.property: ". An authored key the component has no field for keeps the
// default and is appended to `unknownFields`, which the caller reports once per component.
PropertyApply ApplyPropertyToBytes(ECS::ComponentTypeId typeId, const std::string& componentName,
                                   const PostProcessEffectDescriptor* desc, std::vector<std::uint8_t>& bytes,
                                   const SceneReadContext& ctx, std::string_view property,
                                   std::string_view value, std::string* outError,
                                   std::vector<std::string_view>& unknownFields)
{
    const KeyReadings readings = ResolveProperty(typeId, desc, property);
    const ResolvedProperty& target = readings.First;
    if (!target.Field)
    {
        unknownFields.push_back(property);
        return PropertyApply::Skipped;
    }
    if (readings.Second.Field)
    {
        if (outError)
            *outError = std::format("this line can be for {} and for {}, so it is not read. Rename one of the two "
                                    "fields in the component. If the value is of the renamed field, write the new "
                                    "name in this line before you open the scene again",
                                    CodeNameOf(target), CodeNameOf(readings.Second));
        return PropertyApply::Failed;
    }
    const ECS::FieldInfo& field = *target.Field;
    if (ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Transient))
        return PropertyApply::Skipped; // runtime-only field — never applied from file
    if (static_cast<std::size_t>(field.Offset) + field.Size > bytes.size())
        return PropertyApply::Skipped; // layout mismatch — skip safely

    std::uint8_t* fieldBytes = bytes.data() + field.Offset;

    if (target.ElementField)
    {
        // One sub-field of one struct-array element, read by the sub-field's own codec. The index
        // was bounds-checked against the array's element count in ResolveProperty.
        const ECS::FieldInfo& sub = *target.ElementField;
        const std::size_t at = target.ElementOffset;
        if (at < field.Offset || at + sub.Size > static_cast<std::size_t>(field.Offset) + field.Size ||
            at + sub.Size > bytes.size())
            return PropertyApply::Skipped; // element layout mismatch — skip safely
        const IFieldSerializer* ser = FieldSerializerRegistry::Resolve(sub);
        if (!ser)
            return PropertyApply::Skipped;
        std::string err;
        if (!ser->Read(value, reinterpret_cast<std::byte*>(bytes.data() + at), sub, ctx, &err))
        {
            if (outError)
                *outError = err;
            return PropertyApply::Failed;
        }
        return PropertyApply::Applied;
    }

    if (target.ArrayIndex >= 0)
    {
        // One element of an AssetGuid array field; the codec reads one element's bytes,
        // so it gets an element-sized view of the field. Index was bounds-checked in
        // ResolveProperty.
        const std::uint32_t elem = ECS::FieldElementSize(field.Type);
        ECS::FieldInfo elemInfo = field;
        elemInfo.Size = elem;
        const IFieldSerializer* ser = FieldSerializerRegistry::Resolve(field);
        if (!ser)
            return PropertyApply::Skipped;
        std::uint8_t* elemBytes = fieldBytes + static_cast<std::size_t>(target.ArrayIndex) * elem;
        std::string err;
        if (!ser->Read(value, reinterpret_cast<std::byte*>(elemBytes), elemInfo, ctx, &err))
        {
            if (outError)
                *outError = err;
            return PropertyApply::Failed;
        }
        return PropertyApply::Applied;
    }

    if (target.SplitElement >= 0)
    {
        if (!IsFloat3Field(field))
            return PropertyApply::Skipped; // descriptor/field drift — skip rather than corrupt
        SceneValue v;
        std::string err;
        if (!ParseValue(value, v, &err) ||
            (v.Kind != SceneValueKind::Float && v.Kind != SceneValueKind::Int))
        {
            if (outError)
                *outError = err.empty() ? "expected number" : err;
            return PropertyApply::Failed;
        }
        float x = static_cast<float>(EffectSceneValueAsNumber(v));
        if (!ClampFloatToLoadRange(x, *target.IO, &err))
        {
            if (outError)
                *outError = err;
            return PropertyApply::Failed;
        }
        std::memcpy(fieldBytes + target.SplitElement * sizeof(float), &x, sizeof(float));
        return PropertyApply::Applied;
    }

    if (target.IO && target.IO->TupleVec3)
    {
        if (!IsFloat3Field(field))
            return PropertyApply::Skipped;
        Float3 out;
        if (!ParseFloat3(value, out))
        {
            if (outError)
                *outError = "expected (x, y, z)";
            return PropertyApply::Failed;
        }
        std::memcpy(fieldBytes, &out.X, sizeof(float));
        std::memcpy(fieldBytes + sizeof(float), &out.Y, sizeof(float));
        std::memcpy(fieldBytes + 2 * sizeof(float), &out.Z, sizeof(float));
        return PropertyApply::Applied;
    }

    const IFieldSerializer* ser = FieldSerializerRegistry::Resolve(field);
    if (!ser)
    {
        Logger::Log::Warning("Scene: '{}.{}' has a field type with no scene form; the line is skipped", componentName,
                             std::string(property));
        return PropertyApply::Skipped;
    }

    float previousFloat{};
    const bool restoreFloatOnClampFail =
        target.IO && target.IO->HasClamp && field.Type == ECS::FieldTypeId::Float && field.Size == sizeof(float);
    if (restoreFloatOnClampFail)
        std::memcpy(&previousFloat, fieldBytes, sizeof(float));

    std::string err;
    if (!ser->Read(value, reinterpret_cast<std::byte*>(fieldBytes), field, ctx, &err))
    {
        if (outError)
            *outError = err;
        return PropertyApply::Failed;
    }
    if (target.IO && !ApplyLoadClamp(std::as_writable_bytes(std::span(bytes)), field, *target.IO, &err))
    {
        if (restoreFloatOnClampFail)
            std::memcpy(fieldBytes, &previousFloat, sizeof(float));
        if (outError)
            *outError = err;
        return PropertyApply::Failed;
    }
    return PropertyApply::Applied;
}

// Calls emit(key, suffix, value) for each line that a save writes for the field `f` of the component `component` of the
// type `typeId`, whose bytes are `bytes`. `defaults` returns the default bytes of the component, for a struct array.
// `replaced` as in ResolveStructArrayIn.
template <typename Defaults, typename Emit>
void WriteFieldLines(ECS::ComponentTypeId typeId, std::string_view component, const PostProcessEffectDescriptor* desc,
                     const std::vector<ECS::StructTable>* replaced, const ECS::FieldInfo& f,
                     std::span<const std::uint8_t> bytes, const Defaults& defaults, const SceneWriteContext& ctx,
                     const Emit& emit)
{
    if (ECS::HasAnyFlag(f.Flags, ECS::FieldFlags::Transient) || ECS::HasAnyFlag(f.Flags, ECS::FieldFlags::Hidden))
        return;
    if (static_cast<std::size_t>(f.Offset) + f.Size > bytes.size())
        return;

    const EffectFieldIO* io = desc ? PostProcessEffectRegistry::FindFieldIO(*desc, f.Name) : nullptr;
    if (io && io->SkipSerialize)
        return; // legacy load-only key
    const std::string_view key = SerializedKeyFor(f, io);

    if (io && (io->SplitRgb || io->TupleVec3))
    {
        if (!IsFloat3Field(f))
            return; // descriptor/field drift: the field is not the float[3] the descriptor names
        const std::uint8_t* fieldBytes = bytes.data() + f.Offset;
        Float3 value;
        std::memcpy(&value.X, fieldBytes, sizeof(float));
        std::memcpy(&value.Y, fieldBytes + sizeof(float), sizeof(float));
        std::memcpy(&value.Z, fieldBytes + 2 * sizeof(float), sizeof(float));
        if (io->SplitRgb)
        {
            emit(key, "R", FormatFloat(value.X));
            emit(key, "G", FormatFloat(value.Y));
            emit(key, "B", FormatFloat(value.Z));
        }
        else
        {
            emit(key, {}, FormatFloat3(value.X, value.Y, value.Z));
        }
        return;
    }

    if (io && io->EnumAsInt)
    {
        std::int64_t value = 0;
        ECS::ReadFieldInteger(f, std::as_bytes(bytes), 0, value);
        emit(key, {}, std::to_string(value));
        return;
    }

    if (f.ElementStruct != 0)
    {
        // The reader starts from the component's default bytes, so an element is compared
        // with those, not with its struct's own default.
        const std::span<const std::uint8_t> ownerDefaults = defaults();
        if (ownerDefaults.size() != bytes.size())
        {
            Logger::Log::Warning("Scene: '{}' has no default bytes to compare its '{}' table with; "
                                 "the table is not saved",
                                 component, f.Name);
            return;
        }
        std::vector<StructArrayLine> lines;
        WriteStructArrayLines(replaced, f, bytes.data() + f.Offset, ownerDefaults.data() + f.Offset, ctx,
                              component, std::string(key), lines);
        for (const StructArrayLine& line : lines)
            emit(key, std::string_view(line.Suffix).substr(key.size()), line.Value);
        return;
    }

    if (IsAssetGuidArrayField(f))
    {
        // One "<Name><index> = [path=... guid=...]" line per non-null element; null
        // slots omit their line and load back as empty (the codec's null-omission
        // rule, element-wise), so a pool round-trips its exact slot layout. A save that writes
        // every field writes a null slot as its clear form `0`.
        const IFieldSerializer* ser = FieldSerializerRegistry::Resolve(f);
        if (!ser)
            return;
        const std::uint32_t elem = ECS::FieldElementSize(f.Type);
        ECS::FieldInfo elemInfo = f;
        elemInfo.Size = elem;
        const std::uint32_t count = f.Size / elem;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            const std::byte* elemBytes =
                reinterpret_cast<const std::byte*>(bytes.data() + f.Offset + i * elem);
            const std::string value = ser->Write(elemBytes, elemInfo, ctx);
            if (value.empty())
                continue;
            emit(key, std::to_string(i), value);
        }
        return;
    }

    const IFieldSerializer* ser = ECS::HasSceneLines(f) ? FieldSerializerRegistry::Resolve(f) : nullptr;
    if (!ser)
    {
        ReportFieldWithNoSceneForm(typeId, f, component, {}, key);
        return;
    }

    const std::byte* fieldBytes = reinterpret_cast<const std::byte*>(bytes.data() + f.Offset);
    const std::string value = ser->Write(fieldBytes, f, ctx);
    if (value.empty())
        return; // serializer opted to omit the field (e.g. a null asset reference)
    emit(key, {}, value);
}

// Appends "key" + "suffix" to `out` in the spelling of a saved line. Effect components keep the hand-written schemas'
// lowerCamel key dialect ("thresholdLsb", "colorR"), so historical scenes resave byte-identical. Loading is
// case-insensitive either way.
void AppendLineKey(const PostProcessEffectDescriptor* desc, std::string_view key, std::string_view suffix,
                   std::string& out)
{
    const std::size_t keyStart = out.size();
    out.append(key);
    if (desc)
        out[keyStart] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[keyStart])));
    out += suffix;
}

// Whether one of `fields` has a name that is also the name of an array in `fields` and an index, as "Layer2" is for
// "Layer". Looks into the elements of the struct arrays too.
bool HasNameOfAnElement(std::span<const ECS::FieldInfo> fields)
{
    for (const ECS::FieldInfo& array : fields)
    {
        if (!ECS::HasSceneLines(array) || ECS::CountElementsWithKeys(array) == 0)
            continue;
        if (std::ranges::any_of(fields, [&array](const ECS::FieldInfo& f)
                                { return ECS::SceneKeyIndexAfter(f.Name, array.Name).has_value(); }))
            return true;
        ECS::StructArrayLayout layout;
        if (ECS::ComponentFieldRegistry::ResolveStructArray(array, layout) && HasNameOfAnElement(layout.ElementFields))
            return true;
    }
    return false;
}

// Warns once for each two fields in a process that a load does not give the line `key`, which a save writes for the
// field `f`, back to that field.
void ReportKeyOfTwoValues(ECS::ComponentTypeId typeId, std::string_view component,
                          const PostProcessEffectDescriptor* desc, const ECS::FieldInfo& f, std::string_view key)
{
    const KeyReadings readings = ResolveProperty(typeId, desc, key);
    if (!readings.First.Field || (!readings.Second.Field && readings.First.Field->Name == f.Name))
        return;
    // The two fields in the order of the readings, so that a line of each one gives the same pair.
    const std::string_view oneName = readings.Second.Field ? readings.First.Field->Name : f.Name;
    const ResolvedProperty& other = readings.Second.Field ? readings.Second : readings.First;
    static std::mutex mutex;
    static FlatSet<std::string> reported;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (!reported.Insert(std::format("{}.{}/{}", component, oneName, other.Field->Name)))
            return;
    }
    Logger::Log::Warning("Scene: a save writes the line '{}.{}' for {} and for {}, so the next load does not give both "
                         "values back. Rename one of the two fields in the component, set the values of the renamed "
                         "field again, and save. No name may be the name of an array with a number after it",
                         component, key, readings.Second.Field ? CodeNameOf(readings.First) : std::string(oneName),
                         CodeNameOf(other));
}

// Whether the editor writes a file of `type` for one entity when it saves the scene. A user never chooses such a file.
bool IsWrittenForOneEntity(AssetType type)
{
    return type == AssetType::TerrainHeightLayer || type == AssetType::TerrainZoneData ||
           type == AssetType::NavigationSurfaceData;
}

// Whether EnumerateAssetReferences visits `field`: one asset reference or an array of them, not transient.
bool IsEnumeratedAssetField(const ECS::FieldInfo& field)
{
    return field.Type == ECS::FieldTypeId::AssetGuid && !ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Transient);
}

// The asset reference at `bytes`; null when it names no asset.
GUID AssetAt(const std::uint8_t* bytes)
{
    std::uint8_t raw[GUID::kSize];
    std::memcpy(raw, bytes, GUID::kSize);
    return GUID::FromBytes(raw);
}

// Visits the asset references in the elements of the struct array `array`, whose bytes are `bytes`. A reference has the
// key of its saved line without the component: "Parts3.Mesh" for the prefix "Parts".
void VisitStructArrayAssets(const ECS::FieldInfo& array, const std::uint8_t* bytes, const std::string& prefix,
                            const ISceneComponentSchema::AssetRefVisitor& visitor)
{
    ECS::StructArrayLayout layout;
    if (!HoldsAssetField(array.ElementStruct) || !ECS::ComponentFieldRegistry::ResolveStructArray(array, layout))
        return;
    for (std::uint32_t index = 0; index < layout.Count; ++index)
    {
        const std::uint8_t* element = bytes + static_cast<std::size_t>(index) * layout.Stride;
        for (const ECS::FieldInfo& field : layout.ElementFields)
        {
            if (field.Offset + field.Size > layout.Stride)
                continue;
            if (IsNestedStructArrayField(field))
                VisitStructArrayAssets(field, element + field.Offset, std::format("{}{}.{}", prefix, index, field.Name),
                                       visitor);
            else if (field.Type == ECS::FieldTypeId::AssetGuid && IsSerializableElementField(field))
                if (const GUID guid = AssetAt(element + field.Offset); !guid.IsNull())
                    visitor(guid, static_cast<AssetType>(field.AssetCategory), std::string_view{},
                            std::format("{}{}.{}", prefix, index, field.Name));
        }
    }
}
} // namespace

bool HoldsEntityField(ECS::ComponentTypeId typeId)
{
    for (const ECS::FieldInfo& f : ECS::ComponentFieldRegistry::Get(typeId))
    {
        if (f.Type == ECS::FieldTypeId::EntityHandle ||
            (f.ElementStruct != 0 && f.ElementStruct != typeId &&
             HoldsEntityField(f.ElementStruct)))
            return true;
    }
    return false;
}

bool HoldsAssetField(ECS::ComponentTypeId typeId)
{
    return std::ranges::any_of(ECS::ComponentFieldRegistry::Get(typeId), [typeId](const ECS::FieldInfo& field) {
        return IsEnumeratedAssetField(field) || (IsNestedStructArrayField(field) && field.ElementStruct != typeId &&
                                                 HoldsAssetField(field.ElementStruct));
    });
}

ReflectionSceneSchema::ReflectionSceneSchema(ECS::ComponentTypeId typeId, std::string name)
    : m_TypeId(typeId), m_Name(std::move(name))
{
}

bool ReflectionSceneSchema::LinesFollowComponentBytes() const
{
    return !HoldsEntityField(m_TypeId);
}

bool ReflectionSceneSchema::IsSavedInSettings(const ECS::World& /*world*/, ECS::EntityHandle /*entity*/,
                                              std::string_view property) const
{
    return std::ranges::none_of(ECS::ComponentFieldRegistry::Get(m_TypeId), [&](const ECS::FieldInfo& field)
                                { return IsWrittenForOneEntity(static_cast<AssetType>(field.AssetCategory)) &&
                                         EqualsIgnoreCase(field.Name, property); });
}

void ReflectionSceneSchema::EnumerateAssetReferences(const ECS::World& world, ECS::EntityHandle entity,
                                                     const AssetRefVisitor& visitor) const
{
    std::vector<std::uint8_t> bytes;
    if (!visitor || !world.HasComponent(entity, m_TypeId) || !world.CaptureComponentBytes(entity, m_TypeId, bytes))
        return;
    for (const ECS::FieldInfo& f : ECS::ComponentFieldRegistry::Get(m_TypeId))
    {
        if (f.Offset + f.Size > bytes.size())
            continue;
        const std::uint8_t* field = bytes.data() + f.Offset;
        if (IsNestedStructArrayField(f))
            VisitStructArrayAssets(f, field, std::string(f.Name), visitor);
        if (!IsEnumeratedAssetField(f))
            continue;
        const std::uint32_t count = f.Size / GUID::kSize;
        for (std::uint32_t index = 0; index < count; ++index)
            if (const GUID guid = AssetAt(field + index * GUID::kSize); !guid.IsNull())
                visitor(guid, static_cast<AssetType>(f.AssetCategory), std::string_view{},
                        count == 1 ? std::string(f.Name) : std::string(f.Name) + std::to_string(index));
    }
}

void ReflectionSceneSchema::Serialize(const ECS::World& world, ECS::EntityHandle entity,
                                      const SceneWriteContext& ctx, std::vector<std::string>& outLines) const
{
    if (!world.HasComponent(entity, m_TypeId))
        return;

    const std::span<const ECS::FieldInfo> fields = ECS::ComponentFieldRegistry::Get(m_TypeId);
    // A tag has no field line, so its bare name is its line; the reader adds the tag from it.
    if (fields.empty())
    {
        outLines.push_back(m_Name);
        return;
    }

    std::vector<std::uint8_t> bytes;
    if (!world.CaptureComponentBytes(entity, m_TypeId, bytes))
        return;

    const std::size_t firstLine = outLines.size();
    const PostProcessEffectDescriptor* desc = PostProcessEffectRegistry::Find(m_TypeId);
    // What the reader starts a missing component from; fetched once, and only for a component
    // that has a struct array to compare against it.
    std::vector<std::uint8_t> ownerDefaults;
    bool ownerDefaultsFetched = false;

    const auto defaults = [&]() -> std::span<const std::uint8_t>
    {
        if (!ownerDefaultsFetched)
        {
            ownerDefaultsFetched = true;
            if (!ECS::ComponentFactory::GetDefaultBytes(m_TypeId, ownerDefaults))
                ownerDefaults.clear();
        }
        return ownerDefaults;
    };
    const bool canHaveKeyOfTwoValues = HasNameOfAnElement(fields);
    const ECS::FieldInfo* written = nullptr; // the field whose lines are written
    const auto emitLine = [&](std::string_view key, std::string_view suffix, const std::string& value)
    {
        if (canHaveKeyOfTwoValues)
            ReportKeyOfTwoValues(m_TypeId, m_Name, desc, *written, std::string(key).append(suffix));
        // Build "Component.key = value" in place (one allocation), never std::string(f.Name).
        std::string& line = outLines.emplace_back();
        line.reserve(m_Name.size() + key.size() + suffix.size() + value.size() + 5);
        line += m_Name;
        line += '.';
        AppendLineKey(desc, key, suffix, line);
        line += " = ";
        line += value;
    };

    for (const ECS::FieldInfo& f : fields)
    {
        written = &f;
        WriteFieldLines(m_TypeId, m_Name, desc, nullptr, f, bytes, defaults, ctx, emitLine);
    }

    // A component that writes no field line writes its name, so a load still adds it, with its
    // defaults.
    if (outLines.size() == firstLine)
        outLines.push_back(m_Name);
}

bool ReadsAsAnotherField(ECS::ComponentTypeId typeId, std::string_view key, std::string_view name)
{
    const KeyReadings readings = ResolveProperty(typeId, PostProcessEffectRegistry::Find(typeId), key);
    const auto isAnother = [name](const ECS::FieldInfo* field)
    { return field && !EqualsIgnoreCase(field->Name, name); };
    return isAnother(readings.First.Field) || isAnother(readings.Second.Field);
}

void WriteReplacedFieldLines(const ECS::ComponentLayoutChange& change, std::string_view component,
                             const ECS::FieldInfo& field, std::span<const std::uint8_t> bytes,
                             const SceneWriteContext& ctx, std::vector<FieldLine>& out)
{
    const PostProcessEffectDescriptor* desc = PostProcessEffectRegistry::Find(change.Id);
    const auto defaults = [&change]() -> std::span<const std::uint8_t> { return change.OldDefaults; };
    const auto emitLine = [&](std::string_view key, std::string_view suffix, const std::string& value)
    {
        FieldLine& line = out.emplace_back();
        AppendLineKey(desc, key, suffix, line.Key);
        line.Value = value;
    };
    WriteFieldLines(change.Id, component, desc, &change.OldStructs, field, bytes, defaults, ctx, emitLine);
}

bool ReflectionSceneSchema::ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                                          std::string_view property, std::string_view value, std::string* outError) const
{
    if (!world.HasComponent(entity, m_TypeId))
    {
        if (!ECS::ComponentFactory::Create(world, entity, m_TypeId))
        {
            if (outError)
                *outError = "cannot create component '" + m_Name + "'";
            return false;
        }
    }

    std::vector<std::uint8_t> bytes;
    if (!world.CaptureComponentBytes(entity, m_TypeId, bytes))
    {
        if (outError)
            *outError = "cannot read component '" + m_Name + "'";
        return false;
    }

    const PostProcessEffectDescriptor* desc = PostProcessEffectRegistry::Find(m_TypeId);
    std::string err;
    std::vector<std::string_view> unknownFields;
    const PropertyApply applied = ApplyPropertyToBytes(m_TypeId, m_Name, desc, bytes, ctx, property, value, &err,
                                                       unknownFields);
    ReportUnknownFields(ctx, m_Name, unknownFields);
    if (applied == PropertyApply::Failed)
    {
        if (outError)
            *outError = m_Name + "." + std::string(property) + ": " + err;
        return false;
    }

    if (!world.ApplyComponentBytesImmediate(entity, m_TypeId, bytes))
    {
        if (outError)
            *outError = "cannot apply component '" + m_Name + "'";
        return false;
    }
    return true;
}

bool ReflectionSceneSchema::ApplyProperties(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                                            std::span<const std::pair<std::string_view, std::string_view>> props,
                                            std::string* outError, std::size_t* outFailedIndex) const
{
    // Create + capture + apply once for the whole component, instead of per property. Each
    // property's skip/error rules live in ApplyPropertyToBytes, shared with ApplyProperty.
    if (!world.HasComponent(entity, m_TypeId))
    {
        if (!ECS::ComponentFactory::Create(world, entity, m_TypeId))
        {
            if (outError)
                *outError = "cannot create component '" + m_Name + "'";
            return false;
        }
    }

    std::vector<std::uint8_t> bytes;
    if (!world.CaptureComponentBytes(entity, m_TypeId, bytes))
    {
        if (outError)
            *outError = "cannot read component '" + m_Name + "'";
        return false;
    }

    const PostProcessEffectDescriptor* desc = PostProcessEffectRegistry::Find(m_TypeId);
    std::vector<std::string_view> unknownFields;
    for (std::size_t i = 0; i < props.size(); ++i)
    {
        std::string err;
        if (ApplyPropertyToBytes(m_TypeId, m_Name, desc, bytes, ctx, props[i].first, props[i].second, &err,
                                 unknownFields) == PropertyApply::Failed)
        {
            if (outError)
                *outError = m_Name + "." + std::string(props[i].first) + ": " + err;
            if (outFailedIndex)
                *outFailedIndex = i;
            return false;
        }
    }
    ReportUnknownFields(ctx, m_Name, unknownFields);

    if (!world.ApplyComponentBytesImmediate(entity, m_TypeId, bytes))
    {
        if (outError)
            *outError = "cannot apply component '" + m_Name + "'";
        return false;
    }
    return true;
}

bool ReflectionSceneSchema::AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* outError) const
{
    if (ECS::ComponentFactory::Create(world, entity, m_TypeId))
        return true;
    if (outError)
        *outError = "cannot create component '" + m_Name + "'";
    return false;
}

bool ReflectionSceneSchema::Remove(ECS::World& world, ECS::EntityHandle entity) const
{
    return world.RemoveComponentByTypeIdImmediate(entity, m_TypeId);
}

} // namespace GameEngine::Scene
