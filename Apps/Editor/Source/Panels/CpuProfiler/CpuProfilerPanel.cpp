#include "Panels/CpuProfilerPanel.h"

#include "Panels/CpuProfiler/SlowFrames/SlowFrameMarks.h"
#include "Panels/CpuProfiler/SlowFrames/SlowFrameNavigator.h"
#include "Panels/CpuProfiler/SlowFrames/SlowFrameStrip.h"

#include "Mathematics/Interpolation.h"
#include "Platform/SystemMetrics.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "Diagnostics/CpuProfile/CpuProfileSlowFrames.h"
#include "Input/KeyCodes.h"
#include "Types/Fnv1a.h"
#include "UI/Assets/UIStyleAsset.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/ChartView.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TreeView.h"
#include "UI/ElementBuilder.h"
#include "UI/Interaction/Selection.h"
#include "UI/StyleUtil.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

namespace GameEngine {

using Profiling::CpuProfiler;

// The frame's scope rows as the panel's TreeView reads them. A row's id is the hash of its path of names from the
// top level and of its worker flag, so a row keeps its id, its open state and its selection from frame to frame.
class CpuProfilerPanel::ScopeTree final : public TreeChangeTrackingProvider
{
  public:
    struct Node
    {
        CpuProfiler::TreeRow Row;
        TreeId Id = 0;
        TreeId Parent = 0;
        // The node's children are m_ChildIds[FirstChild, FirstChild + ChildCount).
        std::uint32_t FirstChild = 0;
        std::uint32_t ChildCount = 0;
    };

    // Replaces the rows with `rows`, a preorder list (TreeRow::depth), and takes their storage. With `flatSort`,
    // every row is a top-level row in the order of `column`.
    void Assign(std::vector<CpuProfiler::TreeRow>& rows, bool flatSort, SortColumn column, bool ascending);
    void Clear();

    const Node* Find(TreeId id) const;
    // True when `ancestor` is a parent row of `id`, at any level.
    bool IsBelow(TreeId id, TreeId ancestor) const;
    const std::vector<Node>& Nodes() const { return m_Nodes; }

    int GetRootCount() const override { return static_cast<int>(m_RootIds.size()); }
    TreeId GetRootId(int index) const override { return m_RootIds[static_cast<std::size_t>(index)]; }
    int GetChildCount(TreeId parent) const override;
    TreeId GetChildId(TreeId parent, int index) const override;
    const char* GetLabel(TreeId id) const override;
    bool IsExpandable(TreeId id) const override { return GetChildCount(id) > 0; }

  private:
    static bool Precedes(const CpuProfiler::TreeRow& first, const CpuProfiler::TreeRow& second, SortColumn column,
                         bool ascending);
    void IndexNodes();
    void LinkChildren();
    void Publish();

