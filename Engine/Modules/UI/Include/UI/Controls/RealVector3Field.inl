#pragma once

// The definitions of RealVector3Field (RealVector3Field.h).

#include "Platform/SystemMetrics.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>

namespace GameEngine {

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
RealVector3Field<TVector, TComponentField, kX, kY, kZ>::RealVector3Field()
{
    this->AddClass("vector3-field");
    AddAxis("X", "vector3-label-x", "vector3-component-x", kX, m_LabelX, m_X);
    AddAxis("Y", "vector3-label-y", "vector3-component-y", kY, m_LabelY, m_Y);
    AddAxis("Z", "vector3-label-z", "vector3-component-z", kZ, m_LabelZ, m_Z);
    SetValue(ValueType{});
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::AddAxis(const char* axisName, const char* labelClass,
                                                                    const char* componentClass, AxisMember axis,
                                                                    Label*& outLabel, TComponentField*& outField)
{
    auto label = std::make_unique<Label>();
    outLabel = label.get();
    outLabel->AddClass("vector3-label");
    outLabel->AddClass(labelClass);
    outLabel->SetText(axisName);
    this->AddChild(std::move(label));

    auto field = std::make_unique<TComponentField>();
    outField = field.get();
    outField->AddClass(componentClass);
    outField->SetOnValueChanging([this](const ComponentType&) { OnComponentChanged(false); });
    outField->SetOnValueChanged([this](const ComponentType&) { OnComponentChanged(true); });
    this->AddChild(std::move(field));
    SetupLabelDrag(outLabel, outField, axis);
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::SetValue(const ValueType& v)
{
    m_SuppressCallbacks = true;
    Field<TVector>::SetValue(v);

    if (m_X) m_X->SetValue(v.*kX);
    if (m_Y) m_Y->SetValue(v.*kY);
    if (m_Z) m_Z->SetValue(v.*kZ);

    m_SuppressCallbacks = false;
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::OnComponentChanged(bool isFinal)
{
    if (m_SuppressCallbacks)
    {
        return;
    }

    const ValueType newValue = ReadComponentValues();
    if (newValue.*kX != this->m_Value.*kX || newValue.*kY != this->m_Value.*kY || newValue.*kZ != this->m_Value.*kZ)
    {
        this->m_Value = newValue;
        this->MarkDirty(UIElement::LayoutDirty | UIElement::VisualDirty);
        if (isFinal)
        {
            this->NotifyValueChanged();
        }
        else
        {
            this->NotifyValueChanging();
        }
    }
    else if (isFinal)
    {
        // For final changes, still notify so listeners can react to commit.
        this->NotifyValueChanged();
    }
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
TVector RealVector3Field<TVector, TComponentField, kX, kY, kZ>::ReadComponentValues() const
{
    ValueType value = this->m_Value;
    if (m_X)
        value.*kX = m_X->GetValue();
    if (m_Y)
        value.*kY = m_Y->GetValue();
    if (m_Z)
        value.*kZ = m_Z->GetValue();
    return value;
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::ConfigureComponentIds(const std::string& baseId)
{
    if (baseId.empty())
        return;
    // Keep the field itself addressable too (useful for hit-targeting).
    this->SetId(baseId);
    if (m_X) m_X->SetId(baseId + ".X");
    if (m_Y) m_Y->SetId(baseId + ".Y");
    if (m_Z) m_Z->SetId(baseId + ".Z");
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::SetComponentValueRange(ComponentType min,
                                                                                    ComponentType max)
{
    if (m_X) m_X->SetValueRange(min, max);
    if (m_Y) m_Y->SetValueRange(min, max);
    if (m_Z) m_Z->SetValueRange(min, max);
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::ClearComponentValueRange()
{
    if (m_X) m_X->ClearValueRange();
    if (m_Y) m_Y->ClearValueRange();
    if (m_Z) m_Z->ClearValueRange();
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::SetLabelDragEnabled(bool enabled)
{
    m_LabelDragEnabled = enabled;
    auto apply = [enabled](Label* label)
    {
        if (!label)
            return;
        if (enabled)
            label->AddClass("draggable-label");
        else
            label->RemoveClass("draggable-label");
    };
    apply(m_LabelX);
    apply(m_LabelY);
    apply(m_LabelZ);
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::EnableComponentDragToChange()
{
    if (m_X)
        m_X->EnableDragToChange();
    if (m_Y)
        m_Y->EnableDragToChange();
    if (m_Z)
        m_Z->EnableDragToChange();
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
std::optional<float> RealVector3Field<TVector, TComponentField, kX, kY, kZ>::WidthToShowEveryShortForm()
{
    // The three boxes share the field equally, so the widest box need sets each box's width. The rest is the style's:
    // the field's padding and border, the gaps, each part's margins and each letter's width.
    const LayoutInputs& layout = this->GetResolvedStyle().Layout;
    float need = layout.Padding.Left + layout.Padding.Right + layout.BorderWidth.Left + layout.BorderWidth.Right;
    const auto& children = this->GetChildren();
    if (!children.empty())
        need += layout.ColumnGap * static_cast<float>(children.size() - 1);
    for (const auto& child : children)
    {
        const LayoutInputs& part = child->GetResolvedStyle().Layout;
        need += part.Margin.Left + part.Margin.Right;
        if (child.get() != m_X && child.get() != m_Y && child.get() != m_Z)
            need += LetterWidth(*child);
    }
    TComponentField* const boxes[] = {m_X, m_Y, m_Z};
    float widestBox = 0.0f;
    for (TComponentField* box : boxes)
    {
        const std::optional<float> boxNeed = box ? box->WidthToShowAnyShortForm() : std::nullopt;
        if (!boxNeed)
            return std::nullopt;
        widestBox = std::max(widestBox, *boxNeed);
    }
    return need + widestBox * static_cast<float>(std::size(boxes));
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
float RealVector3Field<TVector, TComponentField, kX, kY, kZ>::LetterWidth(const UIElement& letter)
{
    // A letter has a fixed width in the sheet; one sized by its text keeps that width at every layout.
    const LayoutInputs& layout = letter.GetResolvedStyle().Layout;
    if (layout.Width.IsPx())
        return std::max(layout.Width.Value, layout.MinWidth.IsPx() ? layout.MinWidth.Value : 0.0f);
    return letter.GetLayoutWidth();
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::SetOnCancel(std::function<void()> onCancel)
{
    // An axis field that is back at its start value gives that value to this field before the host restores.
    std::function<void()> onAxisCancel;
    if (onCancel)
    {
        onAxisCancel = [this, onCancel = std::move(onCancel)]()
        {
            this->m_Value = ReadComponentValues();
            onCancel();
        };
    }
    m_X->SetOnCancel(onAxisCancel);
    m_Y->SetOnCancel(onAxisCancel);
    m_Z->SetOnCancel(onAxisCancel);
}

template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::SetupLabelDrag(Label* label, TComponentField* field,
                                                                           AxisMember axis)
{
    if (!label || !field)
        return;

    // Set cursor to indicate draggable
    label->AddClass("draggable-label");

    label->RegisterEventHandler(kEventMouseDown,
                                [this, label, field, axis](UIEvent& e) { OnLabelMouseDown(e, label, field, axis); });
    label->RegisterEventHandler(kEventMouseMove, [this, field](UIEvent& e) { OnLabelMouseMove(e, field); });
    label->RegisterEventHandler(kEventMouseUp, [this, label, field](UIEvent& e) { OnLabelMouseUp(e, label, field); });
    label->RegisterEventHandler(kEventMouseCancel, [this, label, field](UIEvent& e) { CancelLabelDrag(e, label, field); });
}

// A second press within the double-click interval resets the `axis` component to the default value.
// Another press starts a label drag.
template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::OnLabelMouseDown(UIEvent& e, Label* label,
                                                                             TComponentField* field, AxisMember axis)
{
    if (e.Button != 0)
        return;
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_LastLabelMouseDownTime);
    if (elapsed < Platform::GetDoubleClickInterval())
    {
        ValueType v = this->GetValue();
        v.*axis = m_DefaultValue.*axis;
        SetValue(v);
        this->NotifyValueChanged();
        m_LastLabelMouseDownTime = std::chrono::steady_clock::time_point{};
        e.Stop();
        return;
    }
    m_LastLabelMouseDownTime = now;
    if (!m_LabelDragEnabled)
    {
        e.Stop();
        return;
    }
    if (m_DraggingLabel != nullptr)
        return;
    m_LabelDragDidMove = false;
    m_DraggingLabel = label;
    m_DraggingField = field;
    m_DragStartX = e.X;
    m_DragStartValue = field->GetValue();
    label->AddClass("dragging");
    e.Capture(label);
    e.Stop();
}

// The value moves once the drag is past kLabelDragThresholdPx.
template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::OnLabelMouseMove(UIEvent& e, TComponentField* field)
{
    if (!m_DraggingLabel || m_DraggingField != field)
        return;
    const float deltaX = e.X - m_DragStartX;
    if (!m_LabelDragDidMove)
    {
        if (std::fabs(deltaX) <= kLabelDragThresholdPx)
        {
            e.Stop();
            return;
        }
        m_LabelDragDidMove = true;
        if (UIManager* owner = this->GetOwnerManager())
            owner->LockCapturedPointer();
    }
    ComponentType newValue = m_DragStartValue + static_cast<ComponentType>(deltaX * kLabelDragSensitivity);
    // The label scrub writes the component directly, so it has to apply
    // the component's range itself the way the component's own scrub does.
    field->SetValue(field->ClampToValueRange(newValue));
    OnComponentChanged(false);
    e.Stop();
}

// The release ends the drag and commits the value.
template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::OnLabelMouseUp(UIEvent& e, Label* label,
                                                                           TComponentField* field)
{
    if (!m_DraggingLabel || m_DraggingField != field || e.Button != 0)
        return;
    label->RemoveClass("dragging");
    m_DraggingLabel = nullptr;
    m_DraggingField = nullptr;
    if (m_LabelDragDidMove)
        OnComponentChanged(true);
    e.Stop();
}

// Escape or another button during a locked label drag: the component goes back to where the drag
// started. The host's cancel callback then puts back what the drag previewed; without one, that value commits.
template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
void RealVector3Field<TVector, TComponentField, kX, kY, kZ>::CancelLabelDrag(UIEvent& e, Label* label,
                                                                            TComponentField* field)
{
    if (m_DraggingLabel != label || m_DraggingField != field)
        return;
    label->RemoveClass("dragging");
    m_DraggingLabel = nullptr;
    m_DraggingField = nullptr;
    if (m_LabelDragDidMove)
    {
        field->SetValue(m_DragStartValue);
        if (!field->NotifyCancelled())
            OnComponentChanged(true);
    }
    e.Stop();
}

} // namespace GameEngine
