#include "Inspectors/DefaultComponentInspector.h"

#include "InspectorRegistry.h"           // InspectorContext
#include "EditorChangeNotifications.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "UndoRedo/UndoRedoService.h"
#include "Inspectors/InspectorColorSwatchRow.h"  // InspectorUI::AddColorSwatchRow / StyleColorSwatch / FormatColorRgb
#include "Inspectors/InspectorDragHelpers.h"  // AddFloatRowWithDrag / AddIntRowWithDrag / AddToggleRow
#include "Inspectors/InspectorUIHelpers.h"    // InspectorUI::AddLine
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"  // MakeComponentSnapshotTargetById
#include "Inspectors/InspectorOverrideRows.h"  // BindFieldRow: the override marks and menu of a field row
#include "Inspectors/PreservedFieldNotice.h"          // AddPreservedFieldNotice, AddAwaitedFieldNotices
#include "Inspectors/RenderLayers/RenderLayerField.h"              // the render layer rows on the project's names
#include "UI/Controls/DoubleField.h"            // reflected float64 rows, exact to the double
#include "UI/Controls/MaskField.h"
#include "UI/Controls/TextField.h"            // editable String / uint rows
#include "UI/Controls/Dropdown.h"             // enum name dropdown (scanner-detected enum fields)
#include "UI/Controls/Label.h"                // the entity header's badge text
#include "UI/Controls/Slider.h"               // compact ocean planar reflection strength slider
#include "UI/StyleProperties.h"               // Style::* for the planar reflection slider row
#include "UI/UIManager.h"                      // GetFocusedElementId for the live-refresh focus skip

#include "ECS/Component/ComponentFactory.h"            // GetDefaultBytes (field defaults and the None value)
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/FieldAccess.h"             // ReadFieldInteger / WriteFieldInteger
#include "ECS/Reflection.h"               // FieldInfo, FieldTypeId, FieldElementSize

#include "ECS/Entity.h"                   // World (CaptureComponentBytes / ApplyComponentBytesImmediate)
#include "Components/Name.h"              // the entity name the header marks
#include "Components/Transform.h"         // Euler <-> Quaternion helpers for the Quat drawer
#include "Core/Engine.h"                  // EngineCore::GetInstance().GetAssetManager() for the asset picker
#include "Assets/AssetRegistry.h"         // AssetRegistry for AssetGuid field pickers
#include "AssetCore/GUID.h"               // GUID (AssetRef field storage)
#include "Types/Color.h"                  // ColorLinear for the Color swatch drawer
#include "Types/ColorUtils.h"             // PackArgbRounded / UnpackArgb for the Color swatch drawer
#include "Types/FormatNumber.h"           // FormatFixed for ocean float presets
#include "Types/ParseNumber.h"            // ParseUnsigned (enum option values)
#include "Types/StringUtils.h"            // IdentifierToWords (row and option labels)

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace GameEngine {
namespace {

using Snapshot = Editor::UndoRedoService::SnapshotTarget::Snapshot;

template <class T>
bool ReadPod(const Snapshot& bytes, std::size_t offset, T& out)
{
    if (offset + sizeof(T) > bytes.size())
        return false;
    std::memcpy(&out, bytes.data() + offset, sizeof(T));
    return true;
}

// True when this field's bytes differ between the primary and any of the other
// selected entities — i.e. the selection disagrees, so the field renders as
// indeterminate ("mixed"). Empty extras (single selection) is never mixed.
bool SpanDiffers(const Snapshot& primary, const std::vector<Snapshot>& extras,
                 std::size_t offset, std::size_t size)
{
    if (offset + size > primary.size())
        return false;
    for (const Snapshot& other : extras)
    {
        if (offset + size > other.size())
            return true;  // layout/size mismatch counts as a difference
        if (std::memcmp(primary.data() + offset, other.data() + offset, size) != 0)
            return true;
    }
    return false;
}

// The layers of a render layer field at `offset` that the selection disagrees on.
uint32 MixedRenderLayerBits(Rendering::RenderLayerMask primary, const std::vector<Snapshot>& extras,
                            std::size_t offset)
{
    uint32 mixed = 0u;
    for (const Snapshot& other : extras)
    {
        Rendering::RenderLayerMask layers;
        if (offset + sizeof(layers) > other.size())
            continue;
        std::memcpy(&layers, other.data() + offset, sizeof(layers));
        mixed |= layers.Bits ^ primary.Bits;
    }
    return mixed;
}

// The snapshot as the component bytes the ECS field accessor reads and writes.
std::span<const std::byte> ComponentBytes(const Snapshot& bytes)
{
    return std::as_bytes(std::span(bytes));
}

std::span<std::byte> WritableComponentBytes(Snapshot& bytes)
{
    return std::as_writable_bytes(std::span(bytes));
}

// Index of the EnumNames entry whose Value equals `value`, or -1 when the stored
// integer is outside the table (a value the scanner never saw). Out-of-table
// values fall back to the numeric field so they stay visible and editable.
int EnumIndexForValue(std::span<const ECS::EnumNameValue> names, std::int64_t value)
{
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        if (names[i].Value == value)
            return static_cast<int>(i);
    }
    return -1;
}

// Holds the interactive-edit state for one widget across a drag sequence.
// onChanging begins the edit lazily (capturing the pre-edit "before" snapshot)
// and previews live; onChanged commits a single undo entry. When there is no
// undo service the writes apply immediately with no history.
struct FieldEditContext
{
    ECS::World* World = nullptr;
    ECS::EntityHandle Entity{};
    ECS::ComponentTypeId TypeId = 0;
    Editor::EditorChangeNotifications* Notify = nullptr;
    Editor::UndoRedoService* Undo = nullptr;
    std::string Label;
    // Additional selected entities that also have this component. An edit is
    // broadcast to all of them and recorded as one undo entry (empty = single edit).
    std::vector<ECS::EntityHandle> Extras;
};

// One undo target for the current edit: a single-entity target when nothing else
// is selected, else a multi-entity target so the whole broadcast is one entry.
inline Editor::UndoRedoService::SnapshotTarget MakeEditTarget(const FieldEditContext& fec)
{
    return fec.Extras.empty()
        ? InspectorDrag::MakeComponentSnapshotTargetById(fec.World, fec.Entity, fec.TypeId, fec.Notify)
        : InspectorDrag::MakeMultiComponentSnapshotTargetById(fec.World, fec.Entity, fec.Extras, fec.TypeId, fec.Notify);
}

// Wire a widget's live/commit callbacks to patch a single field. `patch` writes
// the widget's new value into a freshly captured byte buffer at the right offset.
template <class V, class PatchFn>
void WireEdit(const std::shared_ptr<std::optional<Editor::UndoRedoService::InteractiveEdit>>& editState,
              const FieldEditContext& fec, PatchFn patch,
              std::function<void(V)>& outChanging, std::function<void(V)>& outChanged)
{
    auto applyLive = [fec, patch](V value) {
        const auto applyOne = [&](ECS::EntityHandle e) {
            Snapshot bytes;
            if (!fec.World || !fec.World->CaptureComponentBytes(e, fec.TypeId, bytes))
                return;
            patch(bytes, value);
            fec.World->ApplyComponentBytesImmediate(e, fec.TypeId, bytes);
        };
        applyOne(fec.Entity);
        for (ECS::EntityHandle e : fec.Extras)
            applyOne(e);
    };

    outChanging = [editState, fec, applyLive](V value) {
        if (!fec.Undo)
        {
            applyLive(value);
            return;
        }
        if (!editState->has_value() || !editState->value())
            editState->emplace(fec.Undo->BeginInteractiveEdit(fec.Label, MakeEditTarget(fec)));
        editState->value().Preview([&]() { applyLive(value); });
    };

    outChanged = [editState, fec, applyLive](V value) {
        if (!fec.Undo)
        {
            applyLive(value);
            return;
        }
        if (!editState->has_value() || !editState->value())
            editState->emplace(fec.Undo->BeginInteractiveEdit(fec.Label, MakeEditTarget(fec)));
        if (!editState->value())
            return;
        applyLive(value);
        // Move the edit out and clear the shared state before Commit: Commit fires
        // Notify (which fans out across all edited entities), and were that ever to
        // rebuild the inspector synchronously it would destroy this lambda mid-call.
        // Committing a local keeps that safe.
        auto edit = std::move(editState->value());
        editState->reset();
        edit.Commit();
    };
}

} // namespace

std::string FieldDisplayName(const ECS::FieldInfo& field)
{
    if (!field.Label.empty())
        return std::string(field.Label);
    return IdentifierToWords(field.Name);
}

std::string EnumDisplayName(const ECS::EnumNameValue& value)
{
    if (!value.Label.empty())
        return std::string(value.Label);
    return IdentifierToWords(value.Name);
}

