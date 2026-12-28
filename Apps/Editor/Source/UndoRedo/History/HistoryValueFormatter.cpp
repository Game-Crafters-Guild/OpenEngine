#include "HistoryValueFormatter.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ReflectionJson.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/Controls/FloatField.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor
{
namespace
{
using Json = nlohmann::ordered_json;

// One changed field: its label and its two values as the history row prints them, or a summary line.
struct FieldChange
{
    std::string Label;
    std::string Before;
    std::string After;
    std::string Summary;
    bool IncludeInTitle = true;
};

using FieldChanges = std::vector<FieldChange>;

constexpr std::size_t kMaxStructArrayChanges = 4;

void AppendChange(FieldChanges& changes, std::string_view label, const std::string& before, const std::string& after,
                  bool valuesDiffer = false)
{
    if (before == after && !valuesDiffer)
        return;
    changes.push_back({std::string(label), before, after});
}

std::string FormatChanges(const FieldChanges& changes)
{
    std::string result;
    for (const FieldChange& change : changes)
    {
        if (!result.empty())
            result += '\n';
        if (!change.Summary.empty())
            result += change.Summary;
        else
            result += std::format("{}: {} -> {}", change.Label, change.Before, change.After);
    }
    return result;
}

std::string FormatReference(const std::string& value)
{
    const GUID guid(value);
    if (!guid.IsNull())
    {
        AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
        AssetMetadata metadata;
        if (assets && assets->GetRegistry().TryGetAssetMetadata(guid, metadata))
        {
            const std::string name = metadata.Name.empty() ? metadata.Path.OnDisk().stem().string() : metadata.Name;
            if (!name.empty())
                return Json(name).dump(-1, ' ', false, Json::error_handler_t::replace);
        }
    }
    return Json(value).dump(-1, ' ', false, Json::error_handler_t::replace);
}

std::string FormatValue(const Json& value, bool singlePrecision = false)
{
    if (value.is_string())
        return FormatReference(value.get<std::string>());
    if (value.is_number_float())
        return singlePrecision ? FormatFloat(value.get<float>()) : FormatDouble(value.get<double>());
    if (!value.is_array())
        return value.dump(-1, ' ', false, Json::error_handler_t::replace);
    std::vector<std::string> elements;
    elements.reserve(value.size());
    for (const auto& element : value)
        elements.push_back(FormatValue(element, singlePrecision));
    return std::format("({})", Join(elements, ", "));
}

void DescribeObject(FieldChanges& changes, const Json& before, const Json& after, const std::string& path)
{
    if (before == after)
        return;
    if (!before.is_object() || !after.is_object())
    {
        AppendChange(changes, path, FormatValue(before, true), FormatValue(after, true), true);
        return;
    }
    for (const auto& [key, value] : before.items())
    {
        const std::string label = path.empty() ? IdentifierToWords(key) : std::format("{}.{}", path, IdentifierToWords(key));
        if (after.contains(key))
            DescribeObject(changes, value, after[key], label);
        else
        {
            if (value.is_object())
                DescribeObject(changes, value, Json::object(), label);
            else
                AppendChange(changes, label, FormatValue(value, true), "(absent)", true);
        }
    }
    for (const auto& [key, value] : after.items())
    {
        if (before.contains(key))
            continue;
        const std::string label = path.empty() ? IdentifierToWords(key) : std::format("{}.{}", path, IdentifierToWords(key));
        if (value.is_object())
            DescribeObject(changes, Json::object(), value, label);
        else
            AppendChange(changes, label, "(absent)", FormatValue(value, true), true);
    }
}

// A transform value as the Inspector's number fields show it: about seven significant digits.
std::string FormatInspectorVector(float x, float y, float z)
{
    return std::format("({}, {}, {})", FormatFixedAdaptive(x), FormatFixedAdaptive(y), FormatFixedAdaptive(z));
}

std::string FormatInspectorVector(const Mathematics::Vector3& value)
{
    return FormatInspectorVector(value.x, value.y, value.z);
}

std::string FormatPosition(const Mathematics::WorldPosition& value)
{
    return FormatInspectorVector(static_cast<float>(value.X), static_cast<float>(value.Y), static_cast<float>(value.Z));
}

Mathematics::Vector3 RotationDegrees(const Components::Transform& transform)
{
    Mathematics::Vector3 degrees;
    Components::EulerXYZDegreesFromQuaternion(transform.GetRotation(), degrees.x, degrees.y, degrees.z);
    return degrees;
}

Json ComponentValues(std::span<const ECS::FieldInfo> fields, std::span<const std::uint8_t> bytes)
{
    if (bytes.empty())
        return Json::object();
    std::string json;
    ECS::AppendComponentJson(json, fields, reinterpret_cast<const std::byte*>(bytes.data()));
    return Json::parse(json, nullptr, false);
}

std::string FormatName(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty())
        return "(unnamed)";
    if (bytes.size() != sizeof(Components::Name))
        return "(unavailable)";
    Components::Name value{};
    std::memcpy(&value, bytes.data(), sizeof(value));
    return Json(std::string(value.View())).dump(-1, ' ', false, Json::error_handler_t::replace);
}

bool FieldFits(const ECS::FieldInfo& field, std::span<const std::uint8_t> bytes)
{
    return field.Offset <= bytes.size() && field.Size <= bytes.size() - field.Offset;
}

std::string FieldLabel(const ECS::FieldInfo& field)
{
    if (!field.Label.empty())
        return std::string(field.Label);
    std::string_view name = field.Name;
    if (field.Type == ECS::FieldTypeId::AssetGuid)
    {
        constexpr std::string_view kAssetSuffix = "AssetGuid";
        constexpr std::string_view kGuidSuffix = "Guid";
        if (name.ends_with(kAssetSuffix))
            name.remove_suffix(kAssetSuffix.size());
        else if (name.ends_with(kGuidSuffix))
            name.remove_suffix(kGuidSuffix.size());
    }
    return IdentifierToWords(name);
}

std::string FormatFieldValue(const Json& value, const ECS::FieldInfo& field)
{
    if (field.Type == ECS::FieldTypeId::AssetGuid && value.is_string() && value.get_ref<const std::string&>().empty())
        return "(none)";
    if (field.Type == ECS::FieldTypeId::EntityHandle)
        return value.is_string() ? value.get<std::string>() : std::string("(none)");
    if (!field.EnumNames.empty() && value.is_string())
        return value.get<std::string>();
    return FormatValue(value);
}

// Collects per-element sub-field diffs for a reflected struct array into `changes`.
void CollectStructArrayChanges(FieldChanges& changes, const ECS::FieldInfo& field, const Json& before,
                               const Json& after, const std::string& labelPrefix, std::uint32_t depth)
{
    ECS::StructArrayLayout layout;
    if (depth >= ECS::kMaxStructArrayDepth || !ECS::ComponentFieldRegistry::ResolveStructArray(field, layout) ||
        !before.is_array() || !after.is_array())
    {
        AppendChange(changes, labelPrefix, FormatFieldValue(before, field), FormatFieldValue(after, field), true);
        return;
    }

    const std::size_t slotCount = std::max(before.size(), after.size());
    for (std::size_t slot = 0; slot < slotCount; ++slot)
    {
        const bool hasBefore = slot < before.size() && before[slot].is_object();
        const bool hasAfter = slot < after.size() && after[slot].is_object();
        if (hasBefore && hasAfter && before[slot] == after[slot])
            continue;
        if (!hasBefore || !hasAfter)
        {
            const std::string slotLabel = std::format("{} {}", labelPrefix, slot);
            AppendChange(changes, slotLabel, hasBefore ? FormatValue(before[slot]) : std::string("(absent)"),
                         hasAfter ? FormatValue(after[slot]) : std::string("(absent)"), true);
            continue;
        }
        for (const ECS::FieldInfo& subField : layout.ElementFields)
        {
            if (ECS::HasAnyFlag(subField.Flags, ECS::FieldFlags::Hidden | ECS::FieldFlags::Transient))
                continue;
            const std::string subKey(subField.Name);
            const bool oldHas = before[slot].contains(subKey);
            const bool newHas = after[slot].contains(subKey);
            if (!oldHas && !newHas)
                continue;
            if (oldHas && newHas && before[slot][subKey] == after[slot][subKey])
                continue;
            const std::string subLabel = std::format("{} {} {}", labelPrefix, slot, FieldLabel(subField));
            if (subField.ElementStruct != 0 && oldHas && newHas)
            {
                CollectStructArrayChanges(changes, subField, before[slot][subKey], after[slot][subKey], subLabel,
                                          depth + 1);
                continue;
            }
            AppendChange(changes, subLabel,
                         oldHas ? FormatFieldValue(before[slot][subKey], subField) : std::string("(absent)"),
                         newHas ? FormatFieldValue(after[slot][subKey], subField) : std::string("(absent)"), true);
        }
    }
}

// Bounds a struct array's diff lines so large edits stay readable in the History panel and tooltip.
void AppendBoundedStructArrayChanges(FieldChanges& changes, std::string_view arrayLabel, FieldChanges& arrayChanges)
{
    if (arrayChanges.size() <= kMaxStructArrayChanges)
    {
        for (FieldChange& entry : arrayChanges)
            changes.push_back(std::move(entry));
        return;
    }
    for (std::size_t index = 0; index < kMaxStructArrayChanges; ++index)
    {
        arrayChanges[index].IncludeInTitle = false;
        changes.push_back(std::move(arrayChanges[index]));
    }
    const std::size_t remaining = arrayChanges.size() - kMaxStructArrayChanges;
    FieldChange summary;
    summary.Label = std::string(arrayLabel);
    summary.Summary = std::format("{}: {} more {}", arrayLabel, remaining, remaining == 1 ? "change" : "changes");
    summary.IncludeInTitle = true;
    changes.push_back(std::move(summary));
}

FieldChanges CompareComponent(ECS::ComponentTypeId typeId, std::span<const std::uint8_t> before,
                              std::span<const std::uint8_t> after)
{
    FieldChanges changes;
    if (typeId == ECS::GetComponentTypeId<Components::Name>())
    {
        AppendChange(changes, "Name", FormatName(before), FormatName(after));
        return changes;
    }
    if (before.empty() != after.empty())
    {
        const std::string label = ComponentTypeAsWords(typeId);
        AppendChange(changes, label.empty() ? "Component" : label,
            before.empty() ? "absent" : "present", after.empty() ? "absent" : "present");
        return changes;
    }
    if (typeId == ECS::GetComponentTypeId<Components::Transform>() &&
        before.size() == sizeof(Components::Transform) && after.size() == sizeof(Components::Transform))
    {
        Components::Transform oldTransform;
        Components::Transform newTransform;
        std::memcpy(&oldTransform, before.data(), sizeof(oldTransform));
        std::memcpy(&newTransform, after.data(), sizeof(newTransform));
        AppendChange(changes, "Position", FormatPosition(oldTransform.GetPosition()),
            FormatPosition(newTransform.GetPosition()));
        AppendChange(changes, "Rotation (degrees)", FormatInspectorVector(RotationDegrees(oldTransform)),
            FormatInspectorVector(RotationDegrees(newTransform)));
        AppendChange(changes, "Scale", FormatInspectorVector(oldTransform.GetScale()),
            FormatInspectorVector(newTransform.GetScale()));
        if (!changes.empty())
            return changes;
    }
    std::vector<ECS::FieldInfo> fields;
    for (const auto& field : ECS::ComponentFieldRegistry::Get(typeId))
    {
        if (ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Hidden | ECS::FieldFlags::Transient))
            continue;
        if (FieldFits(field, before) && FieldFits(field, after))
            fields.push_back(field);
    }
    const Json oldValues = ComponentValues(fields, before);
    const Json newValues = ComponentValues(fields, after);
    if (oldValues.is_discarded() || newValues.is_discarded())
        return {};
    for (const auto& field : fields)
    {
        const std::string key(field.Name);
        if (oldValues.contains(key) && newValues.contains(key) && oldValues[key] == newValues[key])
            continue;
        const std::string label = FieldLabel(field);
        if (field.ElementStruct != 0 && oldValues.contains(key) && newValues.contains(key) &&
            oldValues[key].is_array() && newValues[key].is_array())
        {
            FieldChanges arrayChanges;
            CollectStructArrayChanges(arrayChanges, field, oldValues[key], newValues[key], label, 0);
            AppendBoundedStructArrayChanges(changes, label, arrayChanges);
            continue;
        }
        AppendChange(changes, label,
            oldValues.contains(key) ? FormatFieldValue(oldValues[key], field) : "(absent)",
            newValues.contains(key) ? FormatFieldValue(newValues[key], field) : "(absent)", true);
    }
    return changes;
}

