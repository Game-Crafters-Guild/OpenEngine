// The CPU Profiler panel's call tree over the editor's stylesheets: every row of a frame shows in the panel's
// TreeView, ECS.Systems starts closed and each other parent row starts open, a row keeps its own open state, and
// the selection and the keyboard are the tree view's, so a closed row never holds a selection that it hides. The
// Export button writes the frames that the panel holds at the click to the file that the user picks.

#include "Panels/CpuProfilerPanel.h"

#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "Diagnostics/CpuProfile/CpuProfileExport.h"
#include "FileSystem/FileSystem.h"
#include "InspectorLayoutFixture.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Platform/Shell.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedReadOnlyFile.h"
#include "TestTempDir.h"
#include "UI/Controls/ChartView.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "Rendering/Text/FontAtlas.h"
#include "UI/Controls/TreeView.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIPlatform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using GameEngine::CpuProfilerPanel;
using GameEngine::ScrollView;
using GameEngine::TreeId;
using GameEngine::TreeView;
using GameEngine::UIElement;
using GameEngine::UIManager;
using GameEngine::Profiling::CpuProfiler;
using GameEngine::Profiling::ScopedCpuProfile;
namespace Input = GameEngine::Input;

constexpr std::string_view kFrameScope = "CpuPanelTest.Frame";
constexpr std::string_view kPrepareScope = "CpuPanelTest.Prepare";
constexpr std::string_view kLateScope = "CpuPanelTest.Late";
constexpr std::string_view kWorkerSystem = "CpuPanelTest.WorkerSystem";
constexpr std::string_view kTwoThreadSystem = "CpuPanelTest.TwoThreadSystem";
constexpr std::string_view kOffMainScope = "CpuPanelTest.OffMainScope";
constexpr std::string_view kSystemsScope = GameEngine::Profiling::kEcsSystemsScopeName;
constexpr int kManySystems = 300;
constexpr uint32_t kPanelWidthPx = 900;
constexpr uint32_t kPanelHeightPx = 420;
// A dock narrower than the panel's columns and its longest names.
constexpr uint32_t kNarrowPanelWidthPx = 420;
constexpr float kFrameSeconds = 1.0f / 60.0f;
// The panel reads the profiler on every eighth Update.
constexpr int kUpdatesPerRefresh = 8;
constexpr float kLayoutTolerancePx = 0.5f;
// The widest time a column shows: two digits of milliseconds.
constexpr std::string_view kWidestTime = "00.000 ms";
// A time column may be this much wider than its widest value: whole pixels of layout.
constexpr float kColumnSlackPx = 2.0f;
// The shortest names that tell the default scene's systems apart once cut: two main-thread systems share 19
// characters (CharacterController, CharacterControllerWriteback), and a worker system shares at most 10 with
// another system (NavigationDebugSystem and NavigationMovementSystem); one more character and the ellipsis.
constexpr std::string_view kTellApartMainName = "CharacterControllerW\xE2\x80\xA6";
constexpr std::string_view kTellApartWorkerName = "NavigationD\xE2\x80\xA6";

constexpr std::array<std::string_view, 6> kSheets = {{
    "Assets/UI/theme/tokens.css",
    "Assets/UI/theme/core.css",
    "Assets/UI/theme/widgets.css",
    "Assets/UI/theme/views.css",
    GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/ScrollView.css",
    "Assets/UI/panels/CpuProfilerPanel.css",
}};

// System scope names with storage for the life of the process, as the profiler requires of a scope's name.
const std::vector<std::string>& SystemNames()
{
    static const std::vector<std::string> names = [] {
        std::vector<std::string> made;
        for (int index = 0; index < kManySystems; ++index)
            made.push_back("CpuPanelTest.System" + std::to_string(1000 + index));
        return made;
    }();
    return names;
}

// Busy for at least `duration` on this thread, so a scope around it takes that long.
void SpinFor(std::chrono::microseconds duration)
{
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end)
    {
    }
}

struct FrameShape
{
    int SystemCount = 3;
    int PrepareCalls = 1;
    // The system that runs kSlowSystemTime, so that it sorts first among the systems; -1 for none.
    int SlowSystem = -1;
    // A system that runs on a thread of its own, as a system on a job worker does.
    bool WorkerSystem = false;
    // A top-level scope of a few microseconds, after Late.
    bool ShortScope = false;
    // A system that runs on the main thread and on a worker in the frame, as one name in two waves; the run that
    // the field names takes kSlowSystemTime, so its row sorts first.
    enum class TwoThreads { None, MainSlower, WorkerSlower } TwoThreadSystem = TwoThreads::None;
};

constexpr std::string_view kShortScope = "CpuPanelTest.Short";
// The time of the short scope: under the 0.005 ms that two decimals show as zero.
constexpr std::chrono::microseconds kShortScopeTime{2};

// The time of the slow system of a FrameShape: far more than an empty scope takes.
constexpr std::chrono::microseconds kSlowSystemTime{300};

// One closed frame: Frame { Prepare, ECS.Systems { the shape's systems } }, then Late at the top level.
void RecordFrame(const FrameShape& shape)
{
    CpuProfiler& profiler = CpuProfiler::Get();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
    {
        const ScopedCpuProfile frame(kFrameScope.data());
        for (int call = 0; call < shape.PrepareCalls; ++call)
        {
            const ScopedCpuProfile prepare(kPrepareScope.data());
        }
        const ScopedCpuProfile systems(kSystemsScope.data());
        for (int index = 0; index < shape.SystemCount; ++index)
        {
            const ScopedCpuProfile system(SystemNames()[static_cast<std::size_t>(index)].c_str());
            if (index == shape.SlowSystem)
                SpinFor(kSlowSystemTime);
        }
        if (shape.TwoThreadSystem != FrameShape::TwoThreads::None)
        {
            const bool workerSlower = shape.TwoThreadSystem == FrameShape::TwoThreads::WorkerSlower;
            {
                const ScopedCpuProfile onMain(kTwoThreadSystem.data(), GameEngine::Profiling::CpuScopeKind::EcsSystem);
                if (!workerSlower)
                    SpinFor(kSlowSystemTime);
            }
            std::thread worker([workerSlower] {
                const ScopedCpuProfile onWorker(kTwoThreadSystem.data(), GameEngine::Profiling::CpuScopeKind::EcsSystem);
                if (workerSlower)
                    SpinFor(kSlowSystemTime);
            });
            worker.join();
        }
        if (shape.WorkerSystem)
        {
            std::thread worker([] {
                const ScopedCpuProfile system(kWorkerSystem.data(), GameEngine::Profiling::CpuScopeKind::EcsSystem);
            });
            worker.join();
        }
    }
    {
        const ScopedCpuProfile late(kLateScope.data());
    }
    if (shape.ShortScope)
    {
        const ScopedCpuProfile shortScope(kShortScope.data());
        SpinFor(kShortScopeTime);
    }
    profiler.BeginFrame();
}

// One closed frame with two parent rows that hold a child of one name: Group.A { Shared { Leaf } } and
// Group.B { Shared { Leaf } }.
void RecordFrameWithRepeatedNames()
{
    CpuProfiler& profiler = CpuProfiler::Get();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
    for (const char* group : {"CpuPanelTest.Group.A", "CpuPanelTest.Group.B"})
    {
        const ScopedCpuProfile groupScope(group);
        const ScopedCpuProfile shared("CpuPanelTest.Shared");
        const ScopedCpuProfile leaf("CpuPanelTest.Leaf");
    }
    profiler.BeginFrame();
}