namespace {

// "Mesh 1" for the first of several elements: counted from one, as the rest of the inspector counts slots.
std::string ElementLabel(std::string_view name, std::uint32_t index, std::uint32_t count)
{
    std::string label(name);
    if (count > 1)
        label += " " + std::to_string(index + 1);
    return label;
}

// A labeled row backed by a TextField (for String and editable-uint fields).
TextField* AddTextFieldRow(UIElement* parent, const std::string& label, const std::string& initial,
                           const char* tooltip = nullptr)
{
    UIElement* row = InspectorUI::AddRow(parent);
    InspectorUI::AddLabel(row, label, tooltip);
    UIElement* fieldContainer = InspectorUI::AddFieldContainer(row);
    auto text = std::make_unique<TextField>();
    text->SetValue(initial);
    text->AddClass("inspector-text-field");
    if (tooltip)
        text->SetTooltip(tooltip);
    TextField* raw = text.get();
    fieldContainer->AddChild(std::move(text));
    return raw;
}

// Apply a discrete byte-patch to the primary + every extra entity as ONE undo
// entry. Used by widgets that commit in a single shot (text fields, the entity
// picker) rather than through a drag gesture.
void CommitFieldPatch(const FieldEditContext& fec, const std::function<void(Snapshot&)>& patch)
{
    const auto applyOne = [&](ECS::EntityHandle e) {
        Snapshot bytes;
        if (fec.World && fec.World->CaptureComponentBytes(e, fec.TypeId, bytes))
        {
            patch(bytes);
            fec.World->ApplyComponentBytesImmediate(e, fec.TypeId, bytes);
        }
    };
    if (!fec.Undo)
    {
        applyOne(fec.Entity);
        for (ECS::EntityHandle e : fec.Extras)
            applyOne(e);
        return;
    }
    fec.Undo->CommitPendingEdit();
    auto edit = fec.Undo->BeginInteractiveEdit(fec.Label, MakeEditTarget(fec));
    applyOne(fec.Entity);
    for (ECS::EntityHandle e : fec.Extras)
        applyOne(e);
    edit.Commit();
}

// Commit a TextField edit as a single undo entry: writeFn patches the component
// bytes from the field's current string value.
void WireTextCommit(TextField* tf, const FieldEditContext& fec,
                    std::function<void(Snapshot&, const std::string&)> writeFn)
{
    tf->SetOnCommit([tf, fec, writeFn]() {
        const std::string value = tf->GetValue();
        CommitFieldPatch(fec, [&](Snapshot& bytes) { writeFn(bytes, value); });
    });
}

// ---- Play-mode live-value refresh ------------------------------------------
//
// Widgets emitted below come from a one-shot byte capture. To keep them live
// while gameplay mutates the component, each in-place-refreshable widget also
// records a FieldRefreshEntry: a thunk that re-reads its field from a fresh
// capture and pushes the value back WITHOUT firing edit callbacks. One
// SimulationRefreshCallbacks entry per component section replays the plan at the
// ~10 Hz sim-refresh cadence (registered at the end of the emit loop). The thunk
// is chosen in the same switch that builds the widget, so no per-field dispatch
// runs on the tick. Each thunk early-outs when the widget already displays the
// fresh value BEFORE calling SetValueWithoutNotify: text-backed fields
// (FloatField/IntField/TextField) reformat unconditionally past Field<T>'s base
// equality check (TextFieldBase::SetValueWithoutNotify, e.g. FloatField builds an
// ostringstream every call), so leaving the compare to the widget would cost an
// idle OceanSurface ~90 string formats per tick. The thunk-level compare keeps an
// unchanged component's replay to comparisons only.
struct FieldRefreshEntry
{
    std::function<void(const Snapshot& bytes, const std::string& focusId)> Apply;
};

using RefreshPlan = std::vector<FieldRefreshEntry>;

// Never overwrite a widget the user is editing. Keyboard/text edits hold focus
// (caught by ContainsFocusedElement); a label drag-scrub does NOT focus the field,
// so it is caught via the shared InspectorDrag drag state.
bool ShouldSkipFieldRefresh(const UIElement* widget, const std::string& focusId)
{
    if (!widget)
        return true;
    if (InspectorUI::ContainsFocusedElement(widget, focusId))
        return true;
    const InspectorDrag::DragState& drag = InspectorDrag::GetDragState();
    return widget == drag.draggingRealField || widget == drag.draggingIntField ||
           widget == drag.draggingSlider || widget == drag.draggingToggle;
}

void RecordToggleRefresh(RefreshPlan* plan, Toggle* toggle, std::size_t offset)
{
    if (!plan || !toggle)
        return;
    plan->push_back({[toggle, offset](const Snapshot& bytes, const std::string& focusId) {
        if (ShouldSkipFieldRefresh(toggle, focusId))
            return;
        std::uint8_t cur = 0;
        if (!ReadPod(bytes, offset, cur))
            return;
        toggle->SetValueWithoutNotify(cur != 0);
    }});
}

void RecordFloatFieldRefresh(RefreshPlan* plan, FloatField* field, std::size_t offset)
{
    if (!plan || !field)
        return;
    plan->push_back({[field, offset](const Snapshot& bytes, const std::string& focusId) {
        if (ShouldSkipFieldRefresh(field, focusId))
            return;
        float cur = 0.0f;
        if (!ReadPod(bytes, offset, cur))
            return;
        if (field->GetValue() == cur)  // exact: we set precisely what we read last tick
            return;
        field->SetValueWithoutNotify(cur);
    }});
}

void RecordSliderRefresh(RefreshPlan* plan, const InspectorDrag::SliderWithFloatValueRow& row, std::size_t offset)
{
    if (!plan || !row.Slider || !row.ValueField)
        return;
    plan->push_back({[slider = row.Slider, field = row.ValueField, offset](const Snapshot& bytes,
                                                                           const std::string& focusId) {
        if (ShouldSkipFieldRefresh(slider, focusId) || ShouldSkipFieldRefresh(field, focusId))
            return;
        float cur = 0.0f;
        if (!ReadPod(bytes, offset, cur))
            return;
        if (slider->GetValue() == cur)
            return;
        slider->SetValueWithoutNotify(cur);
        field->SetValueWithoutNotify(cur);
    }});
}

void RecordDoubleFieldRefresh(RefreshPlan* plan, DoubleField* field, std::size_t offset)
{
    if (!plan || !field)
        return;
    plan->push_back({[field, offset](const Snapshot& bytes, const std::string& focusId) {
        if (ShouldSkipFieldRefresh(field, focusId))
            return;
        double cur = 0.0;
        if (!ReadPod(bytes, offset, cur))
            return;
        if (field->GetValue() == cur)
            return;
        field->SetValueWithoutNotify(cur);
    }});
}

void RecordIntFieldRefresh(RefreshPlan* plan, IntField* field, const ECS::FieldInfo& fieldInfo, std::uint32_t element)
{
    if (!plan || !field)
        return;
    plan->push_back({[field, fieldInfo, element](const Snapshot& bytes, const std::string& focusId) {
        if (ShouldSkipFieldRefresh(field, focusId))
            return;
        std::int64_t value = 0;
        if (!ECS::ReadFieldInteger(fieldInfo, ComponentBytes(bytes), element, value))
            return;
        const int cur = static_cast<int>(value);
        if (field->GetValue() == cur)
            return;
        field->SetValueWithoutNotify(cur);
    }});
}

void RecordUIntTextFieldRefresh(RefreshPlan* plan, TextField* field, const ECS::FieldInfo& fieldInfo,
                                std::uint32_t element)
{
    if (!plan || !field)
        return;
    // Cache the last raw value so an idle tick compares one uint64 instead of
    // formatting a string (TextField reformats past the base equality check).
    auto lastValue = std::make_shared<std::optional<std::uint64_t>>();
    plan->push_back({[field, fieldInfo, element, lastValue](const Snapshot& bytes, const std::string& focusId) {
        if (ShouldSkipFieldRefresh(field, focusId))
            return;
        std::int64_t stored = 0;
        if (!ECS::ReadFieldInteger(fieldInfo, ComponentBytes(bytes), element, stored))
            return;
        const auto value = static_cast<std::uint64_t>(stored);
        if (lastValue->has_value() && **lastValue == value)
            return;
        *lastValue = value;
        field->SetValueWithoutNotify(std::to_string(value));
    }});
}

void RecordRenderLayerMaskFieldRefresh(RefreshPlan* plan, MaskField* field, std::size_t offset)
{
    if (!plan || !field)
        return;
    auto lastValue = std::make_shared<std::optional<Rendering::RenderLayerMask>>();
    plan->push_back({[field, offset, lastValue](const Snapshot& bytes, const std::string& focusId) {
        if (ShouldSkipFieldRefresh(field, focusId) || field->IsPopupOpen())
            return;
        Rendering::RenderLayerMask value;
        if (!ReadPod(bytes, offset, value))
            return;
        if (lastValue->has_value() && **lastValue == value)
            return;
        *lastValue = value;
        field->SetValueWithoutNotify(value.Bits);
    }});
}

void RecordStringFieldRefresh(RefreshPlan* plan, TextField* field, std::size_t offset, std::uint32_t capacity)
{
    if (!plan || !field)
        return;
    plan->push_back({[field, offset, capacity](const Snapshot& bytes, const std::string& focusId) {
        if (ShouldSkipFieldRefresh(field, focusId))
            return;
        if (offset >= bytes.size())
            return;
        const char* text = reinterpret_cast<const char*>(bytes.data() + offset);
        const std::size_t bound = std::min<std::size_t>(
            bytes.size() - offset, capacity != 0 ? capacity : (bytes.size() - offset));
        std::size_t len = 0;
        while (len < bound && text[len] != '\0')
            ++len;
        const std::string_view fresh(text, len);
        if (field->GetValue() == fresh)  // avoid the reformat + inner SetValue churn
            return;
        field->SetValueWithoutNotify(std::string(fresh));
    }});
}

// One float drag row editing the float at `offset` (one undo entry per drag/commit).
// Multi-entity fan-out comes from WireEdit; `defaults` holds the component type's default for
// a double-click reset; without it the row resets to the value it was built with.
void EmitFloatRow(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes,
                  const Snapshot& defaults,
                  const FieldEditContext& fecBase,
                  const std::string& label, std::size_t offset, bool mixed, bool& any,
                  bool hasRange = false, float minValue = 0.0f, float maxValue = 0.0f,
                  bool useSlider = false, const char* tooltip = nullptr,
                  std::optional<float> noneValue = std::nullopt)
{
    float cur = 0.0f;
    ReadPod(bytes, offset, cur);
    float defaultValue = std::numeric_limits<float>::quiet_NaN();
    ReadPod(defaults, offset, defaultValue);

    FieldEditContext fec = fecBase;
    fec.Label = label;
    auto editState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
    std::function<void(float)> onChanging, onChanged;
    WireEdit<float>(editState, fec,
        [offset](Snapshot& componentBytes, float value) {
            if (offset + sizeof(float) > componentBytes.size())
                return;
            // The row clamps the value and keeps its None value (AddFloatRowWithDrag, AddFloatSliderRow).
            std::memcpy(componentBytes.data() + offset, &value, sizeof(float));
        },
        onChanging, onChanged);
    // A ranged float that opts into a slider (useSlider — e.g. the per-octave FFT
    // spectrum arrays) renders as a real horizontal slider so the band-by-band shape
    // is visible. Ranged scalars keep the clamped drag-to-adjust field (the value
    // can't leave the source-matched bounds); unranged floats keep the plain drag
    // field. (The slider has no mixed-value display; multi-edit shows the primary.)
    if (hasRange && useSlider)
    {
        const InspectorDrag::SliderWithFloatValueRow row = InspectorDrag::AddFloatSliderRow(
            parent, fec.Label, cur, minValue, maxValue, std::move(onChanging), std::move(onChanged), tooltip);
        if (row.Slider && row.ValueField)
            InspectorDrag::SetSliderRowCancel(row.Slider, row.ValueField,
                                              InspectorDrag::MakeCancelEdit(editState, fec.Undo));
        InspectorDrag::SetupLabelDragSlider(row.Label, row.Slider, nullptr, nullptr, defaultValue);
        RecordSliderRefresh(plan, row, offset);
    }
    else
    {
        FloatField* field = hasRange
            ? InspectorDrag::AddFloatRowWithDrag(parent, fec.Label, cur, std::move(onChanging),
                                                 std::move(onChanged), defaultValue, tooltip,
                                                 minValue, maxValue)
            : InspectorDrag::AddFloatRowWithDrag(parent, fec.Label, cur, std::move(onChanging),
                                                 std::move(onChanged), defaultValue, tooltip);
        if (field && noneValue)
            field->SetNoneValue(*noneValue, FloatField::kNoneText);
        if (field)
            field->SetOnCancel(InspectorDrag::MakeCancelEdit(editState, fec.Undo));
        if (mixed && field)
            field->SetMixed();
        RecordFloatFieldRefresh(plan, field, offset);
    }
    any = true;
}

// The value a float row offers as None: the field's default, when that default is at a float limit.
std::optional<float> NoneValueOf(const Snapshot& defaults, std::size_t offset)
{
    float value = 0.0f;
    if (!ReadPod(defaults, offset, value) || !FloatField::IsAtLimit(value))
        return std::nullopt;
    return value;
}

const ECS::FieldInfo* FindField(std::span<const ECS::FieldInfo> fields, std::string_view name)
{
    for (const ECS::FieldInfo& candidate : fields)
    {
        if (candidate.Name == name)
            return &candidate;
    }
    return nullptr;
}

bool IsOceanSurfaceType(ECS::ComponentTypeId typeId)
{
    return typeId == ECS::ComponentFieldRegistry::FindByName("OceanSurface");
}

bool EmitPlanarReflectionControlsRow(UIElement* parent,
                                     const Snapshot& bytes,
                                     const std::vector<Snapshot>& extraBytes,
                                     const FieldEditContext& fecBase,
                                     ECS::ComponentTypeId typeId,
                                     std::span<const ECS::FieldInfo> fields,
                                     const ECS::FieldInfo& field,
                                     const char* tooltip = nullptr)
{
    if (!IsOceanSurfaceType(typeId) || field.Name != "PlanarReflections" ||
        field.Type != ECS::FieldTypeId::Bool)
    {
        return false;
    }

    const ECS::FieldInfo* strengthField = FindField(fields, "PlanarReflectionStrength");
    if (!strengthField || strengthField->Type != ECS::FieldTypeId::Float)
        return false;

    const std::size_t toggleOffset = field.Offset;
    const std::size_t strengthOffset = strengthField->Offset;

    std::uint8_t toggleValue = 0;
    ReadPod(bytes, toggleOffset, toggleValue);
    float strengthValue = 1.0f;
    ReadPod(bytes, strengthOffset, strengthValue);
    strengthValue = Math::Clamp01(strengthValue);

    UIElement* row = InspectorUI::AddRow(parent);
    Label* label = InspectorUI::AddLabel(row, std::string(FieldDisplayName(field)), tooltip);
    UIElement* fieldContainer = InspectorUI::AddFieldContainer(row);
    fieldContainer->Style()
        .Set(Style::FlexDir, FlexDirection::Row)
        .Set(Style::AlignItems, AlignItems::Center)
        .Set(Style::Gap, StyleLength::Px(10.0f));

    FieldEditContext toggleFec = fecBase;
    toggleFec.Label = std::string(FieldDisplayName(field));
    auto toggleEditState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
    std::function<void(bool)> onToggleChanging;
    std::function<void(bool)> onToggleChanged;
    WireEdit<bool>(toggleEditState, toggleFec,
        [toggleOffset](Snapshot& b, bool v) {
            if (toggleOffset < b.size())
                b[toggleOffset] = v ? 1 : 0;
        },
        onToggleChanging,
        onToggleChanged);

    Toggle* toggle = InspectorUI::AddToggle(fieldContainer, toggleValue != 0);
    if (tooltip)
        toggle->SetTooltip(tooltip);
    auto labelToggleChanged = onToggleChanged;
    toggle->SetOnValueChanged(std::move(onToggleChanged));
    InspectorDrag::SetupLabelDragToggle(label, toggle,
        [toggle, cb = std::move(labelToggleChanged)]() {
            if (cb)
                cb(toggle->GetValue());
        });
    if (SpanDiffers(bytes, extraBytes, toggleOffset, 1))
        toggle->SetMixed();

    FieldEditContext strengthFec = fecBase;
    strengthFec.Label = std::string(FieldDisplayName(*strengthField));
    auto strengthEditState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
    std::function<void(float)> onStrengthChanging;
    std::function<void(float)> onStrengthChanged;
    WireEdit<float>(strengthEditState, strengthFec,
        [strengthOffset](Snapshot& b, float v) {
            const float stored = Math::Clamp01(v);
            if (strengthOffset + sizeof(float) <= b.size())
                std::memcpy(b.data() + strengthOffset, &stored, sizeof(float));
        },
        onStrengthChanging,
        onStrengthChanged);

    auto sliderOwned = std::make_unique<Slider>();
    Slider* slider = sliderOwned.get();
    slider->AddClass("property-slider");
    slider->SetMin(0.0f);
    slider->SetMax(1.0f);
    slider->SetShowValueBubble(true);
    slider->SetValueWithoutNotify(strengthValue);
    slider->Style()
        .Set(Style::FlexGrow, 1.0f)
        .Set(Style::MinWidth, StyleLength::Px(80.0f));
    if (!strengthField->Tooltip.empty())
        slider->SetTooltip(std::string(strengthField->Tooltip));
    slider->SetOnValueChanging(
        [cb = std::move(onStrengthChanging)](const float& v) {
            if (cb)
                cb(v);
        });
    slider->SetOnValueChanged(
        [cb = std::move(onStrengthChanged)](const float& v) {
            if (cb)
                cb(v);
        });
    fieldContainer->AddChild(std::move(sliderOwned));

    return true;
}

// Emit one float drag row per axis of a Vec2/3/4 or Color composite at baseOffset.
// Each axis's mixed state is computed from its own 4-byte span across the selection.
void EmitFloatAxisRows(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes,
                       const std::vector<Snapshot>& extraBytes,
                       const Snapshot& defaults,
                       const FieldEditContext& fecBase, const std::string& baseLabel, std::size_t baseOffset,
                       std::uint32_t axisCount, bool isColor, bool& any, const char* tooltip = nullptr)
{
    static const char* const kVecAxes[] = {"X", "Y", "Z", "W"};
    static const char* const kColorAxes[] = {"R", "G", "B", "A"};
    const char* const* axes = isColor ? kColorAxes : kVecAxes;

    for (std::uint32_t axis = 0; axis < axisCount; ++axis)
    {
        const std::size_t axisOffset = baseOffset + static_cast<std::size_t>(axis) * sizeof(float);
        const bool mixed = SpanDiffers(bytes, extraBytes, axisOffset, sizeof(float));
        EmitFloatRow(parent, plan, bytes, defaults, fecBase, baseLabel + "." + axes[axis], axisOffset, mixed, any,
                     false, 0.0f, 0.0f, false, tooltip);
    }
}

// Emit one double drag row for the 8 bytes at `offset`: the DoubleField shows, drags and commits the exact
// double. The row is mixed when the selection's values differ there. `defaults` holds the component default
// for a double-click reset; without it the row resets to the value it was built with.
void EmitDoubleRow(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes, const std::vector<Snapshot>& extraBytes,
                   const Snapshot& defaults, const FieldEditContext& fecBase, const std::string& label,
                   std::size_t offset, const char* tooltip)
{
    double cur = 0.0;
    ReadPod(bytes, offset, cur);
    double defaultValue = std::numeric_limits<double>::quiet_NaN();
    ReadPod(defaults, offset, defaultValue);

    FieldEditContext fec = fecBase;
    fec.Label = label;
    auto editState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
    std::function<void(double)> onChanging, onChanged;
    WireEdit<double>(editState, fec,
        [offset](Snapshot& componentBytes, double value) {
            if (offset + sizeof(double) <= componentBytes.size())
                std::memcpy(componentBytes.data() + offset, &value, sizeof(double));
        },
        onChanging, onChanged);
    DoubleField* doubleField = InspectorDrag::AddFloatRowWithDrag<DoubleField>(
        parent, fec.Label, cur, std::move(onChanging), std::move(onChanged), defaultValue, tooltip);
    if (doubleField)
        doubleField->SetOnCancel(InspectorDrag::MakeCancelEdit(editState, fec.Undo));
    if (doubleField && SpanDiffers(bytes, extraBytes, offset, sizeof(double)))
        doubleField->SetMixed();
    RecordDoubleFieldRefresh(plan, doubleField, offset);
}

// Convert a color picker ARGB value and HDR intensity scale into linear RGBA channels.
ColorLinear ColorFromPickerArgb(std::uint32_t argb, float intensity)
{
    ColorLinear color = ColorUtils::UnpackArgb(argb);
    const float scale = std::max(1.0f, intensity);
    color.r *= scale;
    color.g *= scale;
    color.b *= scale;
    return color;
}

// Emit a Color (RGBA float4 at baseOffset) as a swatch + RGB label. Clicking the
// swatch opens the shared color picker; dragging previews live and Apply commits
// one undo entry (multi-entity aware).
void EmitColorSwatchRow(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes,
                        const FieldEditContext& fecBase,
                        const std::string& label, std::size_t baseOffset,
                        const OpenColorPickerWindowFn& openPicker, bool& any,
                        const char* tooltip = nullptr)
{
    static_assert(sizeof(ColorLinear) == 4 * sizeof(float));
    static_assert(std::is_trivially_copyable_v<ColorLinear>);
    ColorLinear color;
    ReadPod(bytes, baseOffset, color);

    const std::uint32_t argb = ColorUtils::PackArgbRounded(color.r, color.g, color.b, 1.0f);
    const InspectorUI::ColorSwatchRow row = InspectorUI::AddColorSwatchRow(
        parent, label, tooltip ? tooltip : "Click the swatch to open the color picker", argb,
        InspectorUI::FormatColorRgb(color.r, color.g, color.b));
    if (!row.Swatch || !row.Value)
        return;
    if (tooltip)
    {
        row.Swatch->SetTooltip(tooltip);
        row.Value->SetTooltip(tooltip);
    }
    UIElement* swatchRaw = row.Swatch;
    Label* rgbLabelRaw = row.Value;

    FieldEditContext fec = fecBase;
    fec.Label = label;
    // The picker's callbacks outlive an inspector rebuild: resolve the row through weak
    // refs instead of holding the freed widgets.
    auto clickHandler = [fec, baseOffset, openPicker, swatchRef = UIElement::MakeWeakRef(swatchRaw),
                         rgbLabelRef = UIElement::MakeWeakRef(rgbLabelRaw), argb, color](UIEvent& ev) {
        if (ev.Button != 0)
            return;
        ev.Stop();
        if (!openPicker)
            return;
        ColorPickerCallbacks cbs;
        auto editState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
        auto writeColor = [baseOffset](Snapshot& b, const ColorLinear& nextColor) {
            if (baseOffset + sizeof(ColorLinear) <= b.size())
                std::memcpy(b.data() + baseOffset, &nextColor, sizeof(ColorLinear));
        };
        auto applyLive = [fec, writeColor](const ColorLinear& nextColor) {
            const auto applyOne = [&](ECS::EntityHandle e) {
                Snapshot componentBytes;
                if (!fec.World || !fec.World->CaptureComponentBytes(e, fec.TypeId, componentBytes))
                    return;
                writeColor(componentBytes, nextColor);
                fec.World->ApplyComponentBytesImmediate(e, fec.TypeId, componentBytes);
            };
            applyOne(fec.Entity);
            for (ECS::EntityHandle e : fec.Extras)
                applyOne(e);
        };
        auto updateUi = [swatchRef, rgbLabelRef](std::uint32_t newArgb, const ColorLinear& nextColor) {
            UIElement* swatch = swatchRef.Get();
            Label* rgbLabel = rgbLabelRef.Get();
            if (!swatch || !rgbLabel)
                return;
            InspectorUI::StyleColorSwatch(swatch, newArgb | 0xFF000000u);
            rgbLabel->SetText(InspectorUI::FormatColorRgb(nextColor.r, nextColor.g, nextColor.b));
        };
        cbs.onValueChanging = [fec, editState, applyLive, updateUi](std::uint32_t newArgb, float intensity) {
            const ColorLinear nextColor = ColorFromPickerArgb(newArgb, intensity);
            if (!fec.Undo)
            {
                applyLive(nextColor);
            }
            else
            {
                if (!editState->has_value() || !editState->value())
                    editState->emplace(fec.Undo->BeginInteractiveEdit(fec.Label, MakeEditTarget(fec)));
                editState->value().Preview([&]() { applyLive(nextColor); });
            }
            updateUi(newArgb, nextColor);
        };
        cbs.onApply = [fec, editState, applyLive, updateUi, writeColor](std::uint32_t newArgb, float intensity) {
            const ColorLinear nextColor = ColorFromPickerArgb(newArgb, intensity);
            if (!fec.Undo)
            {
                applyLive(nextColor);
            }
            else if (editState->has_value())
            {
                editState->value().Preview([&]() { applyLive(nextColor); });
                auto edit = std::move(editState->value());
                editState->reset();
                edit.Commit();
            }
            else
            {
                CommitFieldPatch(fec, [&](Snapshot& b) { writeColor(b, nextColor); });
            }
            updateUi(newArgb, nextColor);
        };
        cbs.onCancel = [fec, editState, applyLive, updateUi, argb, color]() {
            if (editState->has_value())
            {
                auto edit = std::move(editState->value());
                editState->reset();
                edit.Cancel();
            }
            else if (!fec.Undo)
            {
                applyLive(color);
            }
            updateUi(argb, color);
        };
        openPicker(argb, 1.0f, std::move(cbs));
    };
    swatchRaw->RegisterEventHandler(kEventMouseDown, clickHandler);
    rgbLabelRaw->RegisterEventHandler(kEventMouseDown, clickHandler);

    // Live refresh: re-tint the swatch and re-label the RGB text from a fresh
    // capture. The swatch/label are not editable widgets (no focus/drag to skip).
    // The cache compares the DISPLAYED form — the quantized 0xAARRGGBB swatch tint
    // plus the two-place label text — not the raw floats, so a continuously-animated
    // HDR colour whose display is unchanged skips the StyleColorSwatch restyle
    // (which marks the swatch dirty unconditionally). Known HDR divergence: the
    // picker tints the swatch from raw ARGB while this recomputes a clamped tint
    // from the intensity-scaled floats, so a >1.0 intensity colour can show a
    // slightly different swatch here than in the open picker — cosmetic only, the
    // committed bytes are identical.
    if (plan)
    {
        auto lastShown = std::make_shared<std::optional<std::pair<std::uint32_t, std::string>>>();
        plan->push_back({[swatchRaw, rgbLabelRaw, baseOffset, lastShown](const Snapshot& b,
                                                                         const std::string&) {
            ColorLinear nextColor;
            if (!ReadPod(b, baseOffset, nextColor))
                return;
            const std::uint32_t nextArgb = ColorUtils::PackArgbRounded(nextColor.r, nextColor.g, nextColor.b, 1.0f);
            std::string nextText = InspectorUI::FormatColorRgb(nextColor.r, nextColor.g, nextColor.b);
            if (lastShown->has_value() && lastShown->value().first == nextArgb &&
                lastShown->value().second == nextText)
                return;
            InspectorUI::StyleColorSwatch(swatchRaw, nextArgb);
            rgbLabelRaw->SetText(nextText);
            *lastShown = std::make_pair(nextArgb, std::move(nextText));
        }});
    }
    any = true;
}

// Emit a Quaternion composite at baseOffset as three Euler XYZ degree rows
// (Unity/Unreal-style). Display derives Euler from the stored quaternion; each
// commit re-derives Euler from the live quaternion, sets one axis, and writes the
// rebuilt quaternion back — so the stored bytes stay an exact quaternion.
//
// Two known limitations, acceptable while no component carries a quaternion field
// (so this path has no live consumer yet): (1) editing one axis can shift the
// others' displayed degrees until the rows rebuild — the usual Euler-in-inspector
// ambiguity; (2) under multi-selection this sets the same ABSOLUTE angle on every
// entity (WireEdit's broadcast), unlike TransformInspector which applies a relative
// delta. Revisit both when a real quaternion field ships.
void EmitQuatEulerRows(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes,
                       const std::vector<Snapshot>& extraBytes,
                       const Snapshot& defaults,
                       const FieldEditContext& fecBase, const std::string& baseLabel,
                       std::size_t baseOffset, bool& any, const char* tooltip = nullptr)
{
    using Mathematics::Quaternion;
    using Mathematics::Vector3;
    static const char* const kEulerAxes[] = {"X", "Y", "Z"};

    Quaternion rotation;
    ReadPod(bytes, baseOffset, rotation);
    Vector3 euler;
    Components::EulerXYZDegreesFromQuaternion(rotation, euler.x, euler.y, euler.z);

    constexpr float kNoDefault = std::numeric_limits<float>::quiet_NaN();
    Vector3 defaultEuler(kNoDefault, kNoDefault, kNoDefault);
    Quaternion defaultRotation;
    if (ReadPod(defaults, baseOffset, defaultRotation))
        Components::EulerXYZDegreesFromQuaternion(defaultRotation, defaultEuler.x, defaultEuler.y, defaultEuler.z);

    // The Euler axes are derived from the whole quaternion, so all three rows
    // share one mixed state keyed on the 16-byte quaternion span.
    const bool mixed = SpanDiffers(bytes, extraBytes, baseOffset, sizeof(Quaternion));

    FloatField* axisFields[3] = {nullptr, nullptr, nullptr};
    for (std::uint32_t axis = 0; axis < 3; ++axis)
    {
        FieldEditContext fec = fecBase;
        fec.Label = baseLabel + "." + kEulerAxes[axis];
        auto editState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
        std::function<void(float)> onChanging, onChanged;
        WireEdit<float>(editState, fec,
            [baseOffset, axis](Snapshot& componentBytes, float degrees) {
                if (baseOffset + sizeof(Quaternion) > componentBytes.size())
                    return;
                Quaternion current;
                std::memcpy(&current, componentBytes.data() + baseOffset, sizeof(Quaternion));
                Vector3 axes;
                Components::EulerXYZDegreesFromQuaternion(current, axes.x, axes.y, axes.z);
                axes[axis] = degrees;
                const Quaternion next = Components::QuaternionFromEulerXYZDegrees(axes.x, axes.y, axes.z);
                std::memcpy(componentBytes.data() + baseOffset, &next, sizeof(Quaternion));
            },
            onChanging, onChanged);
        FloatField* field = InspectorDrag::AddFloatRowWithDrag(parent, fec.Label, euler[axis],
                                                               std::move(onChanging), std::move(onChanged),
                                                               defaultEuler[axis],
                                                               tooltip);
        if (field)
            field->SetOnCancel(InspectorDrag::MakeCancelEdit(editState, fec.Undo));
        if (mixed && field)
            field->SetMixed();
        axisFields[axis] = field;
        any = true;
    }

    // Editing one Euler axis re-derives the whole quaternion (and can shift the
    // other axes' display), so this is a whole-composite refresh: skip all three
    // rows if the user is on any of them, else re-derive Euler exactly like above.
    if (plan && axisFields[0] && axisFields[1] && axisFields[2])
    {
        FloatField* fieldX = axisFields[0];
        FloatField* fieldY = axisFields[1];
        FloatField* fieldZ = axisFields[2];
        plan->push_back({[fieldX, fieldY, fieldZ, baseOffset](const Snapshot& componentBytes,
                                                              const std::string& focusId) {
            if (ShouldSkipFieldRefresh(fieldX, focusId) || ShouldSkipFieldRefresh(fieldY, focusId) ||
                ShouldSkipFieldRefresh(fieldZ, focusId))
                return;
            if (baseOffset + sizeof(Quaternion) > componentBytes.size())
                return;
            Quaternion current;
            std::memcpy(&current, componentBytes.data() + baseOffset, sizeof(Quaternion));
            Vector3 axes;
            Components::EulerXYZDegreesFromQuaternion(current, axes.x, axes.y, axes.z);
            // The quat -> Euler round-trip is lossy (a committed 90 re-derives as
            // 89.999996), so exact equality would visibly rewrite the row one tick
            // after every commit. Same 1e-4 degree epsilon as TransformInspector's
            // rotation rows.
            constexpr float kEulerRefreshEpsilonDeg = 1.0e-4f;
            if (std::fabs(fieldX->GetValue() - axes.x) > kEulerRefreshEpsilonDeg)
                fieldX->SetValueWithoutNotify(axes.x);
            if (std::fabs(fieldY->GetValue() - axes.y) > kEulerRefreshEpsilonDeg)
                fieldY->SetValueWithoutNotify(axes.y);
            if (std::fabs(fieldZ->GetValue() - axes.z) > kEulerRefreshEpsilonDeg)
                fieldZ->SetValueWithoutNotify(axes.z);
        }});
    }
}

// Sentinel option value for the multi-edit "mixed" state. The Dropdown forces a
// non-empty option list to a real selection (SetOptions clamps index -1 -> 0), so
// "no agreed value" is represented by a prepended sentinel rather than -1. Its value
// string never parses to a table index, so picking a real option always commits.
constexpr const char* kEnumMixedOptionValue = "__mixed__";
constexpr const char* kPresetCustomOptionValue = "__custom__";

struct UIntPreset
{
    std::uint32_t Value = 0;
    const char* Label = "";
};

struct FloatPreset
{
    float Value = 0.0f;
    const char* Label = "";
};

constexpr UIntPreset kOceanCascadeResolutionPresets[] = {
    {0u, "Default"},
    {128u, "128"},
    {256u, "256"},
    {384u, "384"},
    {512u, "512"},
    {1024u, "1024"},
};

constexpr UIntPreset kOceanRasterDepthResolutionPresets[] = {
    {256u, "256"},
    {512u, "512"},
    {1024u, "1024"},
    {2048u, "2048"},
    {4096u, "4096"},
};

constexpr UIntPreset kReflectionProbeResolutionPresets[] = {
    {64u, "64"},
    {128u, "128"},
    {256u, "256"},
    {512u, "512"},
    {1024u, "1024"},
};

constexpr UIntPreset kOceanFoamDebugModePresets[] = {
    {0u, "Normal"},
    {1u, "Combined Foam"},
    {2u, "Wave Foam"},
    {3u, "Shoreline / Contact"},
    {4u, "Freshness / Age"},
    {5u, "Latest Deposit"},
    {6u, "Seabed Depth Ramp"},
    {7u, "Shallow Mask"},
    {8u, "Invalid / Deep Tiles"},
};

constexpr FloatPreset kOceanMinScalePresets[] = {
    {8.0f, "8"},
    {16.0f, "16"},
    {32.0f, "32"},
    {64.0f, "64"},
    {128.0f, "128"},
    {256.0f, "256"},
};

constexpr FloatPreset kOceanMaxScalePresets[] = {
    {64.0f, "64"},
    {128.0f, "128"},
    {256.0f, "256"},
    {512.0f, "512"},
    {1024.0f, "1024"},
    {2048.0f, "2048"},
    {4096.0f, "4096"},
};

constexpr FloatPreset kOceanPlanarReflectionScalePresets[] = {
    {1.0f, "1x"},
    {0.75f, "0.75x"},
    {0.5f, "0.5x"},
    {0.25f, "0.25x"},
    {0.125f, "0.125x"},
};

std::span<const UIntPreset> ComponentUIntPresetsForField(ECS::ComponentTypeId componentTypeId,
                                                         std::string_view fieldName)
{
    const ECS::ComponentTypeId reflectionProbeId =
        ECS::ComponentFieldRegistry::FindByName("ReflectionProbe");
    if (componentTypeId == reflectionProbeId && fieldName == "CaptureResolution")
        return kReflectionProbeResolutionPresets;

    const ECS::ComponentTypeId oceanRendererId =
        ECS::ComponentFieldRegistry::FindByName("OceanRenderer");
    if (componentTypeId == oceanRendererId)
    {
        if (fieldName == "LodDataResolution")
            return kOceanCascadeResolutionPresets;
        if (fieldName == "RasterDepthResolution")
            return kOceanRasterDepthResolutionPresets;
    }

    const ECS::ComponentTypeId oceanSurfaceId =
        ECS::ComponentFieldRegistry::FindByName("OceanSurface");
    if (componentTypeId == oceanSurfaceId && fieldName == "FoamDebugMode")
        return kOceanFoamDebugModePresets;
    return {};
}

std::span<const FloatPreset> OceanScalePresetsForField(ECS::ComponentTypeId componentTypeId,
                                                       std::string_view fieldName)
{
    const ECS::ComponentTypeId oceanRendererId =
        ECS::ComponentFieldRegistry::FindByName("OceanRenderer");
    if (componentTypeId == oceanRendererId)
    {
        if (fieldName == "MinScale")
            return kOceanMinScalePresets;
        if (fieldName == "MaxScale")
            return kOceanMaxScalePresets;
    }

    const ECS::ComponentTypeId oceanSurfaceId =
        ECS::ComponentFieldRegistry::FindByName("OceanSurface");
    if (componentTypeId == oceanSurfaceId && fieldName == "PlanarReflectionScale")
        return kOceanPlanarReflectionScalePresets;
    return {};
}

std::string FormatPresetFloat(float value)
{
    return FormatFixed(value, 3);
}

// Render a scanner-detected enum field as a name Dropdown instead of a raw number.
// The committed value is the EnumNameValue::Value behind the chosen label; the
// option payload carries the table index so the change callback can map back.
// Commits as ONE undo entry via CommitFieldPatch (a discrete selection, like the
// EntityHandle/text paths — not a drag gesture). Returns false (caller falls back
// to the numeric field) when the stored value is outside the table.
bool EmitEnumDropdownRow(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes,
                         const std::vector<Snapshot>& extraBytes,
                         const FieldEditContext& fecBase, const ECS::FieldInfo& field,
                         const char* tooltip = nullptr)
{
    const std::size_t offset = field.Offset;
    std::int64_t current = 0;
    ECS::ReadFieldInteger(field, ComponentBytes(bytes), 0, current);
    const int currentIndex = EnumIndexForValue(field.EnumNames, current);
    const bool mixed = SpanDiffers(bytes, extraBytes, offset, field.Size);

    // An out-of-table value (and not the mixed case) has no label to show — defer to
    // the numeric field so the raw value stays visible and editable.
    if (currentIndex < 0 && !mixed)
        return false;

    std::vector<Dropdown::Option> options;
    options.reserve(field.EnumNames.size() + 1);
    int selectedIndex = 0;
    if (mixed)
    {
        options.push_back({kEnumMixedOptionValue, "\xE2\x80\x94"});  // em dash placeholder
        selectedIndex = 0;
    }
    for (std::size_t i = 0; i < field.EnumNames.size(); ++i)
    {
        options.push_back(
            {std::to_string(i), std::string(EnumDisplayName(field.EnumNames[i]))});
        if (!mixed && static_cast<int>(i) == currentIndex)
            selectedIndex = static_cast<int>(options.size()) - 1;
    }

    FieldEditContext fec = fecBase;
    fec.Label = std::string(FieldDisplayName(field));
    Dropdown* dd = InspectorUI::AddDropdownRow(parent, fec.Label, options, selectedIndex, tooltip);
    if (!dd)
        return false;

    // Capture the enum table by value into a small vector so the callback owns it
    // (FieldInfo::EnumNames is a view over a constexpr table that outlives the
    // inspector, but copying the small {value} list keeps the closure self-contained).
    std::vector<std::int64_t> values;
    values.reserve(field.EnumNames.size());
    for (const ECS::EnumNameValue& e : field.EnumNames)
        values.push_back(e.Value);

    // Wire AFTER SetOptions (done inside AddDropdownRow): SetSelectedIndex fires
    // NotifyValueChanged on the initial selection, and wiring first would commit a
    // spurious no-op edit on every rebuild.
    dd->SetOnValueChanged([fec, field, values](const std::string& optionValue) {
        if (optionValue == kEnumMixedOptionValue)
            return;  // selecting the sentinel itself is a no-op
        int idx = -1;
        try { idx = std::stoi(optionValue); } catch (...) { return; }
        if (idx < 0 || idx >= static_cast<int>(values.size()))
            return;
        const std::int64_t newValue = values[static_cast<std::size_t>(idx)];
        CommitFieldPatch(fec, [field, newValue](Snapshot& b) {
            ECS::WriteFieldInteger(field, WritableComponentBytes(b), 0, newValue);
        });
    });

    // Play-mode live refresh (single selection only — plan is null for
    // multi-select, so the mixed layout with its em-dash sentinel never reaches
    // here). The non-mixed layout has exactly one option per enum name, so the
    // option index equals the table index; map the fresh value back the same way
    // emit did, via EnumIndexForValue over the same table.
    if (plan && !mixed)
    {
        const std::span<const ECS::EnumNameValue> enumNames = field.EnumNames;  // view over constexpr data; outlives the inspector
        plan->push_back({[dd, field, enumNames](const Snapshot& b, const std::string& focusId) {
            // Leave the widget alone while the user is interacting: focused/dragging
            // (ShouldSkipFieldRefresh) or with the popup open (IsMenuOpen) — the same
            // skip philosophy as a focused text field.
            if (ShouldSkipFieldRefresh(dd, focusId) || dd->IsMenuOpen())
                return;
            std::int64_t cur = 0;
            if (!ECS::ReadFieldInteger(field, ComponentBytes(b), 0, cur))
                return;
            const int tableIndex = EnumIndexForValue(enumNames, cur);
            // Fresh value left the enum table: emit would have fallen back to the
            // numeric field, which we cannot switch to post-build, so keep the last
            // valid label rather than blanking the row.
            if (tableIndex < 0)
                return;
            dd->SetSelectedIndexWithoutNotify(tableIndex);
        }});
    }
    return true;
}

bool EmitUIntPresetDropdownRow(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes,
                               const std::vector<Snapshot>& extraBytes,
                               const FieldEditContext& fecBase,
                               const ECS::FieldInfo& field,
                               std::span<const UIntPreset> presets,
                               const char* tooltip = nullptr)
{
    if (presets.empty() || field.Type != ECS::FieldTypeId::UInt32)
        return false;

    const std::size_t offset = field.Offset;
    std::uint32_t current = 0;
    ReadPod(bytes, offset, current);
    const bool mixed = SpanDiffers(bytes, extraBytes, offset, field.Size);

    std::vector<Dropdown::Option> options;
    options.reserve(presets.size() + 2);
    int selectedIndex = 0;

    if (mixed)
    {
        options.push_back({kEnumMixedOptionValue, "\xE2\x80\x94"});
        selectedIndex = 0;
    }

    bool matchedPreset = false;
    for (const UIntPreset& preset : presets)
    {
        if (!mixed && preset.Value == current)
            matchedPreset = true;
    }
    if (!mixed && !matchedPreset)
    {
        options.push_back({kPresetCustomOptionValue,
                           "Custom (" + std::to_string(current) + ")"});
        selectedIndex = 0;
    }

    for (const UIntPreset& preset : presets)
    {
        options.push_back({std::to_string(preset.Value), preset.Label});
        if (!mixed && matchedPreset && preset.Value == current)
            selectedIndex = static_cast<int>(options.size()) - 1;
    }

    FieldEditContext fec = fecBase;
    fec.Label = std::string(FieldDisplayName(field));
    Dropdown* dd = InspectorUI::AddDropdownRow(parent, fec.Label, options, selectedIndex, tooltip);
    if (!dd)
        return false;

    dd->SetOnValueChanged([fec, field](const std::string& optionValue) {
        if (optionValue == kEnumMixedOptionValue || optionValue == kPresetCustomOptionValue)
            return;
        const std::optional<std::uint64_t> parsed = ParseUnsigned(optionValue);
        if (!parsed || *parsed > std::numeric_limits<std::uint32_t>::max())
            return;
        const std::uint32_t newValue = static_cast<std::uint32_t>(*parsed);
        CommitFieldPatch(fec, [field, newValue](Snapshot& b) {
            ECS::WriteFieldInteger(field, WritableComponentBytes(b), 0, newValue);
        });
    });

    // Play-mode live refresh (single selection only). Map the fresh value back to
    // a preset option exactly as emit did. presetOffset accounts for the baked
    // "Custom (x)" slot at index 0, present only when the initial value matched
    // no preset.
    if (plan && !mixed)
    {
        std::vector<std::uint32_t> presetValues;
        presetValues.reserve(presets.size());
        for (const UIntPreset& preset : presets)
            presetValues.push_back(preset.Value);
        const int presetOffset = matchedPreset ? 0 : 1;
        plan->push_back({[dd, offset, presetValues, presetOffset](const Snapshot& b, const std::string& focusId) {
            if (ShouldSkipFieldRefresh(dd, focusId) || dd->IsMenuOpen())
                return;
            std::uint32_t cur = 0;
            if (!ReadPod(b, offset, cur))
                return;
            for (std::size_t i = 0; i < presetValues.size(); ++i)
            {
                if (presetValues[i] == cur)
                {
                    dd->SetSelectedIndexWithoutNotify(presetOffset + static_cast<int>(i));
                    return;
                }
            }
            // Fresh value matches no preset. Its home is the "Custom (x)" slot, whose
            // label is baked at build time; Dropdown has no per-option relabel and
            // rebuilding the option set would re-fire the commit, so leave the row as
            // baked until the next inspector rebuild (same limitation the
            // AssetGuid/EntityHandle pickers carry).
        }});
    }
    return true;
}

bool EmitFloatPresetDropdownRow(UIElement* parent, RefreshPlan* plan, const Snapshot& bytes,
                                const std::vector<Snapshot>& extraBytes,
                                const FieldEditContext& fecBase,
                                const ECS::FieldInfo& field,
                                std::span<const FloatPreset> presets,
                                const char* tooltip = nullptr)
{
    if (presets.empty() || field.Type != ECS::FieldTypeId::Float)
        return false;

    const std::size_t offset = field.Offset;
    float current = 0.0f;
    ReadPod(bytes, offset, current);
    const bool mixed = SpanDiffers(bytes, extraBytes, offset, field.Size);

    std::vector<Dropdown::Option> options;
    options.reserve(presets.size() + 2);
    int selectedIndex = 0;

    if (mixed)
    {
        options.push_back({kEnumMixedOptionValue, "\xE2\x80\x94"});
        selectedIndex = 0;
    }

    bool matchedPreset = false;
    for (const FloatPreset& preset : presets)
    {
        if (!mixed && preset.Value == current)
            matchedPreset = true;
    }
    if (!mixed && !matchedPreset)
    {
        options.push_back({kPresetCustomOptionValue,
                           "Custom (" + FormatPresetFloat(current) + ")"});
        selectedIndex = 0;
    }

    for (const FloatPreset& preset : presets)
    {
        options.push_back({FormatPresetFloat(preset.Value), preset.Label});
        if (!mixed && matchedPreset && preset.Value == current)
            selectedIndex = static_cast<int>(options.size()) - 1;
    }

    FieldEditContext fec = fecBase;
    fec.Label = std::string(FieldDisplayName(field));
    Dropdown* dd = InspectorUI::AddDropdownRow(parent, fec.Label, options, selectedIndex, tooltip);
    if (!dd)
        return false;

    dd->SetOnValueChanged([fec, offset](const std::string& optionValue) {
        if (optionValue == kEnumMixedOptionValue || optionValue == kPresetCustomOptionValue)
            return;
        float newValue = 0.0f;
        try { newValue = std::stof(optionValue); } catch (...) { return; }
        CommitFieldPatch(fec, [offset, newValue](Snapshot& b) {
            if (offset + sizeof(newValue) <= b.size())
                std::memcpy(b.data() + offset, &newValue, sizeof(newValue));
        });
    });

    // Play-mode live refresh (single selection only). Same mapping as the emit
    // path (exact float compare); presetOffset accounts for the baked
    // "Custom (x)" slot at index 0, present only when the initial value matched
    // no preset.
    if (plan && !mixed)
    {
        std::vector<float> presetValues;
        presetValues.reserve(presets.size());
        for (const FloatPreset& preset : presets)
            presetValues.push_back(preset.Value);
        const int presetOffset = matchedPreset ? 0 : 1;
        plan->push_back({[dd, offset, presetValues, presetOffset](const Snapshot& b, const std::string& focusId) {
            if (ShouldSkipFieldRefresh(dd, focusId) || dd->IsMenuOpen())
                return;
            float cur = 0.0f;
            if (!ReadPod(b, offset, cur))
                return;
            for (std::size_t i = 0; i < presetValues.size(); ++i)
            {
                if (presetValues[i] == cur)  // exact match, mirroring the emit path
                {
                    dd->SetSelectedIndexWithoutNotify(presetOffset + static_cast<int>(i));
                    return;
                }
            }
            // No preset matches: the baked "Custom (x)" label can't be refreshed
            // without rebuilding the options (which re-fires the commit), so leave
            // the row until the next inspector rebuild.
        }});
    }
    return true;
}

// Components whose fields are large arrays render one row per element; cap the
// element rows so an accidentally-reflected blob (e.g. a 64-float matrix) does
// not spam the inspector. The starter set stays well under this.
constexpr std::uint32_t kMaxElementRows = 16;

// Asset categories the picker / drop-slot accepts for an AssetGuid field. A typed
// AssetRef<C> field carries its category straight from reflection
// (FieldInfo::AssetCategory, populated generically by GE_REFLECT_FIELD_), so the
// slot filters to exactly that category with no per-component table — every
// component (UIDocument, LensFlareSource, Ocean*, and any future typed ref) is
// handled by the same code path. An open AssetRef<> (category Unknown) accepts the
// common asset set.
std::vector<AssetType> AcceptedAssetTypesForAssetField(const ECS::FieldInfo& field)
{
    const auto category = static_cast<AssetType>(field.AssetCategory);
    if (category != AssetType::Unknown)
        return {category};

    return {AssetType::Texture, AssetType::Model, AssetType::Material,
            AssetType::Audio, AssetType::Animation, AssetType::CubeLut,
            AssetType::Font, AssetType::Scene, AssetType::Shader,
            AssetType::RenderPipeline, AssetType::AnimationLibrary,
            AssetType::AnimationController, AssetType::OceanDepthCache,
            AssetType::OceanWaveSpectrum, AssetType::LensFlareDefinition,
            AssetType::UILayout, AssetType::UIStyle};
}

// Format a single field's value for a non-editable (ReadOnly) display line.
std::string FormatReadOnlyValue(const Snapshot& bytes, const ECS::FieldInfo& field)
{
    using ECS::FieldTypeId;
    const std::size_t off = field.Offset;
    switch (field.Type)
    {
        case FieldTypeId::Bool:   { std::uint8_t v = 0; ReadPod(bytes, off, v); return v ? "true" : "false"; }
        case FieldTypeId::Float:  { float v = 0.0f; ReadPod(bytes, off, v); return std::to_string(v); }
        case FieldTypeId::Double: { double v = 0.0; ReadPod(bytes, off, v); return std::to_string(v); }
        case FieldTypeId::Int8:
        case FieldTypeId::Int16:
        case FieldTypeId::Int32:
        case FieldTypeId::Int64:
        case FieldTypeId::UInt8:
        case FieldTypeId::UInt16:
        {
            std::int64_t value = 0;
            ECS::ReadFieldInteger(field, ComponentBytes(bytes), 0, value);
            return std::to_string(value);
        }
        case FieldTypeId::UInt32: { std::uint32_t v = 0; ReadPod(bytes, off, v); return std::to_string(v); }
        case FieldTypeId::UInt64: { std::uint64_t v = 0; ReadPod(bytes, off, v); return std::to_string(v); }
        case FieldTypeId::String:
        {
            const char* text = reinterpret_cast<const char*>(bytes.data() + off);
            const std::size_t maxLen = (off < bytes.size()) ? (bytes.size() - off) : 0;
            std::size_t len = 0;
            while (len < maxLen && text[len] != '\0') ++len;
            return std::string(text, len);
        }
        case FieldTypeId::Text:
        {
            Memory::ProcessLifetimeText text;
            ReadPod(bytes, off, text);
            return std::string(text.View());
        }
        case FieldTypeId::EntityHandle:
        {
            ECS::EntityHandle entity;
            ReadPod(bytes, off, entity);
            return entity.IsValid() ? Editor::EntityIdLabel(entity) : std::string("(none)");
        }
        default: return "(" + std::to_string(field.Size) + " bytes)";
    }
}

} // namespace