    std::vector<Node> m_Nodes;
    std::vector<TreeId> m_RootIds;
    std::vector<TreeId> m_ChildIds;
    FastHashMap<TreeId, std::uint32_t> m_IndexById;
    // The id of the last row at each depth while Assign walks the preorder rows.
    std::vector<TreeId> m_PathIds;
    // Each node's id and parent, in order, at this and at the last publish: an equal list is a change of values.
    std::vector<std::pair<TreeId, TreeId>> m_Links;
    std::vector<std::pair<TreeId, TreeId>> m_PublishedLinks;
    std::vector<TreeId> m_ChangedIds;
};

namespace {

// The cells that the panel adds to a TreeView row, after the row's name.
struct ScopeRowCells
{
    // A note after the name: the mark of a worker row, or what the ECS.Systems row's Self holds.
    Label* Mark = nullptr;
    Label* Total = nullptr;
    Label* Self = nullptr;
    Label* Calls = nullptr;
};

// Under this width of the rows, in logical px, the ECS.Systems note leaves its name and its times too little room:
// the note then shows only in the tooltip of the row's Self.
constexpr float kNoteLeastRowsWidthPx = 600.0f;

// Under this width of the panel, in logical px, the place among the slow frames is short, so that the text of the frame
// keeps its time.
constexpr float kFullPositionLeastPanelWidthPx = 600.0f;

constexpr std::string_view kWorkerMark = "in parallel";
constexpr std::string_view kWorkerMarkTooltip =
    "This system ran on a job worker thread, at the same time as the main thread, so its time is not a part of "
    "its parent's Total. Its time is the sum of its runs in the frame.";
constexpr std::string_view kSystemsMark = "Self: scheduler, commands, waits";
constexpr std::string_view kSystemsSelfTooltip =
    "The main thread's time outside the system rows that ran on it: the scheduler, the deferred commands that "
    "apply after each simulation step, the step hooks, and the wait for the job workers.";
constexpr std::string_view kSystemsTotalTooltip =
    "The main thread's time in the systems' update, from its start to its end. The rows marked \"in parallel\" "
    "ran on job workers at the same time, so the child rows can add up to more than this time.";

// Adds `className` to `row` as a new label cell and returns it.
Label* AddRowCell(UIElement& row, std::string_view className)
{
    std::unique_ptr<Label> cell = UI::Element<Label>().Class(className).Build();
    Label* added = cell.get();
    row.AddChild(std::move(cell));
    return added;
}

// The panel's cells of a pooled TreeView row. A row that the view made after the last bind gets them here.
ScopeRowCells FindOrAddRowCells(UIElement& row)
{
    ScopeRowCells cells;
    for (const auto& child : row.GetChildren())
    {
        if (child->HasClass("cpu-profiler-row-mark"))
            cells.Mark = static_cast<Label*>(child.get());
        else if (child->HasClass("cpu-profiler-col-total"))
            cells.Total = static_cast<Label*>(child.get());
        else if (child->HasClass("cpu-profiler-col-self"))
            cells.Self = static_cast<Label*>(child.get());
        else if (child->HasClass("cpu-profiler-col-count"))
            cells.Calls = static_cast<Label*>(child.get());
        else if (child->HasClass("tree-title"))
            child->AddClass("tree-title-no-icon");
    }
    if (cells.Total)
        return cells;
    cells.Mark = AddRowCell(row, "cpu-profiler-row-mark");
    cells.Total = AddRowCell(row, "cpu-profiler-col-total");
    cells.Self = AddRowCell(row, "cpu-profiler-col-self");
    cells.Calls = AddRowCell(row, "cpu-profiler-col-count");
    return cells;
}

// The last frame's flat samples as top-level rows. A sample sums a scope's time over its threads, nested scopes
// included, so it has no self time.
void AssignFlatSampleRows(std::vector<CpuProfiler::TreeRow>& rows)
{
    std::vector<std::pair<std::string_view, CpuProfiler::Sample>> samples;
    CpuProfiler::Get().CopyFrameSamples(samples);
    rows.clear();
    rows.reserve(samples.size());
    for (const auto& [name, sample] : samples)
    {
        CpuProfiler::TreeRow& row = rows.emplace_back();
        row.name.assign(name.data(), name.size());
        row.totalMs = sample.totalMs;
        row.callCount = sample.count;
        row.onWorker = sample.workerSystemCount > 0;
    }
}

// Milliseconds with three decimals: a system of a few microseconds does not read as zero, and the decimal points
// of a right-aligned column line up.
std::string FormatMs(double ms)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.3f ms", ms);
    return std::string(text);
}

std::string FormatCount(std::uint32_t count)
{
    char text[24];
    std::snprintf(text, sizeof(text), "x%u", count);
    return std::string(text);
}

} // namespace

void CpuProfilerPanel::ScopeTree::Assign(std::vector<CpuProfiler::TreeRow>& rows, bool flatSort, SortColumn column,
                                         bool ascending)
{
    m_Nodes.clear();
    m_IndexById.clear();
    m_PathIds.clear();
    for (CpuProfiler::TreeRow& row : rows)
    {
        const std::size_t depth = std::min(static_cast<std::size_t>(std::max(row.depth, 0)), m_PathIds.size());
        m_PathIds.resize(depth);
        const TreeId parent = depth > 0 ? m_PathIds[depth - 1] : 0;
        // A system that ran on the main thread and on a worker in one frame has two rows of one name: the worker
        // flag in the seed keeps each row's id when their order changes.
        const std::uint64_t seed =
            Hashing::HashCombine(Hashing::HashCombine(Hashing::kFnv1a64OffsetBasis, parent), row.onWorker ? 1u : 0u);
        TreeId id = Hashing::Fnv1a64(std::string_view(row.name), seed);
        // A second scope of one name under one parent takes the next free id.
        while (id == 0 || m_IndexById.contains(id))
            id = Hashing::HashCombine(id, Hashing::kGoldenRatio64);
        m_PathIds.push_back(id);
        m_IndexById.emplace(id, static_cast<std::uint32_t>(m_Nodes.size()));
        Node& node = m_Nodes.emplace_back();
        node.Row = std::move(row);
        node.Id = id;
        node.Parent = flatSort ? 0 : parent;
    }
    if (flatSort)
    {
        std::sort(m_Nodes.begin(), m_Nodes.end(), [column, ascending](const Node& first, const Node& second) {
            return Precedes(first.Row, second.Row, column, ascending);
        });
        for (Node& node : m_Nodes)
            node.Row.depth = 0;
        IndexNodes();
    }
    LinkChildren();
    Publish();
}

void CpuProfilerPanel::ScopeTree::Clear()
{
    if (m_Nodes.empty())
        return;
    m_Nodes.clear();
    m_IndexById.clear();
    LinkChildren();
    Publish();
}

