#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "Core/CpuProfiler.h"
#include "Types/Types.h"
#include "UI/Controls/DockPanel.h"

namespace GameEngine {

namespace UI::Interaction {
class SelectionModel;
}
namespace Editor {
class CpuProfileSlowFrames;
class SlowFrameMarks;
class SlowFrameNavigator;
class SlowFrameStrip;
}

struct AssetLoadHandle;
struct UIEvent;
class Button;
class ChartView;
class Label;
class TreeView;
class UIElement;

// The CPU profiler panel: a Pause toggle, an export of the recorded frames to a file, a chart of the profiler's frame
// history, and one frame's call tree in a TreeView. A paused panel shows one frame of the history that it froze.
class CpuProfilerPanel : public DockPanel {
  public:
    std::string_view DeclaredTabIconClass() const override { return "timer-icon"; }

    CpuProfilerPanel();
    ~CpuProfilerPanel() override;

    void OnPostLayout() override;
    void OnMountVisibilityChanged(bool isVisible) override;
    void Update();

    /// What the Export button does with the reading that the panel holds at the click.
    void SetOnExport(std::function<void(Profiling::CpuProfiler::Reading)> onExport);

  private:
    enum class SortColumn { Name, Total, Self, Calls };
    class ScopeTree;

    void BuildUI();
    void BuildScopeTree();
    void RefreshRows();
    void OpenNewParentRows();
    void BindScopeRow(std::uint64_t id, UIElement& row);
    void OnScopeRowOpenChanged(std::uint64_t id, bool open);
    // Ctrl+C: also while the chart has the focus, so that one scope compares across the slow frames.
    void CopySelectedRow(UIEvent& e);
    std::unique_ptr<UIElement> BuildChartArea();
    void AttachChartScrubHandlers();
    // A press on the chart, or on the strip over it away from every mark.
    void OnChartMouseDown(UIEvent& e);
    void OnChartClicked(float localX, float chartWidth);
    // Shows frame `frame` of the frozen reading.
    void SelectFrame(std::size_t frame);
    // Left and Right step through the slow frames, Up and Down move the selected row of the scope list.
    void OnChartKeyDown(UIEvent& e);
    void MoveSelectedRow(const UIEvent& e);
    // The frame that a paused panel shows: the cursor's frame, or the newest one.
    std::size_t ShownFrozenFrame() const;
    void SnapshotHistoryForFreeze();
    void ClearCursor();
    void TogglePause();
    void Pause();
    void UpdateHeaderLabel();
    void UpdateSortHeaderLabels();
    void OnSortHeaderClicked(SortColumn column);
    void LoadAndAttachPanelStyle();

    Button* m_EnableButton = nullptr;
    Button* m_ExportButton = nullptr;
    std::function<void(Profiling::CpuProfiler::Reading)> m_OnExport;
    Label* m_HeaderLabel = nullptr;
    Label* m_SortNameLabel = nullptr;
    Label* m_SortTotalLabel = nullptr;
    Label* m_SortSelfLabel = nullptr;
    Label* m_SortCallsLabel = nullptr;
    // The column titles over the tree; it lines its columns up with the rows' cells.
    UIElement* m_ListHeader = nullptr;
    ChartView* m_Chart = nullptr;
    Editor::SlowFrameStrip* m_SlowFrameStrip = nullptr;
    Editor::SlowFrameNavigator* m_SlowFrameNavigator = nullptr;
    TreeView* m_Tree = nullptr;
    std::unique_ptr<ScopeTree> m_ScopeTree;
    std::unique_ptr<UI::Interaction::SelectionModel> m_Selection;
    // The parent rows the panel has shown, by row id. A parent row opens the first time it shows, except
    // ECS.Systems; after that its open state is the user's.
    FastHashSet<std::uint64_t> m_SeenParentRows;
    // The frame's rows, kept so that a refresh reuses their storage.
    std::vector<Profiling::CpuProfiler::TreeRow> m_FrameRows;
    // True when the frame has no call tree and the rows are its flat samples, which have no self time.
    bool m_ShowsFlatSamples = false;

    SortColumn m_SortColumn = SortColumn::Total;
    bool m_SortAscending = false;

    std::vector<float> m_FrozenCpuHistory;
    Profiling::CpuProfiler::Reading m_FrozenReading;
    // The slow frames of m_FrozenReading, and their marks; null while the panel is live.
    std::unique_ptr<Editor::CpuProfileSlowFrames> m_FrozenSlowFrames;
    std::unique_ptr<Editor::SlowFrameMarks> m_SlowFrameMarks;
    bool m_ChartFrozen = false;
    bool m_Paused = false;
    bool m_CursorDirty = false;
    int m_CursorFrame = -1;
    bool m_Scrubbing = false;

    std::chrono::steady_clock::time_point m_LastChartClickTime{};
    float m_LastChartClickX = 0.0f;
    float m_LastChartClickY = 0.0f;
    bool m_HasLastChartClick = false;

    int m_FrameCounter = 0;

    bool m_StyleAttached = false;
    bool m_StyleLoadScheduled = false;
    std::unique_ptr<AssetLoadHandle> m_PanelStyleLoadHandle;
};

} // namespace GameEngine