namespace
{

// The rows of one reflected field, which carry its override marks.
struct FieldRows
{
    std::string Field;
    std::vector<UIElement*> Rows;
};

// Adds the rows `parent` holds from child `begin` on to `rows`.
void CollectRows(UIElement* parent, std::size_t begin, std::vector<UIElement*>& rows)
{
    const auto& children = parent->GetChildren();
    for (std::size_t index = begin; index < children.size(); ++index)
        rows.push_back(children[index].get());
}

// The header's declared badge (InspectorPanel::MountHeaderTrailingSlot) shows `text`; an empty `text` hides it.
void SetEntityHeaderBadge(UIElement& header, const std::string& text, const std::string& tooltip)
{
    auto* badge = dynamic_cast<Label*>(header.FindById("inspector-header-badge"_sid));
    if (!badge)
        return;
    badge->SetText(text);
    badge->SetTooltip(tooltip);
    if (text.empty())
        badge->AddClass("hidden");
    else
        badge->RemoveClass("hidden");
}

} // namespace

void UpdateEntityNameOverrideMark(UIElement& header, UIElement& nameField, ECS::World& world, ECS::EntityHandle entity)
{
    const ECS::ComponentTypeId nameType = ECS::GetComponentTypeId<Components::Name>();
    const ComponentOverrides answer = InspectorRegistry::Get().QueryComponentOverrides(world, entity, nameType);
    SetEntityHeaderBadge(header, answer.Badge, answer.BadgeTooltip);
    if (answer.Overridden)
    {
        header.AddClass("inspector-header-container-overridden");
        nameField.AddClass("inspector-header-overridden");
        return;
    }
    header.RemoveClass("inspector-header-container-overridden");
    nameField.RemoveClass("inspector-header-overridden");
}