const CpuProfilerPanel::ScopeTree::Node* CpuProfilerPanel::ScopeTree::Find(TreeId id) const
{
    const auto found = m_IndexById.find(id);
    return found == m_IndexById.end() ? nullptr : &m_Nodes[found->second];
}

bool CpuProfilerPanel::ScopeTree::IsBelow(TreeId id, TreeId ancestor) const
{
    for (const Node* node = Find(id); node && node->Parent != 0; node = Find(node->Parent))
    {
        if (node->Parent == ancestor)
            return true;
    }
    return false;
}

int CpuProfilerPanel::ScopeTree::GetChildCount(TreeId parent) const
{
    const Node* node = Find(parent);
    return node ? static_cast<int>(node->ChildCount) : 0;
}

TreeId CpuProfilerPanel::ScopeTree::GetChildId(TreeId parent, int index) const
{
    const Node* node = Find(parent);
    if (!node || index < 0 || static_cast<std::uint32_t>(index) >= node->ChildCount)
        return 0;
    return m_ChildIds[node->FirstChild + static_cast<std::uint32_t>(index)];
}

const char* CpuProfilerPanel::ScopeTree::GetLabel(TreeId id) const
{
    const Node* node = Find(id);
    return node ? node->Row.name.c_str() : "";
}

bool CpuProfilerPanel::ScopeTree::Precedes(const CpuProfiler::TreeRow& first, const CpuProfiler::TreeRow& second,
                                           SortColumn column, bool ascending)
{
    switch (column)
    {
    case SortColumn::Name:
        return ascending ? first.name < second.name : first.name > second.name;
    case SortColumn::Total:
        return ascending ? first.totalMs < second.totalMs : first.totalMs > second.totalMs;
    case SortColumn::Self:
        return ascending ? first.selfMs < second.selfMs : first.selfMs > second.selfMs;
    case SortColumn::Calls:
        return ascending ? first.callCount < second.callCount : first.callCount > second.callCount;
    }
    return false;
}

void CpuProfilerPanel::ScopeTree::IndexNodes()
{
    m_IndexById.clear();
    for (std::size_t index = 0; index < m_Nodes.size(); ++index)
        m_IndexById.emplace(m_Nodes[index].Id, static_cast<std::uint32_t>(index));
}

void CpuProfilerPanel::ScopeTree::LinkChildren()
{
    m_RootIds.clear();
    for (Node& node : m_Nodes)
    {
        node.FirstChild = 0;
        node.ChildCount = 0;
    }
    for (const Node& node : m_Nodes)
    {
        if (node.Parent == 0)
            m_RootIds.push_back(node.Id);
        else
            ++m_Nodes[m_IndexById.at(node.Parent)].ChildCount;
    }
    std::uint32_t nextSlot = 0;
    for (Node& node : m_Nodes)
    {
        node.FirstChild = nextSlot;
        nextSlot += node.ChildCount;
        node.ChildCount = 0;
    }
    m_ChildIds.resize(nextSlot);
    // Preorder lists a parent's children in their order, so each child takes the parent's next slot.
    for (const Node& node : m_Nodes)
    {
        if (node.Parent == 0)
            continue;
        Node& parent = m_Nodes[m_IndexById.at(node.Parent)];
        m_ChildIds[parent.FirstChild + parent.ChildCount++] = node.Id;
    }
}

void CpuProfilerPanel::ScopeTree::Publish()
{
    m_Links.clear();
    for (const Node& node : m_Nodes)
        m_Links.emplace_back(node.Id, node.Parent);
    if (m_Links != m_PublishedLinks)
    {
        m_PublishedLinks.swap(m_Links);
        MarkStructureChanged();
    }
    // Every frame has other numbers, also for a row that keeps its place.
    m_ChangedIds.clear();
    for (const Node& node : m_Nodes)
        m_ChangedIds.push_back(node.Id);
    MarkChangedBatch(m_ChangedIds);
}

CpuProfilerPanel::~CpuProfilerPanel()
{
    // The pending asset callbacks capture this panel; withdraw them before it goes
    // away (destroying an AssetLoadHandle does not).
    if (m_PanelStyleLoadHandle)
        m_PanelStyleLoadHandle->Cancel();
    // The tree is a child element, so it outlives this panel's members: it must not keep their addresses.
    if (m_Tree)
    {
        m_Tree->SetDataProvider(nullptr);
        m_Tree->SetSelectionModel(nullptr);
    }
}

CpuProfilerPanel::CpuProfilerPanel()
    : DockPanel("CPU Profiler")
    , m_ScopeTree(std::make_unique<ScopeTree>())
    , m_Selection(std::make_unique<UI::Interaction::SelectionModel>())
{
    AddClass("cpu-profiler-panel");
    BuildUI();
}

void CpuProfilerPanel::SetOnExport(std::function<void(Profiling::CpuProfiler::Reading)> onExport)
{
    m_OnExport = std::move(onExport);
}

