#pragma once

#include <algorithm>
#include <cctype>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "Inspectors/InspectorRow.h"
#include "Inspectors/Vector3Row.h"
#include "Logger/Logger.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"
#include "UI/AssetField.h"
#include "UI/Controls/CollapsibleInfoCard.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/EnumField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MaskField.h"
#include "UI/Controls/PictureChoiceField.h"
#include "UI/Controls/TextArea.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/EntityField.h"
#include "UI/InfoCard.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

namespace GameEngine::InspectorUI
{
// Row builders: a label cell and a field cell per row, the layout every inspector row shares.

inline UIElement* AddRow(UIElement* parent)
{
    if (!parent)
        return nullptr;
    auto row = std::make_unique<InspectorRow>();
    row->AddClass("inspector-row");
    UIElement* raw = row.get();
    parent->AddChild(std::move(row));
    return raw;
}

inline Label* AddLabel(UIElement* row, const std::string& text, const char* tooltip = nullptr)
{
    if (!row)
        return nullptr;
    auto cell = std::make_unique<UIElement>();
    cell->AddClass("inspector-label-cell");
    auto label = std::make_unique<Label>();
    label->AddClass("inspector-label");
    label->SetText(text);
    if (tooltip && tooltip[0] != '\0')
        label->SetTooltip(tooltip);
    Label* raw = label.get();
    cell->AddChild(std::move(label));
    row->AddChild(std::move(cell));
    return raw;
}

inline UIElement* AddFieldContainer(UIElement* row)
{
    if (!row)
        return nullptr;
    auto field = std::make_unique<UIElement>();
    field->AddClass("inspector-field");
    UIElement* raw = field.get();
    row->AddChild(std::move(field));
    return raw;
}

/// A row and the three-axis field it holds (AddVector3Row).
template <typename TField>
struct Vector3RowParts
{
    UIElement* Row = nullptr;
    TField* Field = nullptr;
};

/// A row of a caption and a three-axis field (Vector3Field, WorldPositionField) that puts the field under its caption
/// when the field cannot show its values beside it (Vector3Row). The row owns `field`.
template <typename TField>
Vector3RowParts<TField> AddVector3Row(UIElement* parent, const std::string& text, const char* tooltip,
                                      std::unique_ptr<TField> field)
{
    if (!parent || !field)
        return {};
    auto row = std::make_unique<Vector3Row>();
    row->AddClass("inspector-row");
    Vector3Row* rowRaw = row.get();
    parent->AddChild(std::move(row));
    Label* label = AddLabel(rowRaw, text, tooltip);
    UIElement* cell = AddFieldContainer(rowRaw);
    TField* fieldRaw = field.get();
    cell->AddChild(std::move(field));
    rowRaw->Bind(label->GetParent(), cell, fieldRaw);
    return {rowRaw, fieldRaw};
}

/// A row of a caption and the Editor's three-axis field showing `value`, as the Transform's rows show theirs. `id` names
/// the field, and `id`.X, `id`.Y and `id`.Z its axes. Reset puts the field back to zero on each axis.
inline Vector3RowParts<Vector3Field> AddVector3FieldRow(UIElement* parent, const std::string& text, const char* tooltip,
                                                        const std::string& id, const Rendering::Vector3& value)
{
    auto field = std::make_unique<Vector3Field>();
    field->AddClass("inspector-vector3");
    field->ConfigureComponentIds(id);
    field->SetValue(value);
    field->SetDefaultValue(Rendering::Vector3(0.0f, 0.0f, 0.0f));
    return AddVector3Row(parent, text, tooltip, std::move(field));
}

/// The default share of an Inspector row that its label column takes, in percent. The `:root` rule of
/// inspector.css holds the same default.
inline constexpr float kDefaultInspectorLabelWidthPercent = 45.0f;

/// Stylesheet setting the Inspector's row gap, indent, and label width custom properties on `:root`.
inline std::string InspectorRowStylesheet(float indentPx, float gapPx, float labelWidthPercent)
{
    return ":root { --inspector-row-gap: " + FormatFixed(gapPx, 0) +
           "px; --inspector-row-indent: " + FormatFixed(indentPx, 0) +
           "px; --inspector-label-width: " + FormatFixed(labelWidthPercent, 0) + "%; }";
}

// The label of `row`: a direct inspector-field-label child, or the inspector-label in its label cell. Null when the
// row has no label.
inline UIElement* RowLabel(UIElement* row)
{
    if (!row)
        return nullptr;
    for (const auto& cell : row->GetChildren())
    {
        if (cell->HasClass("inspector-field-label"))
            return cell.get();
        if (!cell->HasClass("inspector-label-cell"))
            continue;
        for (const auto& label : cell->GetChildren())
            if (label->HasClass("inspector-label"))
                return label.get();
    }
    return nullptr;
}

// Shows or hides the override marks on `row`: the bold label (RowLabel) and the override edge in the Inspector's
// gutter.
inline void SetRowOverridden(UIElement* row, bool overridden)
{
    if (!row)
        return;
    if (UIElement* label = RowLabel(row))
    {
        if (overridden)
            label->AddClass("inspector-label-overridden");
        else
            label->RemoveClass("inspector-label-overridden");
    }
    UIElement* mark = nullptr;
    for (const auto& cell : row->GetChildren())
        if (cell->HasClass("inspector-override-mark"))
            mark = cell.get();
    if (!overridden && mark)
        row->RemoveChild(mark);
    if (!overridden || mark)
        return;
    auto newMark = std::make_unique<UIElement>();
    newMark->AddClass("inspector-override-mark");
    newMark->AddClass("inspector-override-mark-row");
    row->AddChild(std::move(newMark));
}

// A row that holds one action in the value column: an empty label cell and one field cell. Adds
// `rowClass` to the row and returns the field cell, whose parent is the row.
inline UIElement* AddActionRow(UIElement* parent, const char* rowClass)
{
    UIElement* row = AddRow(parent);
    if (!row)
        return nullptr;
    row->AddClass(rowClass);
    AddLabel(row, "");
    return AddFieldContainer(row);
}

// Enables or disables every inspector-label under `node`, so a row's label reads with its row.
inline void SetRowLabelsEnabled(UIElement* node, bool enabled)
{
    for (const auto& child : node->GetChildren())
    {
        if (child->HasClass("inspector-label"))
            child->SetEnabled(enabled);
        SetRowLabelsEnabled(child.get(), enabled);
    }
}

// Sets `tooltip` on every row label (class "inspector-label") under `node`.
inline void SetRowLabelsTooltip(UIElement* node, const char* tooltip)
{
    for (const auto& child : node->GetChildren())
    {
        if (child->HasClass("inspector-label"))
            child->SetTooltip(tooltip);
        SetRowLabelsTooltip(child.get(), tooltip);
    }
}

// Enables or disables `node` and every element under it.
inline void SetSubtreeEnabled(UIElement* node, bool enabled)
{
    node->SetEnabled(enabled);
    for (const auto& child : node->GetChildren())
        SetSubtreeEnabled(child.get(), enabled);
}

// The nearest ancestor of `control` that is an inspector row (class "inspector-row"), or null when
// `control` is null or sits in no row.
inline UIElement* RowOfControl(UIElement* control)
{
    if (!control)
        return nullptr;
    for (UIElement* up = control->GetParent(); up; up = up->GetParent())
    {
        if (up->HasClass("inspector-row"))
            return up;
    }
    return nullptr;
}

// Makes the inspector row holding `control` active or inactive. The disabled row is what blocks
// input to everything in it, label scrub included (the UI manager delivers no press, key or focus
// into a disabled element). The control, every element inside it and the row's labels are disabled
// too only for their look (Toggle.css, FloatField.css, Dropdown.css, inspector.css:
// .inspector-label:disabled, .inspector-row:disabled), which keys off each element's own state: an
// EnumField's look is its inner .dropdown's.
inline void SetRowOfControlEnabled(UIElement* control, bool enabled)
{
    if (!control)
        return;
    SetSubtreeEnabled(control, enabled);
    if (UIElement* row = RowOfControl(control))
    {
        row->SetEnabled(enabled);
        SetRowLabelsEnabled(row, enabled);
    }
}

// Makes the inspector row holding `control` inactive (SetRowOfControlEnabled). A non-empty `reason`
// becomes the control's tooltip.
inline void DisableRowOfControl(UIElement* control, const char* reason = nullptr)
{
    if (!control)
        return;
    SetRowOfControlEnabled(control, false);
    if (reason)
        control->SetTooltip(reason);
}

// Makes the inspector row `row` and everything in it inactive: the whole-row form of
// DisableRowOfControl, for rows whose controls the caller does not hold (reflected rows). Every
// element under the row is disabled, as each control's inactive look keys off its own state. A
// non-empty `reason` becomes the tooltip of the row and of its labels, so a hover on the label shows it too.
inline void DisableRow(UIElement* row, const char* reason = nullptr)
{
    if (!row)
        return;
    SetSubtreeEnabled(row, false);
    if (!reason)
        return;
    row->SetTooltip(reason);
    SetRowLabelsTooltip(row, reason);
}

// A FloatField by default; DoubleField for a float64 value.
template <typename RealField = FloatField>
inline RealField* AddFloat(UIElement* parent, typename RealField::ValueType value)
{
    auto field = std::make_unique<RealField>();
    auto* raw = field.get();
    raw->SetValue(value);
    parent->AddChild(std::move(field));
    return raw;
}

inline IntField* AddInt(UIElement* parent, int value)
{
    auto field = std::make_unique<IntField>();
    auto* raw = field.get();
    raw->SetValue(value);
    parent->AddChild(std::move(field));
    return raw;
}

inline Toggle* AddToggle(UIElement* parent, bool value)
{
    auto toggle = std::make_unique<Toggle>();
    auto* raw = toggle.get();
    raw->SetValue(value);
    parent->AddChild(std::move(toggle));
    return raw;
}

inline TextField* AddTextRow(UIElement* parent, const std::string& labelText,
                             const std::string& initial, const char* tooltip = nullptr)
{
    auto* row = AddRow(parent);
    AddLabel(row, labelText, tooltip);
    auto field = std::make_unique<TextField>();
    field->SetValue(initial);
    field->AddClass("inspector-text-field");
    if (tooltip && tooltip[0] != '\0')
        field->SetTooltip(tooltip);
    auto* result = field.get();
    AddFieldContainer(row)->AddChild(std::move(field));
    return result;
}

// A row with the label cell and `field` in its field cell, for a field the caller builds. Returns the
// field, or null when `parent` is null.
template <typename T>
T* AddFieldRow(UIElement* parent, const std::string& labelText, std::unique_ptr<T> field,
               const char* tooltip = nullptr)
{
    UIElement* row = AddRow(parent);
    if (!row)
        return nullptr;
    AddLabel(row, labelText, tooltip);
    T* raw = field.get();
    AddFieldContainer(row)->AddChild(std::move(field));
    return raw;
}

// A row for a picture choice field. The row's modifier class keeps the label at the top of the
// tiles, not at their middle. Returns the field, or null when `parent` is null.
inline EditorUI::PictureChoiceField* AddPictureChoiceRow(UIElement* parent, const std::string& labelText,
                                                         std::unique_ptr<EditorUI::PictureChoiceField> field,
                                                         const char* tooltip = nullptr)
{
    EditorUI::PictureChoiceField* raw = AddFieldRow(parent, labelText, std::move(field), tooltip);
    if (raw)
        RowOfControl(raw)->AddClass("picture-choice-row");
    return raw;
}

// Adds `control`, a control that builds itself from its own layout, to `parent`. Returns the control,
// or null when `parent` is null.
template <typename T>
T* AddControl(UIElement* parent, std::unique_ptr<T> control)
{
    if (!parent)
        return nullptr;
    T* raw = control.get();
    parent->AddChild(std::move(control));
    return raw;
}

// The index of the option of `options` whose value is `value`, or -1 when no option has it.
inline int OptionIndexOfValue(const std::vector<Dropdown::Option>& options, std::string_view value)
{
    const auto found = std::find_if(options.begin(), options.end(),
                                    [value](const Dropdown::Option& option) { return option.value == value; });
    return found == options.end() ? -1 : static_cast<int>(found - options.begin());
}

inline Dropdown* AddDropdownRow(UIElement* parent, const std::string& labelText,
                                const std::vector<Dropdown::Option>& options, int selectedIndex,
                                const char* tooltip = nullptr)
{
    UIElement* row = AddRow(parent);
    AddLabel(row, labelText, tooltip);
    UIElement* fieldContainer = AddFieldContainer(row);

    auto dropdown = std::make_unique<Dropdown>();
    dropdown->SetOptions(options, selectedIndex);
    dropdown->AddClass("inspector-dropdown");
    Dropdown* raw = dropdown.get();
    fieldContainer->AddChild(std::move(dropdown));
    return raw;
}

// A dropdown that runs an action instead of holding a value: nothing is selected, so it reads as
// `prompt`. The caller wires SetOnValueChanged. Returns the dropdown, or null when `parent` is null.
inline Dropdown* AddActionDropdown(UIElement* parent, const std::vector<Dropdown::Option>& options,
                                   const std::string& prompt)
{
    // SetOptions selects the first option for an index out of range; the silent call clears it.
    auto dropdown = std::make_unique<Dropdown>();
    dropdown->SetOptions(options, -1);
    dropdown->SetSelectedIndexWithoutNotify(-1);
    dropdown->SetNoSelectionText(prompt);
    dropdown->AddClass("inspector-dropdown");
    return AddControl(parent, std::move(dropdown));
}

// A row whose value is a set of options, each with its own bit: the label cell and a MaskField. The
// caller wires SetOnBitsChanged and, for a multi-selection, SetMixedBits.
inline MaskField* AddMaskRow(UIElement* parent, const std::string& labelText, std::span<const MaskOption> options,
                             uint32_t value, const char* tooltip = nullptr)
{
    UIElement* row = AddRow(parent);
    AddLabel(row, labelText, tooltip);
    UIElement* fieldContainer = AddFieldContainer(row);

    auto field = std::make_unique<MaskField>();
    field->SetOptions(options);
    field->SetValueWithoutNotify(value);
    field->AddClass("inspector-dropdown");
    MaskField* raw = field.get();
    fieldContainer->AddChild(std::move(field));
    return raw;
}

template <typename T, size_t N>
EnumField<T>* AddEnumRow(UIElement* parent, const std::string& labelText,
                         const EnumEntry<T> (&entries)[N], T currentValue,
                         const char* tooltip = nullptr)
{
    UIElement* row = AddRow(parent);
    AddLabel(row, labelText, tooltip);
    UIElement* fieldContainer = AddFieldContainer(row);

    auto field = std::make_unique<EnumField<T>>();
    field->SetEntries(entries, currentValue);
    field->GetDropdown()->AddClass("inspector-dropdown");
    EnumField<T>* raw = field.get();
    fieldContainer->AddChild(std::move(field));
    return raw;
}

inline AssetField* AddAssetFieldRow(UIElement* parent,
                                    const std::string& labelText,
                                    const GUID& initial,
                                    const std::vector<AssetType>& acceptedTypes,
                                    AssetRegistry* registry,
                                    std::function<void(const GUID&)> onChanged,
                                    IThumbnailProvider* thumbnails = nullptr,
                                    const char* tooltip = nullptr)
{
    UIElement* row = AddRow(parent);
    AddLabel(row, labelText, tooltip);
    UIElement* fieldContainer = AddFieldContainer(row);

    auto field = std::make_unique<AssetField>();
    field->AddClass("dropdown-asset-field");
    field->SetAcceptedTypes(acceptedTypes);
    field->SetAssetRegistry(registry);
    if (thumbnails)
        field->SetThumbnailProvider(thumbnails);
    field->SetValue(initial);
    if (tooltip)
        field->SetTooltip(tooltip);
    field->SetOnValueChanged(std::move(onChanged));
    AssetField* raw = field.get();
    fieldContainer->AddChild(std::move(field));
    return raw;
}

inline EntityField* AddEntityFieldRow(UIElement* parent, const std::string& labelText,
                                      ECS::EntityHandle initial, ECS::World* world,
                                      std::function<void(ECS::EntityHandle)> onChanged,
                                      const std::vector<ECS::ComponentTypeId>& required = {},
                                      const char* tooltip = nullptr)
{
    UIElement* row = AddRow(parent);
    AddLabel(row, labelText, tooltip);
    UIElement* fieldContainer = AddFieldContainer(row);

    auto field = std::make_unique<EntityField>();
    field->SetWorld(world);
    if (!required.empty())
        field->SetRequiredComponents(required);
    field->SetValue(initial);
    if (tooltip)
        field->SetTooltip(tooltip);
    field->SetOnValueChanged(std::move(onChanged));
    EntityField* raw = field.get();
    fieldContainer->AddChild(std::move(field));
    return raw;
}

inline std::string AssetPathExtensionText(std::string_view text)
{
    const size_t slash = text.find_last_of("/\\");
    const size_t searchStart = (slash == std::string_view::npos) ? 0 : slash + 1;
    const size_t dot = text.find_last_of('.');
    if (dot == std::string_view::npos || dot < searchStart || dot + 1 >= text.size())
        return "File Extension: (none)";
    return "File Extension: " + std::string(text.substr(dot));
}

// Returns the label, so a row can set its text again. Returns null when `parent` is null.
inline Label* AddTextBlock(UIElement* parent, const std::string& text, const char* cssClass = "inspector-text")
{
    if (!parent)
        return nullptr;

    if (cssClass && std::string_view(cssClass) == "inspector-asset-path")
    {
        auto clip = std::make_unique<UIElement>();
        clip->AddClass("inspector-asset-path-clip");
        clip->SetTooltip(text);

        auto label = std::make_unique<Label>();
        label->AddClass(cssClass);
        label->SetText(AssetPathExtensionText(text));
        Label* shown = label.get();
        clip->AddChild(std::move(label));

        parent->AddChild(std::move(clip));
        return shown;
    }

    auto label = std::make_unique<Label>();
    if (cssClass && cssClass[0] != '\0')
    {
        label->AddClass(cssClass);
    }
    label->SetText(text);
    Label* shown = label.get();
    parent->AddChild(std::move(label));
    return shown;
}

// A row that shows a value the user cannot edit: the label cell, then the value as text across the whole value column,
// where the text of the field inputs starts. A value too long for the column wraps; it is never cut. Each tooltip
// holds the full text that the short label or value leaves out. Returns the value, or null when `parent` is null.
inline Label* AddReadoutRow(UIElement* parent, const std::string& labelText, const char* labelTooltip,
                            const std::string& value, const char* valueTooltip)
{
    UIElement* row = AddRow(parent);
    if (!row)
        return nullptr;
    AddLabel(row, labelText, labelTooltip);
    UIElement* field = AddFieldContainer(row);
    field->AddClass("inspector-field-readout");
    Label* shown = AddTextBlock(field, value);
    if (valueTooltip && valueTooltip[0] != '\0')
        shown->SetTooltip(valueTooltip);
    return shown;
}

inline void AddSelectableTextBlock(UIElement* parent, const std::string& text, const char* cssClass = "inspector-text")
{
    if (!parent)
        return;

    auto ta = std::make_unique<TextArea>();
    ta->SetReadOnly(true);
    if (cssClass && cssClass[0] != '\0')
    {
        ta->AddClass(cssClass);
    }
    ta->SetValue(text);
    parent->AddChild(std::move(ta));
}

inline void AddLine(UIElement* parent, const std::string& text)
{
    AddTextBlock(parent, text, "inspector-text");
}

// Names the file an asset's source lives in. The inspector column leaves ~215px of content width
// once a code gutter is subtracted, which is too narrow to read source in — a wrapped preview there
// runs 3-4 words per line and its gutter numbers stop lining up with the visual rows. Show the path
// and let the Open buttons above do the reading.
inline void AddSourceFileRow(UIElement* parent, const std::filesystem::path& sourcePath)
{
    if (!parent)
        return;

    AddTextBlock(parent, "Source:", "inspector-section-subheader");
    AddTextBlock(parent, PathToNativeUtf8(sourcePath), "inspector-source-path");
}

// Horizontal inset of the content of an asset.
inline constexpr float kAssetContentHorizontalInsetPx = 16.0f;

// The container for the content of the selected asset, in the content root of the Inspector. `ownClass` comes before
// the shared class.
inline UIElement* AddAssetContent(UIElement* contentRoot, const char* ownClass = nullptr)
{
    auto column = std::make_unique<UIElement>();
    if (ownClass)
        column->AddClass(ownClass);
    column->AddClass("inspector-asset-content");
    column->Style()
        .Set(Style::Display, DisplayMode::Flex)
        .Set(Style::FlexDir, FlexDirection::Column)
        .Set(Style::PaddingLeft, StyleLength::Px(kAssetContentHorizontalInsetPx))
        .Set(Style::PaddingRight, StyleLength::Px(kAssetContentHorizontalInsetPx));
    UIElement* const added = column.get();
    contentRoot->AddChild(std::move(column));
    return added;
}

// The container for the rows of a selection of assets that belong to no type, such as Ship in builds. Its first class
// is another one, so that InspectorFocusKeeper can tell the two containers apart.
inline UIElement* AddAssetSelectionContent(UIElement* contentRoot)
{
    return AddAssetContent(contentRoot, "inspector-asset-selection-content");
}

/// The path line of an asset inspector: the file extension, with the full path in its tooltip, as UTF-8 text with the
/// path's own separators. Returns the label, or null when `parent` is null.
inline Label* AddAssetPathRow(UIElement* parent, const std::filesystem::path& assetPath)
{
    return AddTextBlock(parent, PathToNativeUtf8(assetPath), "inspector-asset-path");
}

// Explanatory copy in the panel's info-card treatment. A card reads as a note ABOUT the rows near
// it, which is what this kind of text is; loose text reads as one more row and competes with the
// controls it explains. Use AddLine for a plain line and AddNotice for a state or a problem. Returns the
// card, or null when `parent` is null.
inline EditorUI::CollapsibleInfoCard* AddInfoCard(UIElement* parent, const std::string& text)
{
    return AddControl(parent, std::make_unique<EditorUI::CollapsibleInfoCard>(text));
}

// A full-width row for `control`, a preview of what the rows around it set, such as a recipe's
// preview strip under its build notice. Returns the control, or null when `parent` is null.
template <typename T>
    requires std::derived_from<T, UIElement>
T* AddPreviewRow(UIElement* parent, std::unique_ptr<T> control)
{
    if (!parent)
        return nullptr;
    auto row = std::make_unique<UIElement>();
    row->AddClass("inspector-preview-row");
    T* raw = control.get();
    row->AddChild(std::move(control));
    parent->AddChild(std::move(row));
    return raw;
}

// A notice of `kind` with `text`: a state or a problem of the inspected object. Returns the
// notice, or null when `parent` is null.
inline EditorUI::InspectorNotice* AddNotice(UIElement* parent, const std::string& text,
                                            EditorUI::InspectorNotice::Kind kind)
{
    return AddControl(parent, std::make_unique<EditorUI::InspectorNotice>(text, kind));
}

inline const char* BoolToString(bool v) { return v ? "true" : "false"; }

inline std::string ToHex(uint32_t v)
{
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << v << std::dec;
    return oss.str();
}
/// Returns true if the given UIElement (or any descendant) holds the current keyboard focus.
/// Used by inspector RefreshFromWorld() methods to avoid overwriting fields the user is editing.
inline bool ContainsFocusedElement(const UIElement* root, const std::string& focusId)
{
    if (!root || focusId.empty())
        return false;
    if (root->IsFocusTargetForId(focusId))
        return true;
    for (const auto& ch : root->GetChildren())
    {
        if (ContainsFocusedElement(ch.get(), focusId))
            return true;
    }
    return false;
}

} // namespace GameEngine::InspectorUI