FieldChanges CompareMaterial(std::span<const std::uint8_t> before, std::span<const std::uint8_t> after,
                             const std::filesystem::path& path)
{
    // A texture that one file names by its path only and the other by GUID and path is one texture on both sides.
    const AssetManager::ScopedThreadAssetManager assets(EngineCore::GetInstance().TryGetAssetManager());
    MaterialAsset oldMaterial(GUID::Null(), path);
    MaterialAsset newMaterial(GUID::Null(), path);
    if (!oldMaterial.LoadFromData(std::vector<std::uint8_t>(before.begin(), before.end())) ||
        !newMaterial.LoadFromData(std::vector<std::uint8_t>(after.begin(), after.end())))
        return {};
    const Json oldValues = SerializeMaterialDocument(oldMaterial.GetDocument());
    const Json newValues = SerializeMaterialDocument(newMaterial.GetDocument());
    FieldChanges changes;
    DescribeObject(changes, oldValues, newValues, "Value");
    return changes;
}

// The labels without the path of the object that holds them: "Value.Properties.Base Color" -> "Base Color".
std::vector<std::string> Labels(const FieldChanges& changes)
{
    std::vector<std::string> labels;
    for (const FieldChange& change : changes)
    {
        if (!change.IncludeInTitle)
            continue;
        const std::size_t dot = change.Label.rfind('.');
        std::string label = dot == std::string::npos ? change.Label : change.Label.substr(dot + 1);
        if (std::find(labels.begin(), labels.end(), label) == labels.end())
            labels.push_back(std::move(label));
    }
    return labels;
}
} // namespace