void CpuProfilerPanel::BuildUI()
{
    // Toolbar
    auto toolbar = std::make_unique<UIElement>();
    toolbar->AddClass("cpu-profiler-toolbar");

    auto pauseBtn = std::make_unique<Button>();
    pauseBtn->AddClass("small");
    pauseBtn->AddClass("secondary");
    pauseBtn->AddClass("cpu-profiler-btn-pause");
    pauseBtn->SetText("Pause");
    pauseBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { TogglePause(); });
    m_EnableButton = pauseBtn.get();
    toolbar->AddChild(std::move(pauseBtn));

    auto exportBtn = std::make_unique<Button>();
    exportBtn->AddClass("small");
    exportBtn->AddClass("secondary");
    exportBtn->AddClass("cpu-profiler-btn-export");
    exportBtn->SetText("Export...");
    exportBtn->SetTooltip("Save the recorded frames to a CSV file. The file marks the slow frames.");
    exportBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) {
        if (m_OnExport)
            m_OnExport(m_Paused ? m_FrozenReading : Profiling::CpuProfiler::Get().SnapshotReading());
    });
    m_ExportButton = exportBtn.get();
    toolbar->AddChild(std::move(exportBtn));

    auto header = std::make_unique<Label>();
    header->AddClass("cpu-profiler-header");
    header->SetText("CPU profiler disabled");
    m_HeaderLabel = header.get();
    toolbar->AddChild(std::move(header));

    auto navigator = std::make_unique<Editor::SlowFrameNavigator>();
    navigator->SetOnFrameChosen([this](std::size_t frame) { SelectFrame(frame); });
    navigator->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e) { OnChartKeyDown(e); });
    m_SlowFrameNavigator = navigator.get();
    toolbar->AddChild(std::move(navigator));

    AddChild(std::move(toolbar));
    AddChild(BuildChartArea());
    AttachChartScrubHandlers();

    // Scope list header row — clickable column labels for sorting.
    auto listHeader = std::make_unique<UIElement>();
    listHeader->AddClass("cpu-profiler-list-header");
    {
        auto makeSortHeader = [this](const char* baseClass, SortColumn column,
                                     Label*& out) {
            auto label = std::make_unique<Label>();
            label->AddClass(baseClass);
            label->AddClass("cpu-profiler-sort-header");
            label->RegisterEventHandler(kEventMouseDown, [this, column](UIEvent& e) {
                if (e.Button != 0)
                    return;
                OnSortHeaderClicked(column);
                e.Stop();
            });
            out = label.get();
            return label;
        };

        listHeader->AddChild(makeSortHeader("cpu-profiler-col-name",
                                            SortColumn::Name, m_SortNameLabel));
        listHeader->AddChild(makeSortHeader("cpu-profiler-col-total",
                                            SortColumn::Total, m_SortTotalLabel));
        listHeader->AddChild(makeSortHeader("cpu-profiler-col-self",
                                            SortColumn::Self, m_SortSelfLabel));
        listHeader->AddChild(makeSortHeader("cpu-profiler-col-count",
                                            SortColumn::Calls, m_SortCallsLabel));
    }
    m_ListHeader = listHeader.get();
    AddChild(std::move(listHeader));
    UpdateSortHeaderLabels();

    BuildScopeTree();

    RegisterEventHandler(kEventKeyDown, [this](UIEvent& e) {
        CopySelectedRow(e);
        if (e.Key != Input::kKeyCode_Space)
            return;
        TogglePause();
        e.Stop();
    });
}

std::unique_ptr<UIElement> CpuProfilerPanel::BuildChartArea()
{
    // Frame-time chart fed by CpuProfiler's own per-frame history so the
    // chart length and the scrub cursor map 1:1 onto captured tree frames.
    auto chart = std::make_unique<ChartView>();
    chart->AddClass("cpu-profiler-chart");
    chart->SetMode(ChartView::Mode::Line);
    chart->SetProvider([this](std::vector<float>& out) {
        auto& prof = Profiling::CpuProfiler::Get();
        if (m_Paused)
        {
            out = m_FrozenCpuHistory;
            return;
        }
        if (prof.IsEnabled())
            prof.CopyFrameHistoryTotals(out);
        else
            out.clear();
    });
    chart->SetValueFormatter([](float v) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.2f ms", v);
        return std::string(buf);
    });
    chart->SetFocusable(true);
    chart->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e) { OnChartKeyDown(e); });
    m_Chart = chart.get();

    auto strip = std::make_unique<Editor::SlowFrameStrip>();
    strip->SetOnFrameClicked([this](std::size_t frame) {
        // Two clicks on the chart with a click on a mark between them are no double-click.
        m_HasLastChartClick = false;
        SelectFrame(frame);
        if (UIManager* ui = GetOwnerManager())
            ui->FocusElement(m_Chart);
    });
    m_SlowFrameStrip = strip.get();

    // The strip comes after the chart, so the marks show over its top edge.
    return UI::Element<UIElement>()
        .Class("cpu-profiler-chart-area")
        .Children(std::move(chart), std::move(strip))
        .Build();
}

