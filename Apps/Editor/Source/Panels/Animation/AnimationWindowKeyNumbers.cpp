// The part of AnimationWindowPanel that edits the time and the value of the selected key in the stats bar, by a typed
// number or by a drag of the label beside it. All numbers from the first to the last are one undo step.

#include "Panels/Animation/AnimationWindowPanel.h"

#include "Panels/Animation/KeyNumberEdit.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/UIManager.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace GameEngine
{
using Editor::KeyNumberEdit;

void AnimationWindowPanel::WireKeyNumber(KeyNumberEdit::Number number, FloatField* field, Label* label)
{
    if (field)
    {
        if (number == KeyNumberEdit::Number::Time)
            field->SetValueRange(0.0f, std::numeric_limits<float>::max());
        field->SetOnValueChanging([this, number](const float& value) { ApplyKeyNumber(number, value); });
        // The field ends its typing also after another key or value was selected, so its number goes only to the edit that it
        // opened. Then it shows the number of the selected key again.
        const auto hasOpenEdit = [this, number]() { return m_KeyNumberEdit && m_KeyNumberEdit->GetNumber() == number; };
        field->SetOnCommit(
            [this, number, field, hasOpenEdit]()
            {
                if (hasOpenEdit())
                {
                    ApplyKeyNumber(number, field->GetValue());
                    EndKeyNumberEdit();
                }
                UpdateStatsBar();
            });
        field->SetOnCancel(
            [this, hasOpenEdit]()
            {
                if (hasOpenEdit())
                    CancelKeyNumberEdit();
                UpdateStatsBar();
            });
    }
    if (!m_WiredElements.ClaimNew(label))
        return;
    label->RegisterEventHandler(kEventMouseDown, [this, number, label](UIEvent& e) { StartKeyNumberDrag(number, *label, e); });
    label->RegisterEventHandler(kEventMouseMove, [this](UIEvent& e) { DragKeyNumber(e); });
    label->RegisterEventHandler(kEventMouseUp, [this](UIEvent& e) { EndKeyNumberDrag(e); });
    label->RegisterEventHandler(kEventMouseCancel, [this](UIEvent& e) { CancelKeyNumberDrag(e); });
}

std::optional<KeyNumberEdit> AnimationWindowPanel::FindSelectedKeyNumber(KeyNumberEdit::Number number) const
{
    if (!m_CurvesGraphView || !m_CurrentClip || m_CurvesGraphView->GetSelectedKeyframes().size() != 1u)
        return std::nullopt;
    const CurvesGraphView::SelectedKey& key = m_CurvesGraphView->GetSelectedKeyframes().front();
    if (m_LockedChannels.contains(key.Channel))
        return std::nullopt;
    return KeyNumberEdit::Find(*m_CurrentClip, number, key.Channel, m_SelectedComponent, key.KeyTime);
}

void AnimationWindowPanel::ApplyKeyNumber(KeyNumberEdit::Number number, float value)
{
    if (m_KeyNumberEdit && m_KeyNumberEdit->GetNumber() != number)
        EndKeyNumberEdit();
    if (!m_KeyNumberEdit)
    {
        std::optional<KeyNumberEdit> edit = FindSelectedKeyNumber(number);
        // The same number is no edit: it makes no editable copy of a model's clip.
        if (!edit || edit->GetStart() == value || !EnsureEditableClip())
            return;
        BeginClipUndoGesture(number == KeyNumberEdit::Number::Time ? "Edit Keyframe Time" : "Edit Keyframe Value");
        if (m_UndoRedo)
            m_KeyNumberGesture = m_UndoRedo->OpenHeldGesture([this]() { EndKeyNumberEdit(); });
        m_KeyNumberEdit = std::move(edit);
    }
    const float keyTime = m_KeyNumberEdit->Apply(*m_CurrentClipAsset, value);
    RecomputeAutoTangents(static_cast<size_t>(m_KeyNumberEdit->GetChannel()));
    SelectKeysAtTheirNewTimes({{m_KeyNumberEdit->GetChannel(), keyTime}});
    RefreshEditedClipState();
}

void AnimationWindowPanel::SelectKeysAtTheirNewTimes(std::vector<CurvesGraphView::SelectedKey> keys)
{
    m_LastSelectionSnapshot.GraphKeys = keys;
    m_CurvesGraphView->RestoreSelection(std::move(keys), m_SelectedChannel, m_SelectedComponent);
}

void AnimationWindowPanel::EndKeyNumberEdit()
{
    // The first move of a drag comes through here before its edit opens, and that drag goes on.
    const std::optional<KeyNumberEdit> edit = std::exchange(m_KeyNumberEdit, std::nullopt);
    if (!edit)
        return;
    m_KeyNumberDrag.reset();
    m_KeyNumberGesture.Close();
    // A press on another key selected that one before it came here.
    CommitClipUndoGesture(m_LastSelectionSnapshot.GraphKeys);
    if (const std::optional<float> durationBefore = edit->GetStartDuration())
        FollowClipDuration(*durationBefore);
    UpdateStatsBar();
}

void AnimationWindowPanel::CancelKeyNumberEdit()
{
    if (!m_KeyNumberEdit)
        return;
    SelectKeysAtTheirNewTimes({{m_KeyNumberEdit->GetChannel(), m_KeyNumberEdit->Restore(*m_CurrentClipAsset)}});
    RefreshEditedClipState();
    // The clip has the bytes of the start again, so this records no step.
    EndKeyNumberEdit();
}

void AnimationWindowPanel::StartKeyNumberDrag(KeyNumberEdit::Number number, Label& label, UIEvent& e)
{
    if (e.Button != 0)
        return;
    EndKeyNumberEdit();
    const std::optional<KeyNumberEdit> key = FindSelectedKeyNumber(number);
    if (!key)
        return;
    m_KeyNumberDrag = KeyNumberDrag{number, key->GetStart(), e.X};
    e.Capture(&label);
    e.Stop();
}

void AnimationWindowPanel::DragKeyNumber(UIEvent& e)
{
    if (!m_KeyNumberDrag || !m_CurvesGraphView)
        return;
    if (UIManager* manager = GetOwnerManager())
        manager->CancelCaptureOnEscape();
    constexpr float kChangePerPixel = 0.01f;
    float number = m_KeyNumberDrag->Start + (e.X - m_KeyNumberDrag->PressX) * kChangePerPixel;
    // The key stays on the shown part of the graph.
    if (m_KeyNumberDrag->Number == KeyNumberEdit::Number::Time)
    {
        if (m_SnapTime && m_TimelineState.fps > 0.0f)
            number = std::round(number * m_TimelineState.fps) / m_TimelineState.fps;
        number = std::clamp(number, m_TimelineState.viewStart, m_TimelineState.viewEnd);
    }
    else
    {
        constexpr float kValueStepsPerUnit = 10.0f;
        if (m_SnapValue)
            number = std::round(number * kValueStepsPerUnit) / kValueStepsPerUnit;
        float lowest = 0.0f;
        float highest = 0.0f;
        m_CurvesGraphView->GetValueRange(lowest, highest);
        number = std::clamp(number, lowest, highest);
    }
    ApplyKeyNumber(m_KeyNumberDrag->Number, number);
    UpdateStatsBar();
    e.Stop();
}

void AnimationWindowPanel::EndKeyNumberDrag(UIEvent& e)
{
    if (!std::exchange(m_KeyNumberDrag, std::nullopt))
        return;
    EndKeyNumberEdit();
    e.Stop();
}

void AnimationWindowPanel::CancelKeyNumberDrag(UIEvent& e)
{
    if (!std::exchange(m_KeyNumberDrag, std::nullopt))
        return;
    CancelKeyNumberEdit();
    e.Stop();
}

} // namespace GameEngine