// The rows of `typeId`'s reflected fields, or of only the fields `onlyFields` names (declaration
// order either way).
static bool RenderFieldRows(const InspectorContext& ctx, ECS::ComponentTypeId typeId,
                            std::span<const std::string_view> onlyFields)
{
    if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
        return false;

    // Without a field to show, the caller shows the kept lines of the component in one place.
    const std::span<const ECS::FieldInfo> fields = ECS::ComponentFieldRegistry::Get(typeId);
    if (std::ranges::all_of(fields, [](const ECS::FieldInfo& field)
                            { return ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Hidden); }))
        return false;

    Snapshot bytes;
    if (!ctx.World->CaptureComponentBytes(ctx.Entity, typeId, bytes))
        return false;

    using namespace InspectorDrag;
    using ECS::FieldTypeId;

    UIElement* parent = ctx.Parent;
    FieldEditContext fecBase;
    fecBase.World = ctx.World;
    fecBase.Entity = ctx.Entity;
    fecBase.TypeId = typeId;
    fecBase.Notify = ctx.ChangeNotifications;
    fecBase.Undo = ctx.Undo;

    // Multi-selection: broadcast edits to the other selected entities that also
    // have this component (a successful byte capture doubles as the membership
    // test). The captured blobs are kept to drive per-field "mixed" display where
    // the selection disagrees.
    std::vector<Snapshot> extraBytes;
    for (ECS::EntityHandle e : InspectorDrag::GetAdditionalEntities(ctx))
    {
        Snapshot probe;
        if (ctx.World->CaptureComponentBytes(e, typeId, probe))
        {
            fecBase.Extras.push_back(e);
            extraBytes.push_back(std::move(probe));
        }
    }

    // Play-mode live refresh: build one Apply thunk per in-place-refreshable widget
    // and register a single sim-refresh callback after the emit loop. Only single
    // selection participates — multi-select "mixed" display is out of scope and would
    // be clobbered by the primary entity's live value, so `planPtr` stays null then and
    // every RecordX becomes a no-op.
    RefreshPlan refreshPlan;
    RefreshPlan* const planPtr =
        (ctx.SimulationRefreshCallbacks && fecBase.Extras.empty()) ? &refreshPlan : nullptr;

    bool any = false;

    // A component that keeps its own Enabled field (ECS::ComponentFlags::KeepsOwnEnabledField)
    // shows it as the section header's dot, so that field is not also drawn as a row.
    const ECS::ComponentRegistry::ComponentInfo* componentInfo = ECS::ComponentRegistry::GetComponentInfo(typeId);
    const bool keepsEnabledField =
        componentInfo && ECS::HasAnyFlag(componentInfo->Flags, ECS::ComponentFlags::KeepsOwnEnabledField);
    Snapshot defaults;
    ECS::ComponentFactory::GetDefaultBytes(typeId, defaults);

    // The marks follow the primary entity only: a multi-selection shows no source.
    const bool marksOverrides = fecBase.Extras.empty();
    std::vector<FieldRows> fieldRows;
    // The first row of the last field; the rows up to the next field's are its rows.
    std::optional<std::size_t> fieldRowsBegin;

    // A kept scene line of a field that the component does not have yet has no row of its own.
    if (onlyFields.empty())
        Editor::AddAwaitedFieldNotices(parent, *ctx.World, ctx.Entity, typeId, ctx.EditorCtx,
                                       ctx.RequestInspectorRefresh);

    for (const ECS::FieldInfo& field : fields)
    {
        if (fieldRowsBegin)
            CollectRows(parent, *std::exchange(fieldRowsBegin, std::nullopt), fieldRows.back().Rows);
        if (!onlyFields.empty() && std::find(onlyFields.begin(), onlyFields.end(), field.Name) == onlyFields.end())
            continue;
        const std::string tooltip(field.Tooltip);
        const char* tooltipPtr = tooltip.empty() ? nullptr : tooltip.c_str();

        // A field whose authored value this build could not read renders the fallback it landed on,
        // which is indistinguishable from a chosen value while a save writes the authored text
        // instead. Say so above the row, and offer the one action that resolves that disagreement
        // toward the live value.
        Editor::AddPreservedFieldNotice(parent, *ctx.World, ctx.Entity, typeId, field.Name, ctx.EditorCtx,
                                        ctx.RequestInspectorRefresh);
        if (marksOverrides)
        {
            fieldRows.push_back({std::string(field.Name), {}});
            fieldRowsBegin = parent->GetChildren().size();
        }

        // Per-field policy: Hidden fields are omitted; ReadOnly fields render as a
        // non-editable value line (and set_component skips them — see DebugHandlers).
        if (ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Hidden))
            continue;
        if (keepsEnabledField && field.Offset == componentInfo->EnabledFieldOffset)
            continue;
        if (ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::ReadOnly))
        {
            InspectorUI::AddLine(parent, std::string(FieldDisplayName(field)) + ": " + FormatReadOnlyValue(bytes, field));
            any = true;
            continue;
        }

        if (IsOceanSurfaceType(typeId) && field.Name == "PlanarReflectionStrength")
            continue;

        const std::uint32_t elemSize = ECS::FieldElementSize(field.Type);
        const std::uint32_t count = (elemSize != 0) ? (field.Size / elemSize) : 1;

        // Not live-refreshed in v1: this OceanSurface toggle+slider composite is
        // editor-time tuning (no gameplay writes it) and its slider has no plan
        // hook. Stays stale until rebuild (today's behavior).
        if (EmitPlanarReflectionControlsRow(parent, bytes, extraBytes, fecBase, typeId,
                                            fields, field, tooltipPtr))
        {
            any = true;
            continue;
        }

        switch (field.Type)
        {
            case FieldTypeId::Bool:
            {
                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t offset = field.Offset + static_cast<std::size_t>(element);
                    std::uint8_t cur = 0;
                    ReadPod(bytes, offset, cur);

                    FieldEditContext fec = fecBase;
                    fec.Label = ElementLabel(FieldDisplayName(field), element, count);
                    auto editState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
                    std::function<void(bool)> onChanging, onChanged;
                    WireEdit<bool>(editState, fec,
                        [offset](Snapshot& b, bool v) { if (offset < b.size()) b[offset] = v ? 1 : 0; },
                        onChanging, onChanged);
                    Toggle* tg = AddToggleRow(parent, fec.Label, cur != 0, std::move(onChanged),
                                             tooltipPtr);
                    if (tg && SpanDiffers(bytes, extraBytes, offset, 1))
                        tg->SetMixed();
                    RecordToggleRefresh(planPtr, tg, offset);
                    any = true;
                }
                break;
            }
            case FieldTypeId::Float:
            {
                const std::span<const FloatPreset> floatPresets =
                    (count == 1) ? OceanScalePresetsForField(typeId, field.Name)
                                 : std::span<const FloatPreset>{};
                // Preset dropdowns live-refresh via SetSelectedIndexWithoutNotify: a
                // concrete preset value re-selects its option; a value that maps to the
                // baked "Custom (x)" slot leaves the row until the next rebuild (its label
                // is fixed at build time). See EmitFloatPresetDropdownRow.
                if (!floatPresets.empty() &&
                    EmitFloatPresetDropdownRow(parent, planPtr, bytes, extraBytes, fecBase, field,
                                               floatPresets, tooltipPtr))
                {
                    any = true;
                    break;
                }

                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t offset = field.Offset + static_cast<std::size_t>(element) * sizeof(float);
                    // Only multi-element float arrays (e.g. the per-octave FFT
                    // spectrum) render as sliders; scalar ranged fields stay as
                    // clamped drag fields.
                    EmitFloatRow(parent, planPtr, bytes, defaults, fecBase,
                                 ElementLabel(FieldDisplayName(field), element, count), offset,
                                 SpanDiffers(bytes, extraBytes, offset, sizeof(float)), any,
                                 field.HasRange, field.MinValue, field.MaxValue,
                                 /*useSlider*/ count > 1, tooltipPtr, NoneValueOf(defaults, offset));
                }
                break;
            }
            case FieldTypeId::Double:
            {
                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t offset = field.Offset + static_cast<std::size_t>(element) * sizeof(double);
                    EmitDoubleRow(parent, planPtr, bytes, extraBytes, defaults, fecBase,
                                  ElementLabel(FieldDisplayName(field), element, count), offset, tooltipPtr);
                    any = true;
                }
                break;
            }
            case FieldTypeId::WorldPosition:
            {
                // One double row per axis, as a Vec3 field draws one float row per axis.
                static const char* const kAxes[] = {"X", "Y", "Z"};
                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::string label = ElementLabel(FieldDisplayName(field), element, count);
                    const std::size_t base = field.Offset + static_cast<std::size_t>(element) * elemSize;
                    for (std::size_t axis = 0; axis < std::size(kAxes); ++axis)
                        EmitDoubleRow(parent, planPtr, bytes, extraBytes, defaults, fecBase, label + "." + kAxes[axis],
                                      base + axis * sizeof(double), tooltipPtr);
                    any = true;
                }
                break;
            }
            case FieldTypeId::Int8:
            case FieldTypeId::UInt8:
            case FieldTypeId::Int16:
            case FieldTypeId::UInt16:
            case FieldTypeId::Int32:
            case FieldTypeId::UInt32:
            case FieldTypeId::Int64:
            case FieldTypeId::UInt64:
            {
                const std::span<const UIntPreset> uintPresets =
                    (count == 1) ? ComponentUIntPresetsForField(typeId, field.Name)
                                 : std::span<const UIntPreset>{};
                if (!uintPresets.empty() &&
                    EmitUIntPresetDropdownRow(parent, planPtr, bytes, extraBytes, fecBase, field,
                                              uintPresets, tooltipPtr))
                {
                    any = true;
                    break;
                }

                // Scanner-detected enum (single, non-array field): render a NAME dropdown
                // instead of a raw number. Falls through to the numeric widget below when
                // the stored value is outside the enum table (so it stays visible/editable).
                // Live-refreshed via SetSelectedIndexWithoutNotify: a fresh value that maps
                // to a table entry re-selects it; an out-of-table value keeps the last label
                // (emit's numeric fallback isn't reachable post-build). See EmitEnumDropdownRow.
                if (!field.EnumNames.empty() && count == 1 &&
                    EmitEnumDropdownRow(parent, planPtr, bytes, extraBytes, fecBase, field, tooltipPtr))
                {
                    any = true;
                    break;
                }

                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t offset = field.Offset + static_cast<std::size_t>(element) * elemSize;

                    // Unsigned 32/64-bit values can exceed signed-int range (e.g. a
                    // 0xFFFFFFFF mask), which a signed IntField would show as -1.
                    // Edit them via a text field (decimal display; accepts decimal
                    // or 0x-hex input).
                    if (field.Type == FieldTypeId::UInt32 || field.Type == FieldTypeId::UInt64)
                    {
                        std::int64_t stored = 0;
                        ECS::ReadFieldInteger(field, ComponentBytes(bytes), element, stored);
                        const auto uv = static_cast<std::uint64_t>(stored);

                        FieldEditContext fec = fecBase;
                        fec.Label = ElementLabel(FieldDisplayName(field), element, count);
                        TextField* tf = AddTextFieldRow(parent, fec.Label, std::to_string(uv),
                                                        tooltipPtr);
                        WireTextCommit(tf, fec, [field, element](Snapshot& b, const std::string& s) {
                            std::uint64_t parsed = 0;
                            try { parsed = std::stoull(s, nullptr, 0); } catch (...) { return; }
                            ECS::WriteFieldInteger(field, WritableComponentBytes(b), element,
                                                   static_cast<std::int64_t>(parsed));
                        });
                        if (tf && SpanDiffers(bytes, extraBytes, offset, elemSize))
                            tf->SetMixed();
                        RecordUIntTextFieldRefresh(planPtr, tf, field, element);
                        any = true;
                        continue;
                    }

                    std::int64_t stored = 0;
                    ECS::ReadFieldInteger(field, ComponentBytes(bytes), element, stored);
                    const int cur = static_cast<int>(stored);
                    std::int64_t defaultStored = 0;
                    const int defaultValue = ECS::ReadFieldInteger(field, ComponentBytes(defaults), element, defaultStored)
                                                 ? static_cast<int>(defaultStored)
                                                 : std::numeric_limits<int>::min();

                    FieldEditContext fec = fecBase;
                    fec.Label = ElementLabel(FieldDisplayName(field), element, count);
                    auto editState = std::make_shared<std::optional<Editor::UndoRedoService::InteractiveEdit>>();
                    std::function<void(int)> onChanging, onChanged;
                    WireEdit<int>(editState, fec,
                        [field, element](Snapshot& componentBytes, int value) {
                            ECS::WriteFieldInteger(field, WritableComponentBytes(componentBytes), element, value);
                        },
                        onChanging, onChanged);
                    IntField* intField = AddIntRowWithDrag(parent, fec.Label, cur,
                                                           std::move(onChanging), std::move(onChanged),
                                                           defaultValue, tooltipPtr);
                    if (intField)
                        intField->SetOnCancel(InspectorDrag::MakeCancelEdit(editState, fec.Undo));
                    if (intField && SpanDiffers(bytes, extraBytes, offset, elemSize))
                        intField->SetMixed();
                    RecordIntFieldRefresh(planPtr, intField, field, element);
                    any = true;
                }
                break;
            }
            case FieldTypeId::RenderLayerMask:
            {
                // The project's layer names in a MaskField. A click changes one layer (or all of them)
                // on each selected entity and keeps the entity's other layers.
                Rendering::RenderLayerMask mask;
                if (count != 1 || !ReadPod(bytes, field.Offset, mask))
                    break;
                FieldEditContext fec = fecBase;
                fec.Label = std::string(FieldDisplayName(field));
                const std::size_t offset = field.Offset;
                MaskField* layers = InspectorUI::AddRenderLayersRow(
                    parent, fec.Label, mask, MixedRenderLayerBits(mask, extraBytes, offset), tooltipPtr,
                    Editor::kLayerRowNothingTooltip);
                layers->SetOnBitsChanged([fec, offset](uint32 bitsChanged, bool on) {
                    CommitFieldPatch(fec, [&](Snapshot& b) {
                        Rendering::RenderLayerMask current;
                        if (!ReadPod(b, offset, current))
                            return;
                        current.Bits = on ? (current.Bits | bitsChanged) : (current.Bits & ~bitsChanged);
                        std::memcpy(b.data() + offset, &current, sizeof(current));
                    });
                });
                RecordRenderLayerMaskFieldRefresh(planPtr, layers, offset);
                any = true;
                break;
            }
            case FieldTypeId::String:
            {
                const char* text = reinterpret_cast<const char*>(bytes.data() + field.Offset);
                const std::size_t maxLen = (field.Offset < bytes.size()) ? (bytes.size() - field.Offset) : 0;
                std::size_t len = 0;
                while (len < maxLen && text[len] != '\0')
                    ++len;

                FieldEditContext fec = fecBase;
                fec.Label = std::string(FieldDisplayName(field));
                const std::size_t offset = field.Offset;
                const std::uint32_t cap = field.Size;  // char[cap] capacity, incl. null terminator
                TextField* tf = AddTextFieldRow(parent, fec.Label, std::string(text, len),
                                                tooltipPtr);
                WireTextCommit(tf, fec, [offset, cap](Snapshot& b, const std::string& s) {
                    if (cap == 0 || offset + cap > b.size())
                        return;
                    const std::size_t n = std::min<std::size_t>(s.size(), static_cast<std::size_t>(cap) - 1);
                    std::memcpy(b.data() + offset, s.data(), n);
                    for (std::size_t k = n; k < cap; ++k)  // null-terminate + zero the tail
                        b[offset + k] = 0;
                });
                if (tf && SpanDiffers(bytes, extraBytes, field.Offset, field.Size))
                    tf->SetMixed();
                RecordStringFieldRefresh(planPtr, tf, offset, cap);
                any = true;
                break;
            }
            case FieldTypeId::Vec2:
            case FieldTypeId::Vec3:
            case FieldTypeId::Vec4:
            {
                const std::uint32_t axisCount = (field.Type == FieldTypeId::Vec2) ? 2u
                                              : (field.Type == FieldTypeId::Vec3) ? 3u : 4u;
                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t base = field.Offset + static_cast<std::size_t>(element) * elemSize;
                    EmitFloatAxisRows(parent, planPtr, bytes, extraBytes, defaults, fecBase,
                                      ElementLabel(FieldDisplayName(field), element, count),
                                      base, axisCount, /*isColor*/ false, any, tooltipPtr);
                }
                break;
            }
            case FieldTypeId::Color:
            {
                // Color (RGBA float4) renders as a swatch + picker, like Light's Color.
                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t base = field.Offset + static_cast<std::size_t>(element) * elemSize;
                    EmitColorSwatchRow(parent, planPtr, bytes, fecBase, ElementLabel(FieldDisplayName(field), element, count), base,
                                       ctx.OpenColorPickerWindow, any, tooltipPtr);
                }
                break;
            }
            case FieldTypeId::Quat:
            {
                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t base = field.Offset + static_cast<std::size_t>(element) * elemSize;
                    EmitQuatEulerRows(parent, planPtr, bytes, extraBytes, defaults, fecBase,
                                      ElementLabel(FieldDisplayName(field), element, count),
                                      base, any, tooltipPtr);
                }
                break;
            }
            case FieldTypeId::EntityHandle:
            {
                // Not live-refreshed in v1: the picker resolves its label asynchronously,
                // so in-place refresh would need to re-run that resolve. Stays stale until
                // rebuild (today's behavior).
                ECS::EntityHandle entity;
                ReadPod(bytes, field.Offset, entity);

                FieldEditContext fec = fecBase;
                fec.Label = std::string(FieldDisplayName(field));
                const std::size_t offset = field.Offset;
                EntityField* entityField = InspectorUI::AddEntityFieldRow(
                    parent, fec.Label, entity, ctx.World,
                    [fec, offset](ECS::EntityHandle picked) {
                        CommitFieldPatch(fec, [offset, picked](Snapshot& b) {
                            if (offset + sizeof(picked) <= b.size())
                                std::memcpy(b.data() + offset, &picked, sizeof(picked));
                        });
                    },
                    {}, tooltipPtr);
                entityField->SetOnReveal(ctx.SelectEntity);
                any = true;
                break;
            }
            case FieldTypeId::AssetGuid:
            {
                // Not live-refreshed in v1: the asset slot resolves its label/thumbnail
                // asynchronously, so in-place refresh would need to re-run that resolve.
                // Stays stale until rebuild (today's behavior).
                // 16-byte asset GUID stored inline (AssetRef<T> fields), one picker row per
                // element of an array of them. Render a real asset picker (drag-drop + browse +
                // thumbnail) instead of the raw-bytes fallback, filtered to the field's asset
                // category (AcceptedAssetTypesForAssetField).
                for (std::uint32_t element = 0; element < count && element < kMaxElementRows; ++element)
                {
                    const std::size_t offset = field.Offset + static_cast<std::size_t>(element) * GUID::kSize;
                    GUID current;
                    if (offset + GUID::kSize <= bytes.size())
                    {
                        GUID::Data data{};
                        std::memcpy(data.data(), bytes.data() + offset, GUID::kSize);
                        current = GUID(data);
                    }

                    FieldEditContext fec = fecBase;
                    fec.Label = ElementLabel(FieldDisplayName(field), element, count);
                    AssetField* assetField = InspectorUI::AddAssetFieldRow(parent, fec.Label, current,
                        AcceptedAssetTypesForAssetField(field),
                        &EngineCore::GetInstance().GetAssetManager().GetRegistry(),
                        [fec, offset](const GUID& picked) {
                            const GUID::Data data = picked.GetData();
                            CommitFieldPatch(fec, [offset, data](Snapshot& b) {
                                if (offset + GUID::kSize <= b.size())
                                    std::memcpy(b.data() + offset, data.data(), GUID::kSize);
                            });
                        },
                        ctx.Thumbnails, tooltipPtr);
                    assetField->SetOnReveal(ctx.PingAssetPreserveInspector);
                    any = true;
                }
                break;
            }
            default:
            {
                InspectorUI::AddLine(parent, std::string(FieldDisplayName(field)) + " (" + std::to_string(field.Size) + " bytes)");
                any = true;
                break;
            }
        }
    }

    if (fieldRowsBegin)
        CollectRows(parent, *fieldRowsBegin, fieldRows.back().Rows);
    for (const FieldRows& field : fieldRows)
        for (UIElement* row : field.Rows)
            BindFieldRow(ctx, typeId, row, field.Field);

    // One sim-refresh callback for the whole section: re-capture the component bytes
    // once, fetch the focused-element id once, then replay every field's Apply thunk.
    // Cleared with the section's callback list on the next rebuild of this section
    // (full ShowEntity or single-section), so the raw widget pointers baked into the
    // plan can never outlive their UI. Registered on the ~10 Hz sim lane, not the
    // per-frame lane.
    if (planPtr && !refreshPlan.empty())
    {
        ECS::World* const world = ctx.World;
        const ECS::EntityHandle entity = ctx.Entity;
        UIElement* const focusRoot = parent;
        ctx.SimulationRefreshCallbacks->push_back(
            [world, entity, typeId, focusRoot, plan = std::move(refreshPlan),
             lastSeenVersion = std::uint64_t{0}]() mutable {
                if (!world || !entity.IsValid() || !world->IsValid(entity))
                    return;

                // Change gate (live-values design Part B): skip the capture + replay
                // when nothing wrote this entity's chunk column since the last tick,
                // reducing an idle tick to one uint64 compare. Chunk-granular: a
                // co-located entity's write over-reports — absorbed by each thunk's
                // equality early-out; it can never miss. A vanished component reads
                // v == 0; caching that 0 is safe (the vanished state early-outs while
                // the capture below would fail anyway) and cannot mask a re-add:
                // stamps are monotonic global versions, so re-adding stamps the
                // destination chunk with a version never seen before — the next tick
                // observes v != lastSeenVersion and repaints.
                const std::uint64_t v = world->GetEntityColumnVersion(entity, typeId);
                if (v == lastSeenVersion)
                    return;
                lastSeenVersion = v;

                Snapshot bytes;
                if (!world->CaptureComponentBytes(entity, typeId, bytes))
                    return;  // component removed since build; the signature poll rebuilds

                UIManager* const ui = focusRoot ? focusRoot->GetOwnerManager() : nullptr;
                static const std::string kEmptyFocusId;
                const std::string& focusId = ui ? ui->GetFocusedElementId() : kEmptyFocusId;

                for (const FieldRefreshEntry& entry : plan)
                    entry.Apply(bytes, focusId);
            });
    }

    return any;
}

bool RenderDefaultComponentInspector(const InspectorContext& ctx, ECS::ComponentTypeId typeId)
{
    return RenderFieldRows(ctx, typeId, {});
}

bool RenderReflectedFieldRows(const InspectorContext& ctx, ECS::ComponentTypeId typeId,
                              std::span<const std::string_view> fieldNames)
{
    return !fieldNames.empty() && RenderFieldRows(ctx, typeId, fieldNames);
}

} // namespace GameEngine