void CpuProfilerPanel::BuildScopeTree()
{
    auto tree = std::make_unique<TreeView>();
    tree->AddClass("cpu-profiler-tree");
    // Each top-level scope is a row of its own, also when the frame has one.
    tree->SetShowRoot(true);
    tree->SetKeyboardSingleSelectOnly(true);
    tree->SetSelectionModel(m_Selection.get());
    tree->SetDataProvider(m_ScopeTree.get());
    tree->SetOnRowBound([this](TreeId id, UIElement* row) {
        if (row)
            BindScopeRow(id, *row);
    });
    tree->SetOnExpansionChanged([this](TreeId id, bool open) { OnScopeRowOpenChanged(id, open); });
    m_Tree = tree.get();
    AddChild(std::move(tree));
}

void CpuProfilerPanel::BindScopeRow(TreeId id, UIElement& row)
{
    const ScopeTree::Node* node = m_ScopeTree->Find(id);
    if (!node)
        return;
    const ScopeRowCells cells = FindOrAddRowCells(row);
    cells.Total->SetText(FormatMs(node->Row.totalMs));
    cells.Self->SetText(m_ShowsFlatSamples ? std::string() : FormatMs(node->Row.selfMs));
    cells.Calls->SetText(FormatCount(node->Row.callCount));

    // The pooled cells keep the texts of the row they showed last, so each bind sets every one of them.
    const bool systemsRow = !m_ShowsFlatSamples && node->Row.name == Profiling::kEcsSystemsScopeName;
    const bool workerRow = node->Row.onWorker;
    const bool roomForNote = m_Tree && m_Tree->GetViewportWidth() >= kNoteLeastRowsWidthPx;
    UIUtil::SetShown(*cells.Mark, workerRow || (systemsRow && roomForNote));
    cells.Mark->SetText(std::string(workerRow ? kWorkerMark : kSystemsMark));
    cells.Mark->SetTooltip(std::string(workerRow ? kWorkerMarkTooltip : systemsRow ? kSystemsSelfTooltip : ""));
    cells.Self->SetTooltip(std::string(systemsRow ? kSystemsSelfTooltip : ""));
    cells.Total->SetTooltip(std::string(systemsRow ? kSystemsTotalTooltip : ""));
}

void CpuProfilerPanel::OnScopeRowOpenChanged(TreeId id, bool open)
{
    // A closed row hides its child rows, so a selection on one of them moves to the closed row, as Left does.
    const TreeId selected = static_cast<TreeId>(m_Selection->GetAnchor());
    if (open || selected == 0 || !m_ScopeTree->IsBelow(selected, id))
        return;
    m_Selection->SetSingle(id);
    if (m_Tree)
        m_Tree->SyncSelectionVisuals();
}

void CpuProfilerPanel::CopySelectedRow(UIEvent& e)
{
    if (e.Key != Input::kKeyCode_C || !Input::IsPrimaryShortcutModifier(e.Mods))
        return;
    const ScopeTree::Node* node = m_ScopeTree->Find(static_cast<TreeId>(m_Selection->GetAnchor()));
    if (!node)
        return;
    std::string text = node->Row.name;
    text += '\t';
    text += FormatMs(node->Row.totalMs);
    text += '\t';
    text += FormatMs(node->Row.selfMs);
    text += '\t';
    text += FormatCount(node->Row.callCount);
    if (UIManager* ui = GetOwnerManager())
    {
        if (auto* platform = ui->GetPlatform())
            platform->SetClipboardText(text.c_str());
    }
    e.Stop();
}

void CpuProfilerPanel::OpenNewParentRows()
{
    // A parent row opens the first time it shows, so the frame reads as a whole; ECS.Systems stays closed, because
    // a frame runs dozens of systems. After that a row keeps the open state that the user gives it.
    for (const ScopeTree::Node& node : m_ScopeTree->Nodes())
    {
        if (node.ChildCount == 0 || !m_SeenParentRows.insert(node.Id).second)
            continue;
        if (node.Row.name != Profiling::kEcsSystemsScopeName)
            m_Tree->SetExpanded(node.Id, true);
    }
}

