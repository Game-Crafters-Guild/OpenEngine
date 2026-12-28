#pragma once

#include "Panels/Animation/KeyDrag.h"

#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include <functional>
#include <vector>

namespace GameEngine { namespace Animation { class AnimationClip; } }

namespace GameEngine
{

// Draws a dope sheet grid: channels as rows, keyframes as blocks on a time axis.
// Clicking a keyframe block selects it; dragging moves the keyframe in time.
class DopeSheetView : public UIElement
{
public:
    struct SelectedKey
    {
        int Channel = -1;
        float KeyTime = -1.0f;
    };

    using EditGestureFn = std::function<void()>;
    /// The keys of a running drag of the pointer, all of them at each move. False when the drag is over: the keys stay.
    using KeysDraggedFn = std::function<bool(const std::vector<Editor::DraggedKey>& keys)>;
    using KeyframeSelectedFn = std::function<void(int channel, int keyIndex, float keyTime)>;

    struct TrackRow
    {
        int ChannelIndex = -1; // -1 = header/non-channel row; >= 0 = draw keys for this channel
        bool Selectable = true; // when false: keys render dimmed and reject hit/box selection
        bool operator==(const TrackRow& o) const { return ChannelIndex == o.ChannelIndex && Selectable == o.Selectable; }
        bool operator!=(const TrackRow& o) const { return !(*this == o); }
    };

    DopeSheetView();
    void SetClip(const Animation::AnimationClip* clip);
    /// Shows `copy` in the place of the shown clip. The copy has the same channels and keys, so the selection, the range
    /// and a running drag stay. SetClip() drops them.
    void ContinueWithCopy(const Animation::AnimationClip* copy);
    void SetTimeRange(float rangeStart, float rangeEnd);
    void SetCurrentTime(float t);
    void SetActiveChannel(int channel);
    void SetVisibleChannels(const std::vector<int>& channels);
    /** Returns time of the selected keyframe, or -1.f if none selected. */
    float GetSelectedKeyframeTime() const;
    const std::vector<SelectedKey>& GetSelectedKeyframes() const { return m_SelectedKeys; }
    int GetSelectedChannel() const { return m_SelectedChannel; }
    int GetSelectedKeyIndex() const { return m_SelectedKeyIndex; }
    void ClearSelection();
    bool IsBoxSelecting() const { return m_BoxSelecting; }
    void SetOnKeysDragged(KeysDraggedFn fn) { m_OnKeysDragged = std::move(fn); }
    void SetIsChannelLocked(std::function<bool(int channel)> fn) { m_IsChannelLocked = std::move(fn); }
    void SetOnKeyframeSelected(KeyframeSelectedFn fn) { m_OnKeyframeSelected = std::move(fn); }
    void SetOnSelectionChanged(std::function<void()> fn) { m_OnSelectionChanged = std::move(fn); }
    void SetOnSeekToTime(std::function<void(float)> fn) { m_OnSeekToTime = std::move(fn); }
    void SetOnSeekBegin(std::function<void()> fn) { m_OnSeekBegin = std::move(fn); }
    void SetOnSeekEnd(std::function<void()> fn) { m_OnSeekEnd = std::move(fn); }
    void SetOnPan(std::function<void(float deltaTimeSeconds)> fn) { m_OnPan = std::move(fn); }
    void SetOnEditStarted(EditGestureFn fn) { m_OnEditStarted = std::move(fn); }
    void SetOnEditFinished(EditGestureFn fn) { m_OnEditFinished = std::move(fn); }
    void SetRowHeight(float h) { m_RowHeight = h; MarkDirty(VisualDirty); }
    void SetTrackRows(const std::vector<TrackRow>& rows);
    void SetScrollOffset(float y);
    void SetRowTopOffset(float offset) { if (m_RowTopOffset != offset) { m_RowTopOffset = offset; MarkDirty(VisualDirty); } }
    void OnEvent(UIEvent& e) override;
    void OnGeneratePrimitives(UI::PrimitiveEmitContext& ctx, const ResolvedStyle& style,
                              float x, float y, float w, float h) override;
private:
    bool IsLocked(int channel) const { return m_IsChannelLocked && m_IsChannelLocked(channel); }
    /// Makes m_DragKeys of the selected keys. A key of a locked channel stays where it is.
    void TakeSelectionAsDragKeys();
    /// Moves each key of the drag from its time at the press to the time that `target` gives. The selection follows them.
    void MoveDragKeys(const std::function<float(float startTime)>& target);
    /// The latest time that a move of the drag can give a key: a bit after the end of the clip, now or at the press.
    float GetLatestDragTime() const;

    const Animation::AnimationClip* m_Clip = nullptr;
    float m_RangeStart = 0.0f;
    float m_RangeEnd = 10.0f;
    float m_CurrentTime = 0.0f;
    int m_ActiveChannel = -1;
    std::vector<int> m_VisibleChannels;
    int m_SelectedChannel = -1;
    int m_SelectedKeyIndex = -1;
    float m_SelectedKeyTime = -1.0f;
    std::vector<SelectedKey> m_SelectedKeys;

    bool m_DraggingKey = false;
    bool m_ScalingSelection = false;
    bool m_BoxSelecting = false;
    bool m_PendingEmptyAction = false;
    bool m_BoxSelectModifierDown = false;
    int m_DragChannel = -1;
    float m_DragStartTime = 0.0f;
    float m_DragStartDuration = 0.0f;
    float m_DragCurrentTime = 0.0f;
    float m_DragOffsetTime = 0.0f; // time_at_mouse - key_time when drag started (keeps key under cursor)
    float m_EmptyActionStartX = 0.0f;
    float m_EmptyActionStartY = 0.0f;
    float m_BoxStartX = 0.0f;
    float m_BoxStartY = 0.0f;
    float m_BoxEndX = 0.0f;
    float m_BoxEndY = 0.0f;
    float m_ScaleAnchorTime = 0.0f;
    float m_ScaleInitialDuration = 0.0f;
    std::vector<SelectedKey> m_BoxSelectionSeed;
    std::vector<Editor::DraggedKey> m_DragKeys; // with their times at the press
    std::vector<SelectedKey> m_LockedDragKeys; // the selected keys that the drag leaves
    KeysDraggedFn m_OnKeysDragged;
    std::function<bool(int channel)> m_IsChannelLocked;
    KeyframeSelectedFn m_OnKeyframeSelected;
    std::function<void()> m_OnSelectionChanged;
    std::function<void(float)> m_OnSeekToTime;
    std::function<void()> m_OnSeekBegin;
    std::function<void()> m_OnSeekEnd;
    std::function<void(float)> m_OnPan;
    bool m_Panning = false;
    float m_PanLastGlobalX = 0.0f;
    EditGestureFn m_OnEditStarted;
    EditGestureFn m_OnEditFinished;
    bool m_Seeking = false;
    float m_RowHeight = 0.0f;
    float m_RowTopOffset = 0.0f;
    std::vector<TrackRow> m_TrackRows;
    float m_ScrollOffset = 0.0f;
};

} // namespace GameEngine