// One closed frame in which only another thread ran a scope, and not one of an ECS system: the main thread's call
// tree is empty, so the panel shows the flat samples.
void RecordFrameOfAnOffMainScopeOnly()
{
    CpuProfiler& profiler = CpuProfiler::Get();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
    std::thread job([] { const ScopedCpuProfile scope(kOffMainScope.data()); });
    job.join();
    profiler.BeginFrame();
}

struct CpuProfilerPanelFixture : ::testing::Test
{
    // First member: destroyed last, after the UIManager releases its GPU buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    GameEngine::Rendering::IDevice* Device = nullptr;
    std::unique_ptr<UIManager> Ui;
    CpuProfilerPanel* Panel = nullptr;
    TreeView* Tree = nullptr;

    void SetUp() override
    {
        Device = SharedHeadlessDevice();
        if (!Device)
            GTEST_SKIP() << "no Vulkan device";
        GameEngine::EngineCore& engine = GameEngine::EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            GameEngine::ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        CpuProfiler::Get().ClearFrameHistory();

        Ui = std::make_unique<UIManager>(Device);
        Ui->SetLayoutSizeOverride(kPanelWidthPx, kPanelHeightPx);
        std::string diagnostic;
        ASSERT_TRUE(InspectorLayoutTesting::AddEditorSheets(*Ui, kSheets, diagnostic)) << diagnostic;
        auto dockRoot = std::make_unique<UIElement>();
        dockRoot->AddClass("dock-root");
        auto panel = std::make_unique<CpuProfilerPanel>();
        Panel = panel.get();
        dockRoot->AddChild(std::move(panel));
        Ui->SetRoot(std::move(dockRoot));
        Tree = dynamic_cast<TreeView*>(InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-tree"));
        ASSERT_NE(Tree, nullptr) << "the panel shows its rows in no TreeView";
        PumpFrames(3);
    }

    void TearDown() override
    {
        Ui.reset();
        CpuProfiler::Get().SetEnabled(false);
        CpuProfiler::Get().ClearFrameHistory();
    }

    void PumpFrames(int frameCount)
    {
        for (int frame = 0; frame < frameCount; ++frame)
            Ui->Update(kFrameSeconds, /*interactive=*/true);
    }

    // The panel's Update as the editor calls it each frame, until the panel reads the profiler once.
    void RefreshPanel()
    {
        for (int update = 0; update < kUpdatesPerRefresh; ++update)
            Panel->Update();
        PumpFrames(3);
    }

    std::vector<TreeView::DebugBoundRowInfo> Rows() const { return Tree->DebugGetBoundRows(kManySystems + 16); }

    // The first bound row named `label`.
    std::optional<TreeView::DebugBoundRowInfo> FindRow(std::string_view label) const
    {
        const std::vector<TreeView::DebugBoundRowInfo> rows = Rows();
        const auto found =
            std::find_if(rows.begin(), rows.end(), [label](const auto& row) { return row.label == label; });
        if (found == rows.end())
            return std::nullopt;
        return *found;
    }

    TreeId IdOf(std::string_view label) const
    {
        const std::optional<TreeView::DebugBoundRowInfo> row = FindRow(label);
        return row ? row->boundId : 0;
    }

    int CountRows(std::string_view label) const
    {
        const std::vector<TreeView::DebugBoundRowInfo> rows = Rows();
        return static_cast<int>(
            std::count_if(rows.begin(), rows.end(), [label](const auto& row) { return row.label == label; }));
    }

    void ClickAt(float x, float y)
    {
        Ui->OnMouseMove(x, y);
        PumpFrames(1);
        Ui->OnMouseButton(0, true);
        PumpFrames(1);
        Ui->OnMouseButton(0, false);
        PumpFrames(3);
    }

    // A click on the row's name, as a user selects a row.
    void ClickRow(std::string_view label)
    {
        UIElement* row = Tree->FindBoundRow(IdOf(label));
        ASSERT_NE(row, nullptr) << label << " has no row in view";
        ClickAt(row->GetLayoutX() + row->GetLayoutWidth() * 0.5f, row->GetLayoutY() + row->GetLayoutHeight() * 0.5f);
    }

    void ClickCenterOf(const UIElement& element)
    {
        ClickAt(element.GetLayoutX() + element.GetLayoutWidth() * 0.5f,
                element.GetLayoutY() + element.GetLayoutHeight() * 0.5f);
    }

    // The text of one cell of the first row named `label`, or "<no row>".
    std::string CellText(std::string_view label, const char* cellClass) const
    {
        UIElement* row = Tree->FindBoundRow(IdOf(label));
        const auto* cell =
            row ? dynamic_cast<const GameEngine::Label*>(InspectorLayoutTesting::FindByClass(row, cellClass)) : nullptr;
        return cell ? cell->GetText() : std::string("<no row>");
    }

    // Each time and count cell of every row in view ends where its column title in the header ends.
    void ExpectColumnsLineUpWithTheHeader() const
    {
        UIElement* header = InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-list-header");
        ASSERT_NE(header, nullptr);
        const std::vector<TreeView::DebugBoundRowInfo> rows = Rows();
        ASSERT_FALSE(rows.empty());
        for (const char* column : {"cpu-profiler-col-total", "cpu-profiler-col-self", "cpu-profiler-col-count"})
        {
            const UIElement* title = InspectorLayoutTesting::FindByClass(header, column);
            ASSERT_NE(title, nullptr) << column;
            const float titleRight = title->GetLayoutX() + title->GetLayoutWidth();
            for (const TreeView::DebugBoundRowInfo& bound : rows)
            {
                UIElement* row = Tree->FindBoundRow(bound.boundId);
                ASSERT_NE(row, nullptr) << bound.label;
                const UIElement* cell = InspectorLayoutTesting::FindByClass(row, column);
                ASSERT_NE(cell, nullptr) << bound.label << " has no " << column << " cell";
                EXPECT_NEAR(cell->GetLayoutX() + cell->GetLayoutWidth(), titleRight, kLayoutTolerancePx)
                    << bound.label << ": the " << column << " cell does not line up with its header";
            }
        }
    }

    // Whether the selected row in view shows its mark (the row of a worker system).
    bool SelectedRowIsMarked() const
    {
        for (const TreeView::DebugBoundRowInfo& row : Rows())
        {
            UIElement* element = Tree->FindBoundRow(row.boundId);
            if (!element || !element->HasClass("selected"))
                continue;
            const UIElement* mark = InspectorLayoutTesting::FindByClass(element, "cpu-profiler-row-mark");
            return mark && !mark->HasClass("hidden");
        }
        return false;
    }

    // The width of `text` in the font of `element`, in logical px.
    float TextWidth(const UIElement& element, std::string_view text) const
    {
        const GameEngine::ResolvedStyle& style = element.GetResolvedStyle();
        GameEngine::Rendering::Text::FontAtlas* font = Ui->ResolveFontForStyle(style);
        if (!font)
            return 0.0f;
        return font->MeasureText(text, std::max(1.0f, style.Visual.FontSize), style.Visual.LetterSpacing).metrics.width;
    }

    // A click on the row's foldout arrow.
    void ClickArrow(std::string_view label)
    {
        UIElement* row = Tree->FindBoundRow(IdOf(label));
        ASSERT_NE(row, nullptr) << label << " has no row in view";
        UIElement* arrow = InspectorLayoutTesting::FindByClass(row, "tree-foldout");
        ASSERT_NE(arrow, nullptr);
        ClickAt(arrow->GetLayoutX() + arrow->GetLayoutWidth() * 0.5f,
                arrow->GetLayoutY() + arrow->GetLayoutHeight() * 0.5f);
    }

    void PressKey(int key)
    {
        Ui->OnKey(key, Input::kKeyActionPress, 0);
        Ui->OnKey(key, Input::kKeyActionRelease, 0);
        PumpFrames(3);
    }

    std::string SelectedLabel() const
    {
        for (const TreeView::DebugBoundRowInfo& row : Rows())
        {
            const UIElement* element = Tree->FindBoundRow(row.boundId);
            if (element && element->HasClass("selected"))
                return row.label;
        }
        return {};
    }
};

TEST_F(CpuProfilerPanelFixture, TheSystemsRowStartsClosedAndTheRowsAroundItShow)
{
    RecordFrame({.SystemCount = 3});
    RefreshPanel();

    for (std::string_view shown : {kFrameScope, kPrepareScope, kSystemsScope, kLateScope})
        EXPECT_TRUE(FindRow(shown).has_value()) << shown << " has no row";
    EXPECT_FALSE(FindRow(SystemNames()[0]).has_value()) << "a system row shows under the closed ECS.Systems row";
    EXPECT_EQ(Tree->GetLastKnownFlatSize(), 4u);
    EXPECT_FALSE(Tree->IsExpanded(IdOf(kSystemsScope)));
    EXPECT_TRUE(Tree->IsExpanded(IdOf(kFrameScope)));
}

TEST_F(CpuProfilerPanelFixture, TheTimeColumnsOfEachRowLineUpWithTheirHeader)
{
    RecordFrame({.SystemCount = 3});
    RefreshPanel();

    ExpectColumnsLineUpWithTheHeader();
}

// In a narrow dock the ECS.Systems row's note gives way: its cells stay in their columns.
TEST_F(CpuProfilerPanelFixture, TheTimeColumnsLineUpWithTheirHeaderInANarrowDock)
{
    RecordFrame({.SystemCount = 2, .WorkerSystem = true});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    const auto markWidth = [this] {
        UIElement* worker = Tree->FindBoundRow(IdOf(kWorkerSystem));
        const UIElement* mark = worker ? InspectorLayoutTesting::FindByClass(worker, "cpu-profiler-row-mark") : nullptr;
        return mark ? mark->GetLayoutWidth() : -1.0f;
    };
    const float wideMarkWidth = markWidth();
    ASSERT_GT(wideMarkWidth, 0.0f) << "the worker row has no mark";

    Ui->SetLayoutSizeOverride(kNarrowPanelWidthPx, kPanelHeightPx);
    PumpFrames(4);

    ExpectColumnsLineUpWithTheHeader();
    EXPECT_NEAR(markWidth(), wideMarkWidth, kLayoutTolerancePx) << "the worker mark is cut in a narrow dock";
}

// In a narrow dock the names take the width first: each time column is as wide as its widest value, the
// ECS.Systems note moves into its Self tooltip, and a system's name keeps enough characters to tell the default
// scene's systems apart (kTellApartMainName, kTellApartWorkerName).
TEST_F(CpuProfilerPanelFixture, InANarrowDockTheNamesTakeTheWidthFirst)
{
    Ui->SetLayoutSizeOverride(kNarrowPanelWidthPx, kPanelHeightPx);
    RecordFrame({.SystemCount = 2, .WorkerSystem = true});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    RefreshPanel();

    UIElement* systems = Tree->FindBoundRow(IdOf(kSystemsScope));
    ASSERT_NE(systems, nullptr);
    const UIElement* note = InspectorLayoutTesting::FindByClass(systems, "cpu-profiler-row-mark");
    ASSERT_NE(note, nullptr);
    EXPECT_TRUE(note->HasClass("hidden")) << "the ECS.Systems note takes a narrow row's width";
    const UIElement* systemsSelf = InspectorLayoutTesting::FindByClass(systems, "cpu-profiler-col-self");
    ASSERT_NE(systemsSelf, nullptr);
    EXPECT_NE(systemsSelf->GetTooltip().find("scheduler"), std::string::npos) << "the note is not in the Self tooltip";

    const UIElement* total = InspectorLayoutTesting::FindByClass(systems, "cpu-profiler-col-total");
    ASSERT_NE(total, nullptr);
    const float widestValue = TextWidth(*total, kWidestTime);
    RecordProperty("widestTimePx", std::to_string(widestValue));
    RecordProperty("totalColumnPx", std::to_string(total->GetLayoutWidth()));
    EXPECT_GE(total->GetLayoutWidth() + kLayoutTolerancePx, widestValue) << "a time of 00.000 ms does not fit its column";
    EXPECT_LE(total->GetLayoutWidth(), widestValue + kColumnSlackPx) << "a time column is wider than its widest value";
    const auto* callsTitle =
        dynamic_cast<const GameEngine::Label*>(InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-col-count"));
    ASSERT_NE(callsTitle, nullptr);
    EXPECT_GE(callsTitle->GetLayoutWidth() + kLayoutTolerancePx, TextWidth(*callsTitle, "Calls")) << "the Calls title is cut";

    for (const auto& [name, sample] : {std::pair{SystemNames()[0], kTellApartMainName},
                                       std::pair{std::string(kWorkerSystem), kTellApartWorkerName}})
    {
        UIElement* row = Tree->FindBoundRow(IdOf(name));
        ASSERT_NE(row, nullptr) << name;
        const UIElement* title = InspectorLayoutTesting::FindByClass(row, "tree-title");
        ASSERT_NE(title, nullptr);
        const float least = TextWidth(*title, sample);
        RecordProperty(name + ".titlePx", std::to_string(title->GetLayoutWidth()));
        RecordProperty(name + ".leastPx", std::to_string(least));
        EXPECT_GE(title->GetLayoutWidth(), least) << name << ": the name keeps fewer characters than " << sample;
    }
}

// While the rows overflow, the tree's vertical scroll bar takes width from them; the header follows.
TEST_F(CpuProfilerPanelFixture, TheTimeColumnsLineUpWithTheirHeaderWhileTheListScrolls)
{
    RecordFrame({.SystemCount = kManySystems});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    RefreshPanel();
    ASSERT_GT(Tree->GetContentHeight(), Tree->GetViewportHeight()) << "the rows do not overflow; the test is vacuous";

    ExpectColumnsLineUpWithTheHeader();
}

TEST_F(CpuProfilerPanelFixture, EveryRowOfAFrameWithThreeHundredSystemsShowsAndTheLastRowScrollsIntoView)
{
    RecordFrame({.SystemCount = kManySystems});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    ASSERT_TRUE(Tree->IsExpanded(IdOf(kSystemsScope)));

    EXPECT_EQ(Tree->GetLastKnownFlatSize(), static_cast<std::size_t>(kManySystems + 4))
        << "the panel drops rows of an open ECS.Systems row";
    // The tree view's first child is its scroll view.
    ASSERT_FALSE(Tree->GetChildren().empty());
    auto* scroll = dynamic_cast<ScrollView*>(Tree->GetChildren().front().get());
    ASSERT_NE(scroll, nullptr);
    scroll->SetScrollY(scroll->GetContentHeight());
    PumpFrames(4);

    const std::optional<TreeView::DebugBoundRowInfo> late = FindRow(kLateScope);
    ASSERT_TRUE(late.has_value()) << "the last row of the frame does not come into view at the end of the list";
    EXPECT_EQ(late->boundIndex, kManySystems + 3);
    UIElement* lateRow = Tree->FindBoundRow(late->boundId);
    ASSERT_NE(lateRow, nullptr);
    EXPECT_LE(lateRow->GetLayoutY() + lateRow->GetLayoutHeight(),
              scroll->GetLayoutY() + scroll->GetLayoutHeight() + kLayoutTolerancePx)
        << "the last row is below the end of the list";
}

TEST_F(CpuProfilerPanelFixture, ClosingARowKeepsTheOtherRowOfTheSameNameOpen)
{
    RecordFrameWithRepeatedNames();
    RefreshPanel();
    ASSERT_EQ(CountRows("CpuPanelTest.Leaf"), 2);

    ClickArrow("CpuPanelTest.Shared");

    EXPECT_EQ(CountRows("CpuPanelTest.Shared"), 2);
    EXPECT_EQ(CountRows("CpuPanelTest.Leaf"), 1) << "a click on one row's arrow closes every row of its name";
}

TEST_F(CpuProfilerPanelFixture, ClosingTheParentOfTheSelectedRowSelectsTheParentAndDownGoesOnFromThere)
{
    RecordFrame({.SystemCount = 3});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    ClickRow(SystemNames()[1]);
    ASSERT_EQ(SelectedLabel(), SystemNames()[1]);

    ClickArrow(kSystemsScope);

    EXPECT_FALSE(Tree->IsExpanded(IdOf(kSystemsScope)));
    EXPECT_EQ(SelectedLabel(), kSystemsScope) << "the selection stays on a row that the closed parent hides";
    const std::optional<TreeView::DebugBoundRowInfo> systems = FindRow(kSystemsScope);
    ASSERT_TRUE(systems.has_value());
    PressKey(Input::kKeyCode_Down);
    const std::optional<TreeView::DebugBoundRowInfo> next = FindRow(SelectedLabel());
    ASSERT_TRUE(next.has_value()) << "Down selects no row";
    EXPECT_EQ(next->boundIndex, systems->boundIndex + 1) << "Down does not go on from the closed row";
    PressKey(Input::kKeyCode_Up);
    EXPECT_EQ(SelectedLabel(), kSystemsScope);
}

TEST_F(CpuProfilerPanelFixture, LeftOnAChildSelectsItsParentAndRightOpensAClosedRow)
{
    RecordFrame({.SystemCount = 3});
    RefreshPanel();
    ClickRow(kPrepareScope);

    PressKey(Input::kKeyCode_Left);
    EXPECT_EQ(SelectedLabel(), kFrameScope) << "Left on a child row does not select its parent";
    EXPECT_TRUE(Tree->IsExpanded(IdOf(kFrameScope)));

    ClickRow(kSystemsScope);
    PressKey(Input::kKeyCode_Right);
    EXPECT_TRUE(Tree->IsExpanded(IdOf(kSystemsScope))) << "Right does not open a closed row";
    PressKey(Input::kKeyCode_Right);
    const std::optional<TreeView::DebugBoundRowInfo> selected = FindRow(SelectedLabel());
    const std::optional<TreeView::DebugBoundRowInfo> systems = FindRow(kSystemsScope);
    ASSERT_TRUE(selected.has_value());
    ASSERT_TRUE(systems.has_value());
    EXPECT_EQ(selected->depth, systems->depth + 1) << "Right on an open row does not select its child";
}

TEST_F(CpuProfilerPanelFixture, ARowKeepsItsOpenStateAndItsSelectionInTheNextFrame)
{
    RecordFrame({.SystemCount = 3});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    ClickRow(SystemNames()[2]);

    RecordFrame({.SystemCount = 3});
    RefreshPanel();

    EXPECT_TRUE(Tree->IsExpanded(IdOf(kSystemsScope)));
    EXPECT_EQ(SelectedLabel(), SystemNames()[2]);
}
// A frame with another set of rows has other numbers for the rows that stay, too.
TEST_F(CpuProfilerPanelFixture, ARowShowsItsNewNumbersInAFrameWithOtherRows)
{
    RecordFrame({.PrepareCalls = 1});
    RefreshPanel();
    ASSERT_EQ(CellText(kPrepareScope, "cpu-profiler-col-count"), "x1");

    RecordFrame({.PrepareCalls = 3, .ShortScope = true});
    RefreshPanel();
    ASSERT_EQ(CountRows(kShortScope), 1) << "the frame shows the same rows, so this test is vacuous";
    EXPECT_EQ(CellText(kPrepareScope, "cpu-profiler-col-count"), "x3");
}

// The profiler sorts each frame's rows by Total, so a new frame can give every system row another place. The
// list keeps the open row, the scroll offset and the selected row.
TEST_F(CpuProfilerPanelFixture, TheOpenRowTheScrollAndTheSelectionHoldWhenTheNextFrameSortsTheRowsAnotherWay)
{
    RecordFrame({.SystemCount = kManySystems, .SlowSystem = 0});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    ASSERT_FALSE(Tree->GetChildren().empty());
    auto* scroll = dynamic_cast<ScrollView*>(Tree->GetChildren().front().get());
    ASSERT_NE(scroll, nullptr);
    scroll->SetScrollY(scroll->GetContentHeight() * 0.5f);
    PumpFrames(4);
    const std::vector<TreeView::DebugBoundRowInfo> inView = Rows();
    ASSERT_FALSE(inView.empty());
    const TreeView::DebugBoundRowInfo middle = inView[inView.size() / 2];
    ClickRow(middle.label);
    ASSERT_EQ(SelectedLabel(), middle.label);
    const float scrollY = scroll->GetScrollY();

    // The slow system moves from the first system row to the last, so the other system rows move up one row.
    RecordFrame({.SystemCount = kManySystems, .SlowSystem = kManySystems - 1});
    RefreshPanel();

    EXPECT_FLOAT_EQ(scroll->GetScrollY(), scrollY) << "the list jumped when the rows changed their order";
    Tree->ScrollToItem(middle.boundId);
    PumpFrames(4);
    EXPECT_EQ(SelectedLabel(), middle.label) << "the selection left its row when the rows changed their order";
    scroll->SetScrollY(0.0f);
    PumpFrames(4);
    EXPECT_TRUE(Tree->IsExpanded(IdOf(kSystemsScope))) << "ECS.Systems closed when the rows changed their order";
}

// A system that ran on a job worker is a row under ECS.Systems with the worker mark; the ECS.Systems row says at
// rest what its Self holds, and its Self and Total explain themselves on hover.
TEST_F(CpuProfilerPanelFixture, AWorkerSystemShowsTheWorkerMarkAndTheSystemsRowNamesItsWait)
{
    RecordFrame({.SystemCount = 2, .WorkerSystem = true});
    RefreshPanel();
    ClickArrow(kSystemsScope);

    UIElement* worker = Tree->FindBoundRow(IdOf(kWorkerSystem));
    ASSERT_NE(worker, nullptr) << "the system that ran on a job worker has no row under ECS.Systems";
    const auto* workerMark = dynamic_cast<const GameEngine::Label*>(
        InspectorLayoutTesting::FindByClass(worker, "cpu-profiler-row-mark"));
    ASSERT_NE(workerMark, nullptr);
    EXPECT_FALSE(workerMark->HasClass("hidden")) << "the worker row shows no mark";
    EXPECT_EQ(workerMark->GetText(), "in parallel") << "the mark does not say that the row ran beside its parent";
    EXPECT_FALSE(workerMark->GetTooltip().empty()) << "the mark does not say what it means";

    UIElement* mainSystem = Tree->FindBoundRow(IdOf(SystemNames()[0]));
    ASSERT_NE(mainSystem, nullptr);
    const UIElement* mainMark = InspectorLayoutTesting::FindByClass(mainSystem, "cpu-profiler-row-mark");
    ASSERT_NE(mainMark, nullptr);
    EXPECT_TRUE(mainMark->HasClass("hidden")) << "a system that ran on the main thread shows a mark";

    UIElement* systems = Tree->FindBoundRow(IdOf(kSystemsScope));
    ASSERT_NE(systems, nullptr);
    const auto* systemsMark = dynamic_cast<const GameEngine::Label*>(
        InspectorLayoutTesting::FindByClass(systems, "cpu-profiler-row-mark"));
    ASSERT_NE(systemsMark, nullptr);
    EXPECT_FALSE(systemsMark->HasClass("hidden"));
    EXPECT_EQ(systemsMark->GetText(), "Self: scheduler, commands, waits")
        << "ECS.Systems does not say at rest what its Self holds";
    const UIElement* systemsSelf = InspectorLayoutTesting::FindByClass(systems, "cpu-profiler-col-self");
    ASSERT_NE(systemsSelf, nullptr);
    for (const char* part : {"scheduler", "deferred commands", "step hooks", "wait for the job workers"})
        EXPECT_NE(systemsSelf->GetTooltip().find(part), std::string::npos) << "Self's tooltip leaves out " << part;
    UIElement* prepare = Tree->FindBoundRow(IdOf(kPrepareScope));
    ASSERT_NE(prepare, nullptr);
    const UIElement* prepareSelf = InspectorLayoutTesting::FindByClass(prepare, "cpu-profiler-col-self");
    ASSERT_NE(prepareSelf, nullptr);
    EXPECT_TRUE(prepareSelf->GetTooltip().empty()) << "another row's Self has the ECS.Systems tooltip";
}

// A scope of a few microseconds reads its time in milliseconds with three decimals, not as 0.00 ms.
TEST_F(CpuProfilerPanelFixture, AScopeOfAFewMicrosecondsReadsItsTimeWithThreeDecimals)
{
    RecordFrame({.ShortScope = true});
    RefreshPanel();

    UIElement* row = Tree->FindBoundRow(IdOf(kShortScope));
    ASSERT_NE(row, nullptr);
    const auto* total =
        dynamic_cast<const GameEngine::Label*>(InspectorLayoutTesting::FindByClass(row, "cpu-profiler-col-total"));
    ASSERT_NE(total, nullptr);
    const std::string text = total->GetText();
    const std::size_t point = text.find('.');
    ASSERT_NE(point, std::string::npos) << text;
    EXPECT_EQ(text.substr(point + 4), " ms") << text << ": not three decimals";
    EXPECT_GT(std::stod(text), 0.0) << text << ": a scope of a few microseconds reads as zero";
}

// A paused panel shows one frame: the newest frame of the history that the pause froze. Time that passes and a
// sort of the list do not change it.
TEST_F(CpuProfilerPanelFixture, APausedTableKeepsItsFrameWhileTimePassesAndTheListIsSorted)
{
    RecordFrame({.PrepareCalls = 1});
    RefreshPanel();
    ASSERT_EQ(CellText(kPrepareScope, "cpu-profiler-col-count"), "x1");
    // A frame that the panel has not read yet: the pause freezes the history up to it.
    RecordFrame({.PrepareCalls = 2});
    UIElement* pause = InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-btn-pause");
    ASSERT_NE(pause, nullptr);
    ClickCenterOf(*pause);
    Panel->Update();
    PumpFrames(3);
    const std::string paused = CellText(kPrepareScope, "cpu-profiler-col-count");

    for (int update = 0; update < 4 * kUpdatesPerRefresh; ++update)
        Panel->Update();
    PumpFrames(3);
    EXPECT_EQ(CellText(kPrepareScope, "cpu-profiler-col-count"), paused) << "the paused table changed over time";

    UIElement* header = InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-list-header");
    ASSERT_NE(header, nullptr);
    UIElement* totalHeader = InspectorLayoutTesting::FindByClass(header, "cpu-profiler-col-total");
    ASSERT_NE(totalHeader, nullptr);
    ClickCenterOf(*totalHeader);
    EXPECT_EQ(CellText(kPrepareScope, "cpu-profiler-col-count"), paused) << "sorting a paused table showed another frame";
    ClickCenterOf(*totalHeader);
    EXPECT_EQ(CellText(kPrepareScope, "cpu-profiler-col-count"), paused);
    EXPECT_EQ(paused, "x2") << "the paused table does not show the newest frame of its history";
}

// A system that ran on the main thread and on a worker in one frame has two rows; each keeps its own id, so the
// selection stays on the worker row when the two rows change their order.
TEST_F(CpuProfilerPanelFixture, TheWorkerRowOfASystemThatAlsoRanOnTheMainThreadKeepsTheSelection)
{
    using TwoThreads = FrameShape::TwoThreads;
    RecordFrame({.TwoThreadSystem = TwoThreads::MainSlower});
    RefreshPanel();
    ClickArrow(kSystemsScope);
    ASSERT_EQ(CountRows(kTwoThreadSystem), 2);
    ClickRow(kTwoThreadSystem);
    ASSERT_EQ(SelectedLabel(), kTwoThreadSystem);
    ASSERT_FALSE(SelectedRowIsMarked()) << "the main-thread row sorts first, so the click selects it";

    RecordFrame({.TwoThreadSystem = TwoThreads::WorkerSlower});
    RefreshPanel();

    EXPECT_EQ(SelectedLabel(), kTwoThreadSystem);
    EXPECT_FALSE(SelectedRowIsMarked()) << "the selection moved to the worker row when the two rows changed order";
}

// A frame with no call tree shows its flat samples; a scope that ran off the main thread gets the worker mark only
// when it is an ECS system's.
TEST_F(CpuProfilerPanelFixture, AnOffMainScopeThatIsNoSystemHasNoWorkerMarkInTheFlatSamples)
{
    RecordFrameOfAnOffMainScopeOnly();
    RefreshPanel();

    UIElement* row = Tree->FindBoundRow(IdOf(kOffMainScope));
    ASSERT_NE(row, nullptr) << "the flat sample of the frame has no row";
    const UIElement* mark = InspectorLayoutTesting::FindByClass(row, "cpu-profiler-row-mark");
    ASSERT_NE(mark, nullptr);
    EXPECT_TRUE(mark->HasClass("hidden")) << "a scope that is no ECS system shows the worker mark";
}

// A paused panel over the strip of marks, the text and the steps between the slow frames.
struct CpuProfilerSlowFramesFixture : CpuProfilerPanelFixture
{
    GameEngine::ChartView* Chart = nullptr;
    UIElement* Strip = nullptr;

    void SetUp() override
    {
        CpuProfilerPanelFixture::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        Chart = dynamic_cast<GameEngine::ChartView*>(InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-chart"));
        Strip = InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-mark-strip");
        ASSERT_TRUE(Chart && Strip);
        CpuProfiler::Get().SetEnabled(true);
        CpuProfiler::Get().BeginFrame();
        CpuProfiler::Get().ClearFrameHistory();
    }

    static void RecordTotals(const std::vector<double>& totalsMs)
    {
        for (const double totalMs : totalsMs)
        {
            CpuProfiler::Get().PushScope(kFrameScope);
            CpuProfiler::Get().PushScope(kPrepareScope);
            CpuProfiler::Get().PopScope(1.0);
            CpuProfiler::Get().PopScope(totalMs);
            CpuProfiler::Get().BeginFrame();
        }
    }

    void TogglePause() { ClickCenterOf(*InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-btn-pause")); }

    std::string TextOf(const char* className) const
    {
        const auto* label =
            dynamic_cast<const GameEngine::Label*>(InspectorLayoutTesting::FindByClass(Panel, className));
        return label ? label->GetText() : std::string("<no label>");
    }

    std::string HeaderText() const { return TextOf("cpu-profiler-header"); }

    // The x of frame `frame` of `frameCount` on the chart, in window px.
    float FrameX(std::size_t frame, std::size_t frameCount) const
    {
        const float part = static_cast<float>(frame) / static_cast<float>(frameCount - 1);
        return Chart->GetLayoutX() + part * Chart->GetLayoutWidth();
    }

    void ClickStripAt(float x) { ClickAt(x, Strip->GetLayoutY() + 4.0f); }

    void PressKey(int key)
    {
        Ui->OnKey(key, Input::kKeyActionPress, 0);
        PumpFrames(1);
        Ui->OnKey(key, Input::kKeyActionRelease, 0);
        PumpFrames(1);
    }
};

// A full recording draws a frame in less than 2 px: a click beside the middle of a mark still shows the marked frame. A
// click in the strip away from every mark shows the frame under it, as a click on the chart does.
TEST_F(CpuProfilerSlowFramesFixture, AClickNearAMarkShowsItsFrame)
{
    std::vector<double> totals(CpuProfiler::kFrameHistorySize, 7.0);
    totals[150] = 14.0;
    totals[400] = 21.0;
    RecordTotals(totals);
    EXPECT_TRUE(Strip->GetChildren().empty()) << "a live chart has no marks";
    TogglePause();
    ASSERT_EQ(Strip->GetChildren().size(), 2u);
    EXPECT_EQ(HeaderText(), "Paused: 2 slow frames, at least 1.5 times the median of 7.00 ms");
    EXPECT_EQ(TextOf("slow-frame-position"), "2 slow frames");

    for (const float offset : {1.0f, -1.0f, 5.0f})
    {
        ClickStripAt(FrameX(300, totals.size()));
        EXPECT_EQ(HeaderText(), "scrub: 7.00 ms  (frame -299)") << "a click away from the marks";
        ClickStripAt(FrameX(150, totals.size()) + offset);
        EXPECT_EQ(HeaderText(), "scrub: 14.00 ms  (frame -449, slow)") << offset << " px off";
        EXPECT_EQ(TextOf("slow-frame-position"), "slow frame 1 of 2");
    }
    ClickStripAt(FrameX(400, totals.size()) + 1.0f);
    EXPECT_EQ(HeaderText(), "scrub: 21.00 ms  (frame -199, slowest)");

    TogglePause();
    EXPECT_TRUE(Strip->GetChildren().empty()) << "a resumed chart keeps the marks of the pause";
}

// The slowest frame of a smooth recording has a mark, and the text says that no frame is slow.
TEST_F(CpuProfilerSlowFramesFixture, ASlowestFrameThatIsNotSlowHasAMark)
{
    RecordTotals({7.0, 7.0, 7.0, 7.0, 7.0, 7.0, 8.0, 7.0, 7.0, 7.0, 7.0});
    TogglePause();

    ASSERT_EQ(Strip->GetChildren().size(), 1u);
    EXPECT_EQ(HeaderText(), "Paused: no slow frame on the chart, the median is 7.00 ms");
    ClickStripAt(FrameX(6, 11));
    EXPECT_EQ(HeaderText(), "scrub: 8.00 ms  (frame -4, slowest)");
}

// The chart keeps the frames from before a pause and a resume, so their peaks have marks too.
TEST_F(CpuProfilerSlowFramesFixture, AChartWithAPauseInItMarksThePeaksOnBothSides)
{
    RecordTotals({7.0, 70.0, 7.0, 7.0});
    CpuProfiler::Get().SetEnabled(false);
    CpuProfiler::Get().BeginFrame();
    CpuProfiler::Get().SetEnabled(true);
    RecordTotals({7.0, 7.0, 7.0, 14.0, 7.0, 7.0, 7.0});
    TogglePause();

    ASSERT_EQ(Strip->GetChildren().size(), 2u);
    ClickStripAt(FrameX(1, 11));
    EXPECT_EQ(HeaderText(), "scrub: 70.00 ms  (frame -9, slowest)");
    ClickStripAt(FrameX(7, 11));
    EXPECT_EQ(HeaderText(), "scrub: 14.00 ms  (frame -3, slow)");
}

// The arrow buttons and the Left and Right keys reach each slow frame, also one of two neighbors, and stop at both
// ends.
TEST_F(CpuProfilerSlowFramesFixture, TheStepsReachEachSlowFrameAndStopAtBothEnds)
{
    std::vector<double> totals(CpuProfiler::kFrameHistorySize, 7.0);
    totals[200] = 14.0;
    totals[201] = 15.0;
    totals[500] = 21.0;
    RecordTotals(totals);
    TogglePause();
    ASSERT_EQ(Strip->GetChildren().size(), 2u) << "the two neighbors share one mark";
    UIElement* previous = InspectorLayoutTesting::FindByClass(Panel, "slow-frame-previous");
    UIElement* next = InspectorLayoutTesting::FindByClass(Panel, "slow-frame-next");
    ASSERT_TRUE(previous && next);
    EXPECT_FALSE(next->IsEnabled()) << "the panel shows the newest frame";

    ClickCenterOf(*previous);
    EXPECT_EQ(TextOf("slow-frame-position"), "slow frame 3 of 3");
    ClickCenterOf(*previous);
    EXPECT_EQ(HeaderText(), "scrub: 15.00 ms  (frame -398, slow)");
    ClickCenterOf(*previous);
    EXPECT_EQ(HeaderText(), "scrub: 14.00 ms  (frame -399, slow)");
    EXPECT_FALSE(previous->IsEnabled());
    ClickCenterOf(*next);
    EXPECT_EQ(TextOf("slow-frame-position"), "slow frame 2 of 3");

    // A click on a mark gives the chart the keyboard.
    ClickStripAt(FrameX(500, totals.size()));
    PressKey(Input::kKeyCode_Right);
    EXPECT_EQ(TextOf("slow-frame-position"), "slow frame 3 of 3");
    PressKey(Input::kKeyCode_Left);
    PressKey(Input::kKeyCode_Left);
    PressKey(Input::kKeyCode_Left);
    EXPECT_EQ(TextOf("slow-frame-position"), "slow frame 1 of 3");
}

// The first click on a wide mark shows its slowest frame, also when the panel or a key showed another frame of the mark
// before. Only a click after a click on the same mark goes on to the next frame.
TEST_F(CpuProfilerSlowFramesFixture, TheFirstClickOnAWideMarkShowsItsSlowestFrame)
{
    std::vector<double> totals(CpuProfiler::kFrameHistorySize, 7.0);
    totals[597] = 20.0;
    totals[598] = 40.0;
    totals[599] = 30.0;
    RecordTotals(totals);
    TogglePause();
    ASSERT_EQ(Strip->GetChildren().size(), 1u);
    ASSERT_EQ(TextOf("slow-frame-position"), "slow frame 3 of 3") << "the panel shows the newest frame";

    ClickStripAt(FrameX(598, totals.size()));
    EXPECT_EQ(HeaderText(), "scrub: 40.00 ms  (frame -1, slowest)");
    ClickStripAt(FrameX(598, totals.size()));
    EXPECT_EQ(HeaderText(), "scrub: 30.00 ms  (frame -0, slow)");

    PressKey(Input::kKeyCode_Left);
    PressKey(Input::kKeyCode_Left);
    ASSERT_EQ(HeaderText(), "scrub: 20.00 ms  (frame -2, slow)");
    ClickStripAt(FrameX(598, totals.size()));
    EXPECT_EQ(HeaderText(), "scrub: 40.00 ms  (frame -1, slowest)") << "a click after a key is a first click";
}

// A clipboard that keeps the text of a copy.
struct ClipboardPlatform final : GameEngine::UI::IPlatformApi
{
    std::string Text;
    std::string GetClipboardText() const override { return Text; }
    void SetClipboardText(const char* utf8) override { Text = utf8 ? utf8 : ""; }
};

// A user selects a scope and clicks the marks to compare it across the slow frames. The click gives the chart the
// keyboard, and the keys of the list still act on the list.
TEST_F(CpuProfilerSlowFramesFixture, TheKeysOfTheListActOnItAfterAClickOnAMark)
{
    std::vector<double> totals(CpuProfiler::kFrameHistorySize, 7.0);
    totals[150] = 14.0;
    totals[400] = 21.0;
    RecordTotals(totals);
    const int primaryModifier =
        Input::IsPrimaryShortcutModifier(Input::kModControl) ? Input::kModControl : Input::kModSuper;
    ClipboardPlatform clipboard;
    Ui->SetPlatform(&clipboard);
    TogglePause();
    const auto refresh = [this] { Panel->Update(); PumpFrames(2); };
    refresh();
    ClickRow(kFrameScope);
    ASSERT_EQ(SelectedLabel(), kFrameScope);

    ClickStripAt(FrameX(400, totals.size()));
    refresh();
    Ui->OnKey(Input::kKeyCode_C, Input::kKeyActionPress, primaryModifier);
    PumpFrames(1);
    EXPECT_EQ(clipboard.Text, std::string(kFrameScope) + "\t21.000 ms\t20.000 ms\tx1");

    PressKey(Input::kKeyCode_Down);
    EXPECT_EQ(SelectedLabel(), kPrepareScope);
    PressKey(Input::kKeyCode_Up);
    EXPECT_EQ(SelectedLabel(), kFrameScope);
    PressKey(Input::kKeyCode_Left);
    EXPECT_EQ(HeaderText(), "scrub: 14.00 ms  (frame -449, slow)") << "Left still steps after a key of the list";
    Ui->SetPlatform(nullptr);
}

// The pointer near a mark lights the mark that a click there takes, and only that one.
TEST_F(CpuProfilerSlowFramesFixture, ThePointerNearAMarkLightsIt)
{
    std::vector<double> totals(101, 7.0);
    totals[40] = 14.0;
    totals[60] = 21.0;
    RecordTotals(totals);
    TogglePause();
    ASSERT_EQ(Strip->GetChildren().size(), 2u);
    const auto isLit = [this](std::size_t mark)
    { return Strip->GetChildren()[mark]->GetChildren()[0]->HasClass("cpu-profiler-mark-shape-hovered"); };

    Ui->OnMouseMove(FrameX(40, totals.size()) + 6.0f, Strip->GetLayoutY() + 4.0f);
    PumpFrames(2);
    EXPECT_TRUE(isLit(0));
    EXPECT_FALSE(isLit(1));
    Ui->OnMouseMove(FrameX(50, totals.size()), Strip->GetLayoutY() + 4.0f);
    PumpFrames(2);
    EXPECT_FALSE(isLit(0));
    EXPECT_FALSE(isLit(1));
}

// The marks take their places again when the width of the panel changes.
TEST_F(CpuProfilerSlowFramesFixture, AResizeGroupsTheMarksAgain)
{
    std::vector<double> totals(101, 7.0);
    totals[40] = 14.0;
    totals[41] = 21.0;
    RecordTotals(totals);
    TogglePause();
    EXPECT_EQ(Strip->GetChildren().size(), 2u);

    Ui->SetLayoutSizeOverride(kNarrowPanelWidthPx, kPanelHeightPx);
    PumpFrames(4);
    Panel->Update();
    PumpFrames(2);
    ASSERT_EQ(Strip->GetChildren().size(), 1u);
    ClickStripAt(FrameX(40, totals.size()));
    EXPECT_EQ(TextOf("slow-frame-position"), "2 of 2") << "a narrow panel shows the short text";
    ClickStripAt(FrameX(40, totals.size()));
    EXPECT_EQ(TextOf("slow-frame-position"), "1 of 2") << "a second click goes to the next frame of the group";
}

// What the user does in the save dialog of EditorTests: the file that the dialog returns, and what runs while it is open.
struct SaveDialogStep
{
    std::filesystem::path Picked;
    std::function<void()> WhileOpen;
    std::string OfferedName;
};

SaveDialogStep& SaveDialog()
{
    static SaveDialogStep s_Step;
    return s_Step;
}

std::string TextOf(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

struct CpuProfilerExportFixture : CpuProfilerPanelFixture
{
    static constexpr const char* kLateFrameScope = "CpuPanelTest.WhileTheDialogIsOpen";
    static constexpr std::chrono::seconds kWriteTimeLimit{20};

    GameEngine::TestUtils::ScopedTempDir Folder{GameEngine::TestUtils::MakeUniqueTempDirectory("cpu_profile_export")};
    UIElement* Export = nullptr;

    void SetUp() override
    {
        CpuProfilerPanelFixture::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        SaveDialog() = {.Picked = Folder.Path() / "reading.csv"};
        GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
        Panel->SetOnExport([this](CpuProfiler::Reading reading)
                           { GameEngine::Editor::ExportCpuProfile(std::move(reading), Post()); });
        Export = InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-btn-export");
        ASSERT_NE(Export, nullptr);
    }

    void TearDown() override
    {
        SaveDialog() = {};
        CpuProfilerPanelFixture::TearDown();
    }

    // The main window's root, on which the editor posts the notice.
    GameEngine::UI::UiPostHandle Post() const { return Ui->GetRootElement()->GetPostHandle(); }

    // Clicks Export and gives the notice that reports the end of the write, empty when none came in the time limit.
    std::string ExportAndReadTheNotice()
    {
        ClickCenterOf(*Export);
        const auto deadline = std::chrono::steady_clock::now() + kWriteTimeLimit;
        const std::string& notice = GameEngine::Editor::TestStubs::LastSceneViewNotice();
        while (notice.empty() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            PumpFrames(1);
        }
        return notice;
    }

    static void RecordLateFrame()
    {
        CpuProfiler& profiler = CpuProfiler::Get();
        profiler.PushScope(kLateFrameScope);
        profiler.PopScope(1.0);
        profiler.BeginFrame();
    }
};

// The reading is that of the click: a frame that runs while the dialog is open is not in the file. The notice tells the
// user where the file is.
TEST_F(CpuProfilerExportFixture, ExportWritesTheFramesOfTheClickToThePickedFile)
{
    RecordFrame({});
    RefreshPanel();
    SaveDialog().WhileOpen = &RecordLateFrame;

    const std::string notice = ExportAndReadTheNotice();

    EXPECT_NE(notice.find("reading.csv"), std::string::npos) << notice;
    const std::string text = TextOf(Folder.Path() / "reading.csv");
    EXPECT_NE(text.find(kPrepareScope), std::string::npos) << text;
    EXPECT_EQ(text.find(kLateFrameScope), std::string::npos) << text;
    EXPECT_TRUE(SaveDialog().OfferedName.starts_with("cpu-profile-20")) << SaveDialog().OfferedName;
    EXPECT_TRUE(SaveDialog().OfferedName.ends_with(".csv")) << SaveDialog().OfferedName;
}

// A paused panel exports the frames that it shows, also when something else records again behind it.
TEST_F(CpuProfilerExportFixture, APausedPanelExportsItsFrozenFrames)
{
    RecordFrame({});
    RefreshPanel();
    ClickCenterOf(*InspectorLayoutTesting::FindByClass(Panel, "cpu-profiler-btn-pause"));
    CpuProfiler::Get().SetEnabled(true);
    RecordLateFrame();

    ASSERT_FALSE(ExportAndReadTheNotice().empty());

    const std::string text = TextOf(Folder.Path() / "reading.csv");
    EXPECT_NE(text.find(kPrepareScope), std::string::npos) << text;
    EXPECT_EQ(text.find(kLateFrameScope), std::string::npos) << text;
}

TEST_F(CpuProfilerExportFixture, ACanceledExportWritesNothing)
{
    RecordFrame({});
    RefreshPanel();
    SaveDialog() = {};
    GameEngine::Editor::TestStubs::SceneViewNoticeCount() = 0;

    ClickCenterOf(*Export);

    EXPECT_FALSE(SaveDialog().OfferedName.empty()) << "the click opened no dialog";
    // A write runs on a job, so the notice of the next export tells whether the cancel started one.
    SaveDialog() = {.Picked = Folder.Path() / "reading.csv"};
    const std::string notice = ExportAndReadTheNotice();
    EXPECT_NE(notice.find("reading.csv"), std::string::npos) << notice;
    EXPECT_EQ(GameEngine::Editor::TestStubs::SceneViewNoticeCount(), 1u);
}

// F2 exports inside the editor's update, whose scope the dialog holds open for as long as the user takes. That frame
// does not enter the recording, where it would be the slowest frame.
TEST_F(CpuProfilerExportFixture, AFrameThatTheDialogHoldsOpenIsNotRecorded)
{
    RecordFrame({});
    const std::size_t recorded = CpuProfiler::Get().GetFrameHistorySize();
    SaveDialog() = {};
    {
        const ScopedCpuProfile update(kFrameScope.data());
        GameEngine::Editor::ExportCpuProfile(CpuProfiler::Get().SnapshotReading(), Post());
    }
    CpuProfiler::Get().BeginFrame();
    EXPECT_FALSE(SaveDialog().OfferedName.empty()) << "the export opened no dialog";
    EXPECT_EQ(CpuProfiler::Get().GetFrameHistorySize(), recorded);
}

TEST_F(CpuProfilerExportFixture, AnExportThatCannotWriteNamesTheFileAndTheReason)
{
    const std::filesystem::path file = Folder.Path() / "reading.csv";
    std::ofstream(file) << "kept";
    RecordFrame({});
    RefreshPanel();
    {
        const GameEngine::TestUtils::ScopedReadOnlyFile readOnly(file);
        const std::string notice = ExportAndReadTheNotice();
        EXPECT_NE(notice.find("not saved"), std::string::npos) << notice;
        EXPECT_NE(notice.find("reading.csv"), std::string::npos) << notice;
        EXPECT_NE(notice.find("read-only"), std::string::npos) << notice;
    }
    EXPECT_EQ(TextOf(file), "kept");

    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    SaveDialog() = {.Picked = Folder.Path() / "missing" / "reading.csv"};
    const std::string notice = ExportAndReadTheNotice();
    std::error_code noFolder;
    std::filesystem::create_directory(Folder.Path() / "missing" / "folder", noFolder);
    EXPECT_NE(notice.find("missing"), std::string::npos) << notice;
    EXPECT_NE(notice.find(GameEngine::FileSystem::SystemReason(noFolder)), std::string::npos) << notice;
}

// The dialog asks about the replacement of the name that the user typed. An export that adds the extension to that name
// must not replace another file, about which nobody asked.
TEST_F(CpuProfilerExportFixture, ANameWithoutTheCsvExtensionGetsItUnlessThatFileExists)
{
    RecordFrame({});
    RefreshPanel();
    SaveDialog() = {.Picked = Folder.Path() / "frame 16.6ms"};
    ASSERT_FALSE(ExportAndReadTheNotice().empty());
    EXPECT_NE(TextOf(Folder.Path() / "frame 16.6ms.csv").find(kPrepareScope), std::string::npos);

    std::ofstream(Folder.Path() / "hitch.csv") << "kept";
    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    SaveDialog() = {.Picked = Folder.Path() / "hitch"};
    ASSERT_FALSE(ExportAndReadTheNotice().empty());
    EXPECT_EQ(TextOf(Folder.Path() / "hitch.csv"), "kept");
    EXPECT_NE(TextOf(Folder.Path() / "hitch").find(kPrepareScope), std::string::npos);

    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    SaveDialog() = {.Picked = Folder.Path() / "UPPER.CSV"};
    ASSERT_FALSE(ExportAndReadTheNotice().empty());
    EXPECT_FALSE(std::filesystem::exists(Folder.Path() / "UPPER.CSV.csv"));
}

TEST_F(CpuProfilerExportFixture, ExportIsOffUntilAFrameIsRecorded)
{
    Panel->Update();
    EXPECT_FALSE(Export->IsEnabled());
    RecordFrame({});
    Panel->Update();
    EXPECT_TRUE(Export->IsEnabled());
}

} // namespace

namespace GameEngine::Platform
{
// The save dialog of EditorTests, so that no test opens the system's. A step answers one dialog.
std::filesystem::path SaveFile(const std::filesystem::path& initialPath, const char*, const char*)
{
    SaveDialogStep& step = SaveDialog();
    step.OfferedName = initialPath.string();
    if (step.WhileOpen)
        step.WhileOpen();
    return std::exchange(step.Picked, {});
}
} // namespace GameEngine::Platform