void CpuProfilerPanel::Update()
{
    if (GetLayoutWidth() <= 0.0f || GetLayoutHeight() <= 0.0f)
        return;

    // Auto-arm whenever the panel is visible and not explicitly paused —
    // matches the Monitors panel's "always running while open" model.
    auto& prof = Profiling::CpuProfiler::Get();
    if (!m_Paused && !prof.IsEnabled())
        prof.SetEnabled(true);

    // A paused panel changes its text only when the user picks a frame.
    if (!m_Paused)
        UpdateHeaderLabel();
    // The tree's vertical scroll bar takes width from the rows only while the rows overflow.
    if (m_ListHeader && m_Tree)
        UIUtil::SetClassPresent(*m_ListHeader, "cpu-profiler-list-header-scrolls",
                                m_Tree->GetContentHeight() > m_Tree->GetViewportHeight());

    // When paused, only rebuild rows when the cursor moved. Rows otherwise
    // hold their state so the user can read a snapshot instead of watching
    // live values overwrite the scrubbed frame.
    if (m_Paused)
    {
        m_SlowFrameNavigator->SetCompact(GetLayoutWidth() < kFullPositionLeastPanelWidthPx);
        if (!m_CursorDirty)
            return;
        m_CursorDirty = false;
        RefreshRows();
        return;
    }

    if ((++m_FrameCounter & 7) != 0)
        return;

    if (!prof.IsEnabled())
    {
        // Clear rows so stale data doesn't linger after disabling.
        m_ScopeTree->Clear();
        return;
    }

    RefreshRows();
}

void CpuProfilerPanel::UpdateHeaderLabel()
{
    auto& prof = Profiling::CpuProfiler::Get();

    if (m_EnableButton)
    {
        if (m_Paused)
        {
            m_EnableButton->SetText("Resume");
            m_EnableButton->AddClass("paused");
        }
        else
        {
            m_EnableButton->SetText("Pause");
            m_EnableButton->RemoveClass("paused");
        }
    }

    if (m_ExportButton)
        m_ExportButton->SetEnabled(m_Paused ? !m_FrozenReading.frames.empty() : prof.GetFrameHistorySize() > 0);

    if (!m_HeaderLabel)
        return;
    if (m_Paused && m_CursorFrame >= 0 &&
        static_cast<std::size_t>(m_CursorFrame) < m_FrozenCpuHistory.size())
    {
        const Profiling::CpuProfiler::FrameHistoryEntry& frame =
            m_FrozenReading.frames[static_cast<std::size_t>(m_CursorFrame)];
        const std::size_t offsetFromEnd = m_FrozenReading.frames.size() - 1 - static_cast<std::size_t>(m_CursorFrame);
        const std::string_view mark = m_FrozenSlowFrames->MarkOf(frame);
        m_HeaderLabel->SetText(std::format("scrub: {:.2f} ms  (frame -{}{}{})", frame.totalMs, offsetFromEnd,
                                           mark.empty() ? "" : ", ", mark));
        return;
    }
    if (m_Paused && m_SlowFrameMarks)
    {
        m_HeaderLabel->SetText(m_SlowFrameMarks->PausedText());
        return;
    }
    m_HeaderLabel->SetText(prof.IsEnabled() ? "CPU profiler enabled"
                                            : "CPU profiler disabled");
}

void CpuProfilerPanel::TogglePause()
{
    if (m_Paused)
    {
        ClearCursor();
    }
    else
    {
        Pause();
    }
}

void CpuProfilerPanel::Pause()
{
    SnapshotHistoryForFreeze();
    m_Paused = true;
    // The rows show the newest frame of the frozen history, the frame that every later read while paused
    // gives; the rows of the last live refresh can be up to seven frames older.
    m_CursorDirty = true;
    Profiling::CpuProfiler::Get().SetEnabled(false);
    UpdateHeaderLabel();
}

void CpuProfilerPanel::AttachChartScrubHandlers()
{
    if (!m_Chart)
        return;
    m_Chart->RegisterEventHandler(kEventMouseDown, [this](UIEvent& e) { OnChartMouseDown(e); });
    m_SlowFrameStrip->RegisterEventHandler(kEventMouseDown, [this](UIEvent& e) { OnChartMouseDown(e); });
    m_Chart->RegisterEventHandler(kEventMouseMove, [this](UIEvent& e) {
        if (!m_Scrubbing || !m_Chart)
            return;
        const float localX = e.X - m_Chart->GetLayoutX();
        OnChartClicked(localX, m_Chart->GetLayoutWidth());
        e.Stop();
    });
    m_Chart->RegisterEventHandler(kEventMouseUp, [this](UIEvent& e) {
        if (!m_Scrubbing)
            return;
        if (e.Button != 0 && e.Button != 1)
            return;
        m_Scrubbing = false;
        e.Stop();
    });
}

void CpuProfilerPanel::OnChartMouseDown(UIEvent& e)
{
    if (e.Button != 0 && e.Button != 1)
        return;

    constexpr float kTolerancePx = 8.0f;
    const auto now = std::chrono::steady_clock::now();
    bool isDouble = false;
    if (m_HasLastChartClick)
    {
        isDouble = ((now - m_LastChartClickTime) < GameEngine::Platform::GetDoubleClickInterval()) &&
                   (std::abs(e.X - m_LastChartClickX) <= kTolerancePx) &&
                   (std::abs(e.Y - m_LastChartClickY) <= kTolerancePx);
    }
    m_LastChartClickTime = now;
    m_LastChartClickX = e.X;
    m_LastChartClickY = e.Y;
    m_HasLastChartClick = true;

    if (isDouble)
    {
        ClearCursor();
        m_HasLastChartClick = false;
        e.Stop();
        return;
    }

    m_Scrubbing = true;
    e.Capture(m_Chart);
    const float localX = e.X - m_Chart->GetLayoutX();
    OnChartClicked(localX, m_Chart->GetLayoutWidth());
    e.Stop();
}