std::string HistoryValueFormatter::DescribeComponent(ECS::ComponentTypeId typeId,
    std::span<const std::uint8_t> before, std::span<const std::uint8_t> after)
{
    return FormatChanges(CompareComponent(typeId, before, after));
}

std::string HistoryValueFormatter::DescribeMaterial(std::span<const std::uint8_t> before,
    std::span<const std::uint8_t> after, const std::filesystem::path& path)
{
    return FormatChanges(CompareMaterial(before, after, path));
}

std::vector<std::string> HistoryValueFormatter::ChangedComponentFields(ECS::ComponentTypeId typeId,
    std::span<const std::uint8_t> before, std::span<const std::uint8_t> after)
{
    return Labels(CompareComponent(typeId, before, after));
}

std::vector<std::string> HistoryValueFormatter::ChangedMaterialFields(std::span<const std::uint8_t> before,
    std::span<const std::uint8_t> after, const std::filesystem::path& path)
{
    return Labels(CompareMaterial(before, after, path));
}

std::string HistoryValueFormatter::Title(std::string_view subject, std::span<const std::string> fields)
{
    constexpr std::size_t kMaxTitleFields = 3;
    const std::vector<std::string> shown(fields.begin(), fields.begin() + std::min(fields.size(), kMaxTitleFields));
    std::string what = Join(shown, ", ");
    if (fields.size() > kMaxTitleFields)
        what += std::format(" and {} more", fields.size() - kMaxTitleFields);
    if (subject.empty())
        return what;
    if (what.empty())
        return std::string(subject);
    return std::format("{}: {}", subject, what);
}

std::string HistoryValueFormatter::ObjectList(std::span<const std::string> names)
{
    if (names.empty())
        return {};
    if (names.size() == 1)
        return names.front();
    return std::format("{} and {} more", names.front(), names.size() - 1);
}

std::string HistoryValueFormatter::FileNames(std::span<const std::filesystem::path> paths)
{
    std::vector<std::string> names;
    names.reserve(paths.size());
    for (const std::filesystem::path& path : paths)
        names.push_back(PathToUtf8(path.filename()));
    return ObjectList(names);
}
} // namespace GameEngine::Editor