void CpuProfilerPanel::SnapshotHistoryForFreeze()
{
    m_FrozenReading = Profiling::CpuProfiler::Get().SnapshotReading();
    m_FrozenCpuHistory.clear();
    m_FrozenCpuHistory.reserve(m_FrozenReading.frames.size());
    m_FrozenSlowFrames = std::make_unique<Editor::CpuProfileSlowFrames>(m_FrozenReading);
    for (const auto& e : m_FrozenReading.frames)
        m_FrozenCpuHistory.push_back(static_cast<float>(e.totalMs));
    m_SlowFrameMarks = std::make_unique<Editor::SlowFrameMarks>(m_FrozenReading);
    m_SlowFrameStrip->SetMarks(m_SlowFrameMarks.get());
    m_SlowFrameStrip->SetSelectedFrame(ShownFrozenFrame());
    m_SlowFrameNavigator->SetMarks(m_SlowFrameMarks.get());
    m_SlowFrameNavigator->SetFrame(ShownFrozenFrame());
    m_ChartFrozen = true;
}

void CpuProfilerPanel::OnChartClicked(float localX, float chartWidth)
{
    if (chartWidth <= 0.0f)
        return;
    if (!m_Paused)
        Pause();
    const std::size_t n = m_FrozenCpuHistory.size();
    if (n == 0)
        return;
    const float t = Math::Clamp01(localX / chartWidth);
    SelectFrame(static_cast<std::size_t>(t * static_cast<float>(n - 1) + 0.5f));
}

void CpuProfilerPanel::SelectFrame(std::size_t frame)
{
    m_CursorFrame = static_cast<int>(frame);
    m_CursorDirty = true;
    if (m_Chart)
        m_Chart->SetCursorIndex(m_CursorFrame);
    m_SlowFrameStrip->SetSelectedFrame(frame);
    m_SlowFrameNavigator->SetFrame(frame);
    UpdateHeaderLabel();
}

void CpuProfilerPanel::OnChartKeyDown(UIEvent& e)
{
    if (e.Mods != 0)
        return;
    if (e.Key == Input::kKeyCode_Up || e.Key == Input::kKeyCode_Down)
        MoveSelectedRow(e);
    else if (m_Paused && e.Key == Input::kKeyCode_Left)
        m_SlowFrameNavigator->StepBack();
    else if (m_Paused && e.Key == Input::kKeyCode_Right)
        m_SlowFrameNavigator->StepForward();
    else
        return;
    e.Stop();
}

void CpuProfilerPanel::MoveSelectedRow(const UIEvent& e)
{
    UIManager* ui = GetOwnerManager();
    if (!ui || !m_Tree)
        return;
    // The tree view takes a key only while it has the focus, so it has the focus for this one key.
    const std::string focused = ui->GetFocusedElementId();
    ui->FocusElement(m_Tree);
    UIEvent key = e;
    m_Tree->DispatchEvent(key);
    ui->SetFocusById(focused);
}

std::size_t CpuProfilerPanel::ShownFrozenFrame() const
{
    if (m_FrozenReading.frames.empty())
        return 0;
    const std::size_t newest = m_FrozenReading.frames.size() - 1;
    return m_CursorFrame >= 0 ? std::min(static_cast<std::size_t>(m_CursorFrame), newest) : newest;
}

void CpuProfilerPanel::ClearCursor()
{
    m_Paused = false;
    m_CursorFrame = -1;
    m_CursorDirty = true;
    m_ChartFrozen = false;
    m_FrozenCpuHistory.clear();
    m_FrozenReading = {};
    m_FrozenSlowFrames.reset();
    m_SlowFrameStrip->SetMarks(nullptr);
    m_SlowFrameNavigator->SetMarks(nullptr);
    m_SlowFrameMarks.reset();
    if (m_Chart)
        m_Chart->SetCursorIndex(-1);
    UpdateHeaderLabel();
}

void CpuProfilerPanel::OnSortHeaderClicked(SortColumn column)
{
    if (m_SortColumn == column)
    {
        m_SortAscending = !m_SortAscending;
    }
    else
    {
        m_SortColumn = column;
        // Numeric columns default to descending (largest first); name is ascending.
        m_SortAscending = (column == SortColumn::Name);
    }
    UpdateSortHeaderLabels();
    RefreshRows();
}

void CpuProfilerPanel::UpdateSortHeaderLabels()
{
    auto apply = [this](Label* label, const char* base, SortColumn column) {
        if (!label)
            return;
        std::string text = base;
        if (m_SortColumn == column)
            text += m_SortAscending ? "  \xE2\x86\x91" : "  \xE2\x86\x93"; // U+2191 or U+2193: the header's Roboto holds both
        label->SetText(text);
    };
    apply(m_SortNameLabel, "Scope", SortColumn::Name);
    apply(m_SortTotalLabel, "Total", SortColumn::Total);
    apply(m_SortSelfLabel, "Self", SortColumn::Self);
    apply(m_SortCallsLabel, "Calls", SortColumn::Calls);
}

void CpuProfilerPanel::RefreshRows()
{
    if (!m_Tree)
        return;

    // Pull the preorder-flattened call tree. When paused, read from the
    // frame-history snapshot at the current cursor frame (the frozen
    // history is captured at the moment scrubbing starts). Live mode uses
    // CopyFrameTree which reads the profiler's "last completed frame" buffer
    // so rows are never mid-scope.
    if (m_Paused && !m_FrozenReading.frames.empty())
    {
        m_FrameRows = m_FrozenReading.frames[ShownFrozenFrame()].rows;
    }
    else
    {
        Profiling::CpuProfiler::Get().CopyFrameTree(m_FrameRows);
    }

    // Fall back to the flat aggregate when the tree is empty: the completed
    // frame ran its scopes on other threads only, so the main-thread tree has
    // no rows while the aggregate does. Both views describe the same completed
    // frame, so an empty tree is not a "too early" state to wait out.
    m_ShowsFlatSamples = m_FrameRows.empty();
    if (m_ShowsFlatSamples)
        AssignFlatSampleRows(m_FrameRows);

    // When sorting by a non-default column, every row is a top-level row and
    // the sort is global. The default Total/descending sort keeps the call
    // tree; clicking a header switches to a hot-list. A flat sample has no
    // self time, so its Self sort is the Total sort.
    const bool flatSort = m_ShowsFlatSamples || !(m_SortColumn == SortColumn::Total && !m_SortAscending);
    const SortColumn column =
        (m_ShowsFlatSamples && m_SortColumn == SortColumn::Self) ? SortColumn::Total : m_SortColumn;
    m_ScopeTree->Assign(m_FrameRows, flatSort, column, m_SortAscending);
    OpenNewParentRows();
}

void CpuProfilerPanel::OnPostLayout()
{
    if (!m_StyleAttached && !m_StyleLoadScheduled && GetOwnerManager())
    {
        m_StyleLoadScheduled = true;
        PostAction([this]() { LoadAndAttachPanelStyle(); });
    }
}

void CpuProfilerPanel::OnMountVisibilityChanged(bool isVisible)
{
    // CpuProfiler::SetEnabled(true) adds per-scope overhead across the engine.
    // Disable while the panel is hidden; the auto-arm path in Update() turns
    // it back on the next time the panel becomes visible.
    if (!isVisible)
    {
        auto& prof = Profiling::CpuProfiler::Get();
        if (prof.IsEnabled())
            prof.SetEnabled(false);
    }
}

void CpuProfilerPanel::LoadAndAttachPanelStyle()
{
    m_StyleLoadScheduled = false;
    UIManager* ui = GetOwnerManager();
    if (!ui)
        return;
    auto& am = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path styleAssetPath =
        std::filesystem::path("UI") / "panels" / "CpuProfilerPanel.css";
    const GUID styleGuid = am.ResolveAssetGuid(styleAssetPath, GameEngine::kAssetSourceAliasEditor);
    if (styleGuid.IsNull() || m_PanelStyleLoadHandle)
        return;
    m_PanelStyleLoadHandle = std::make_unique<AssetLoadHandle>(
        am.LoadAsset(styleGuid,
                     [this, post = GetPostHandle(), styleGuid](Result<SharedPtr<Asset>, AssetError> r)
                     {
                         if (!r.IsOk() || !r.Value() || r.Value()->GetType() != AssetType::UIStyle)
                         {
                             post.Post([this]() { m_PanelStyleLoadHandle.reset(); });
                             return;
                         }
                         post.Post([this, styleGuid]()
                         {
                             UIManager* ui2 = GetOwnerManager();
                             if (!ui2)
                                 return;
                             auto& am2 = EngineCore::GetInstance().GetAssetManager();
                             auto a2 = am2.GetAsset(styleGuid);
                             if (a2 && a2->GetType() == AssetType::UIStyle)
                             {
                                 (void)ui2->AttachStyleToSubtreeFromAsset(
                                     this, *static_cast<UIStyleAsset*>(a2.get()));
                                 m_StyleAttached = true;
                             }
                         });
                     },
                     AssetLoadPriority::High));
}

} // namespace GameEngine
