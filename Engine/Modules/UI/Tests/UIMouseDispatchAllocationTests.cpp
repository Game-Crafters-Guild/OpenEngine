// The allocation cost of a mouse click, measured rather than argued. The AThreadsFirst tests compare
// a thread's first hover, scroll, key, focus and Update work with the same work on a second manager,
// so a per-thread container on those paths that keeps its memory shows as extra allocations.
//
// THE CONTRACT this inherits: the #1089 transition queue's own test measured
// "zero per-event heap allocation" as the pending vector's CAPACITY holding
// steady across a click soak — that is, steady-state clicking not growing its
// storage. The queue is gone; that guarantee is not, and it is restated here
// against the path that replaced it. "We deleted a vector" is not evidence
// that nothing took its place.
//
// WHAT MEASURES IT. UIManager::OnMouseButton lives in Engine.dll, so the
// count has to include Engine's own allocations. The allocation counter does
// wherever Engine carries the allocation hook (GE_DEBUG_INSTRUMENTATION, and on
// macOS and Linux every configuration, where the replacements coalesce), so this
// suite is not registered where it would read a false zero: Windows Release
// (UI/CMakeLists.txt). The window is ThisThread, so the job system's background
// work cannot be counted as a click's cost.
//
// AnAllocatingHandlerMovesTheCountByExactlyItsOwnAllocations is this file's
// positive control. Every number here is worthless without it: it proves the
// hook can see allocations made on THIS path at all. It must not be deleted,
// and must not be loosened to a bound.
#include <gtest/gtest.h>

#include "UI/Controls/Button.h"
#include "UI/Interaction/InputQueries.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/StatsSnapshot.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "UI/Layout/YogaLayout.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/UIStyle.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>

using namespace GameEngine;

namespace
{

// Button under a 200x40 root, cursor parked over it and hover resolved, so a
// click dispatches through a control that actually acts — the expensive case.
// Layout only, never rendered: this binary configures no shader path resolver,
// and hover is decided by the interactive Update's hit test regardless.
struct ClickFixture
{
    std::unique_ptr<Rendering::IDevice> Dev;
    std::unique_ptr<UIManager> Ui;
    Button* Btn = nullptr;
    int Clicks = 0;

    bool Init()
    {
        Dev = MakeHeadlessDevice();
        if (!Dev)
            return false;
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto btnOwned = std::make_unique<Button>();
        Btn = btnOwned.get();
        Btn->SetId("btn");
        Btn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { ++Clicks; });
        root->AddChild(std::move(btnOwned));

        Ui = std::make_unique<UIManager>(Dev.get());
        Ui->SetRoot(std::move(root));

        const auto css = std::filesystem::temp_directory_path() / "ui_mouse_dispatch_alloc.css";
        {
            std::ofstream f(css);
            f << R"(
#root { display: flex; width: 200px; height: 40px; }
#btn { width: 100px; height: 20px; }
)";
        }
        if (!Ui->AttachStyleFromFile(css.string()))
            return false;

        Ui->Update(0.0f, /*interactive=*/false);
        Ui->OnMouseMove(Btn->GetLayoutX() + 5.0f, Btn->GetLayoutY() + 5.0f);
        Ui->Update(0.0f, /*interactive=*/true);
        return true;
    }

    // One click, dispatched entirely at the callback — no frame in between,
    // which is the shape being measured. Frames do layout and hover work whose
    // cost is not this path's.
    void Click()
    {
        Ui->OnMouseButton(0, true);
        Ui->OnMouseButton(0, false);
    }

    // Enough clicks that any first-use capacity growth (element ids, the
    // thread-local bubble-chain buffer, focus-id storage) has settled outside
    // the measurement window.
    void Warmup(int clicks)
    {
        for (int i = 0; i < clicks; ++i)
            Click();
    }
};

size_t AllocationsOverClicks(ClickFixture& f, int clicks)
{
    const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
    for (int i = 0; i < clicks; ++i)
        f.Click();
    return probe.Count();
}
} // namespace

// THE POSITIVE CONTROL FOR EVERY NUMBER IN THIS FILE.
//
// It clicks the same button twice over, once with a handler that allocates on
// purpose and once without, and demands the DIFFERENCE equal what that handler
// allocated. A difference is the right instrument check because it is
// independent of what dispatch itself costs: it comes out right whether the
// path allocates nothing (as it must) or allocates per click, so a failure here
// means the hook cannot see this path — never merely that the path got dearer.
//
// Without this, "the count did not move" and "the hook was never armed on this
// path" are the same reading, and the second is not hypothetical: a probe in an
// image without the allocation hook cannot see Engine.dll's allocations.
TEST(UIMouseDispatchAllocationTests, AnAllocatingHandlerMovesTheCountByExactlyItsOwnAllocations)
{
    ClickFixture quiet;
    if (!quiet.Init())
        GTEST_SKIP() << "Device init failed";

    constexpr int kClicks = 64;
    quiet.Warmup(16);
    const size_t quietCount = AllocationsOverClicks(quiet, kClicks);
    ASSERT_GT(quiet.Clicks, 0) << "control: the quiet arm must actually be clicking";

    ClickFixture loud;
    if (!loud.Init())
        GTEST_SKIP() << "Device init failed";
    // Exactly one allocation per press, released immediately so nothing
    // accumulates that could be measured instead of the dispatch. A direct call
    // to the replaceable function, because an optimizer may drop a
    // new-expression whose result does not escape, but never a call.
    size_t sink = 0;
    int loudHandlerCalls = 0;
    loud.Btn->RegisterEventHandler(kEventMouseDown,
                                   [&](UIEvent&)
                                   {
                                       void* const memory = ::operator new(sizeof(int));
                                       sink += static_cast<size_t>(++loudHandlerCalls);
                                       ::operator delete(memory);
                                   });
    loud.Warmup(16);
    const int callsBeforeWindow = loudHandlerCalls;
    const size_t loudCount = AllocationsOverClicks(loud, kClicks);

    ASSERT_EQ(loudHandlerCalls - callsBeforeWindow, kClicks)
        << "the allocating handler must fire on every click inside the window, or the difference "
           "below is not measuring what it allocated";
    ASSERT_GT(sink, 0u) << "the allocated value was never read back; the allocation may not be real";

    ASSERT_GE(loudCount, quietCount)
        << "POSITIVE CONTROL FAILED: adding an allocating handler lowered the measured count";
    EXPECT_EQ(loudCount - quietCount, static_cast<size_t>(kClicks))
        << "POSITIVE CONTROL FAILED: " << kClicks
        << " clicks x one allocating handler should move the count by exactly that much (measured "
        << loudCount << " loud vs " << quietCount
        << " quiet); this hook cannot see, or is miscounting, allocations made on the mouse "
           "dispatch path — which voids every number in this file";
}

// THE CONTRACT, stated as what is actually true rather than as a slogan.
//
// A click is not promised to be allocation-free: its operator-new count depends
// on the platform's standard library and on what the dispatch path does today
// (the measured value is recorded below). What the
// #1089 queue test actually pinned was narrower than "zero" — it asserted the
// pending vector's CAPACITY held steady across a 500-click soak, i.e. that
// steady-state clicking does not GROW its storage. That is the guarantee this
// arm inherits, and it is the one that matters: an unbounded per-click cost is
// a leak in slow motion, while a small fixed cost is a constant.
//
// So this asserts flatness, not zero: the allocations charged to the first
// hundred clicks of a soak must equal those charged to the last hundred. A
// per-click container that regrows, a cache that accumulates per event, or a
// string that reallocates as ids lengthen all break this while a bare
// "count > 0" check would not.
//
// The absolute number is recorded rather than asserted, because pinning it
// would fail on any unrelated and legitimate change to the dispatch path
// without indicating a real regression. The ceiling below exists only to catch
// an order-of-magnitude blow-up.
TEST(UIMouseDispatchAllocationTests, SteadyStateClickingDoesNotGrowItsAllocationCost)
{
    ClickFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    constexpr int kWindow = 100;
    constexpr int kMiddle = 300;

    f.Warmup(16);
    const int clicksBeforeFirst = f.Clicks;
    const size_t firstWindow = AllocationsOverClicks(f, kWindow);
    ASSERT_EQ(f.Clicks - clicksBeforeFirst, kWindow)
        << "control: every click in the first window must have landed, or a flat comparison below "
           "would be comparing two runs of nothing";

    // Soak between the windows: whatever grows per click has 300 clicks to do it.
    f.Warmup(kMiddle);

    const int clicksBeforeLast = f.Clicks;
    const size_t lastWindow = AllocationsOverClicks(f, kWindow);
    ASSERT_EQ(f.Clicks - clicksBeforeLast, kWindow)
        << "control: every click in the last window must have landed";

    RecordProperty("AllocationsPerClick", static_cast<int>(firstWindow / kWindow));
    std::cout << "[ MEASURED ] " << (static_cast<double>(firstWindow) / kWindow)
              << " allocations per click at the start of the soak, "
              << (static_cast<double>(lastWindow) / kWindow) << " after " << kMiddle
              << " more clicks" << std::endl;

    EXPECT_EQ(lastWindow, firstWindow)
        << "clicking grew more expensive over a " << kMiddle << "-click soak (" << firstWindow
        << " allocations for the first " << kWindow << " clicks, " << lastWindow
        << " for the last); something on the dispatch path accumulates per event. This is the "
           "guarantee the deleted transition queue's capacity-stability test protected";

    // Order-of-magnitude tripwire only. A click doing tens of allocations is a
    // different design from one doing a handful, and nobody should reach that
    // by accident.
    constexpr size_t kCeilingPerClick = 40;
    EXPECT_LE(firstWindow / kWindow, kCeilingPerClick)
        << "a click now costs " << (firstWindow / kWindow)
        << " allocations, past the " << kCeilingPerClick
        << " ceiling this path was designed under";
}

// The same flatness claim over the shape a user actually produces: clicks
// interleaved with the frames that render them. The frames are inside the
// window on purpose — a transition leaves hover re-evaluation and an :active
// re-cascade for the next frame, and a regression that merely moved a
// per-event allocation from the callback into the frame it schedules would
// otherwise hide.
TEST(UIMouseDispatchAllocationTests, ClickingWithFramesDoesNotGrowItsAllocationCost)
{
    ClickFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    auto clickAndFrame = [&f]()
    {
        f.Click();
        f.Ui->Update(0.0f, /*interactive=*/true);
    };
    auto measure = [&](int n)
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        for (int i = 0; i < n; ++i)
            clickAndFrame();
        return probe.Count();
    };

    for (int i = 0; i < 16; ++i)
        clickAndFrame();

    constexpr int kWindow = 100;
    constexpr int kMiddle = 200;

    const int clicksBeforeFirst = f.Clicks;
    const size_t firstWindow = measure(kWindow);
    ASSERT_EQ(f.Clicks - clicksBeforeFirst, kWindow) << "control: every click must have landed";

    for (int i = 0; i < kMiddle; ++i)
        clickAndFrame();

    const int clicksBeforeLast = f.Clicks;
    const size_t lastWindow = measure(kWindow);
    ASSERT_EQ(f.Clicks - clicksBeforeLast, kWindow) << "control: every click must have landed";

    RecordProperty("AllocationsPerClickWithFrame", static_cast<int>(firstWindow / kWindow));
    std::cout << "[ MEASURED ] " << (static_cast<double>(firstWindow) / kWindow)
              << " allocations per click including its follow-up frame at the start of the soak, "
              << (static_cast<double>(lastWindow) / kWindow) << " after " << kMiddle << " more"
              << std::endl;

    EXPECT_EQ(lastWindow, firstWindow)
        << "a click plus its frame grew more expensive over the soak (" << firstWindow << " then "
        << lastWindow << " per " << kWindow
        << " iterations); the per-event cost may be accumulating in the frame the transition "
           "schedules rather than in the callback";
}

namespace
{

// A leaf under kDepth nested boxes, with a shallow sibling of the chain's head. The
// leaf has kLeafChildren empty children. Init hovers the shallow box, so no hover chain on this
// thread has yet reached the leaf; the hover walk from the root has already seen the whole tree.
struct DeepChainFixture
{
    static constexpr int kDepth = 100;
    static constexpr int kLeafChildren = 80;

    std::unique_ptr<Rendering::IDevice> Dev;
    std::unique_ptr<UIManager> Ui;
    UIElement* Leaf = nullptr;

    bool Init()
    {
        Dev = MakeHeadlessDevice();
        if (!Dev)
            return false;
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto head = std::make_unique<UIElement>();
        head->AddClass("n");
        UIElement* parent = head.get();
        for (int i = 1; i < kDepth; ++i)
        {
            auto box = std::make_unique<UIElement>();
            box->AddClass("n");
            UIElement* next = box.get();
            parent->AddChild(std::move(box));
            parent = next;
        }
        auto leaf = std::make_unique<UIElement>();
        leaf->AddClass("leaf");
        for (int i = 0; i < kLeafChildren; ++i)
        {
            auto child = std::make_unique<UIElement>();
            child->AddClass("c");
            leaf->AddChild(std::move(child));
        }
        Leaf = leaf.get();
        parent->AddChild(std::move(leaf));
        root->AddChild(std::move(head));
        auto shallow = std::make_unique<UIElement>();
        shallow->SetId("shallow");
        root->AddChild(std::move(shallow));

        Ui = std::make_unique<UIManager>(Dev.get());
        Ui->SetRoot(std::move(root));

        // The cascade keeps its own per-thread scratch, so #shallow has as many properties as a
        // hovered .n box, and Init grows that scratch first.
        const auto css = std::filesystem::temp_directory_path() / "ui_mouse_dispatch_deep_chain.css";
        {
            std::ofstream f(css);
            f << R"(
#root { display: flex; width: 200px; height: 40px; }
.n { display: flex; width: 100px; height: 20px; }
.n:hover { background-color: #102030; }
.leaf { display: flex; width: 50px; height: 10px; }
.leaf:hover .c { background-color: #203040; }
.c { width: 0px; height: 0px; }
#shallow { display: flex; width: 100px; height: 20px; background-color: #304050; }
)";
        }
        if (!Ui->AttachStyleFromFile(css.string()))
            return false;

        Ui->Update(0.0f, /*interactive=*/false);
        HoverShallow();
        HoverShallow();
        return true;
    }

    void HoverShallow()
    {
        Ui->OnMouseMove(150.0f, 5.0f);
        Ui->Update(0.0f, /*interactive=*/true);
    }

    void HoverLeaf()
    {
        Ui->OnMouseMove(5.0f, 5.0f);
        Ui->Update(0.0f, /*interactive=*/true);
    }

    // A scroll and a key press, both delivered to the hovered leaf and bubbled up its chain.
    void ScrollAndKey()
    {
        Ui->OnScroll(0.0f, -1.0f);
        Ui->OnKey(65, 1, 0);
        Ui->OnKey(65, 0, 0);
    }

    // Focuses the leaf, so the next Update builds a :focus-within chain from the leaf to the root.
    void FocusLeaf()
    {
        Ui->FocusElement(Leaf);
        Ui->Update(0.0f, /*interactive=*/true);
    }
};

template <class Step>
size_t AllocationsOver(Step&& step)
{
    const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
    step();
    return probe.Count();
}
} // namespace

// The hover path's scratch (the hover diff's chains and lists, the hover-transition chains, the
// mouse-move bubble chain) comes from a scope and returns at its close; the thread keeps no
// container sized by the deepest chain. Two identical managers take their first deep hover in
// turn. Each one's own state grows the same way, so the counts differ only by what the thread
// kept from the first.
TEST(UIMouseDispatchAllocationTests, AThreadsFirstDeepHoverAllocatesNoMoreThanItsNext)
{
    DeepChainFixture first;
    DeepChainFixture second;
    if (!first.Init() || !second.Init())
        GTEST_SKIP() << "headless device or stylesheet unavailable";

    const size_t firstCount = AllocationsOver([&] { first.HoverLeaf(); });
    const size_t secondCount = AllocationsOver([&] { second.HoverLeaf(); });

    EXPECT_GT(firstCount, 0u) << "control: a first hover on a new manager allocates its own state";
    EXPECT_EQ(firstCount, secondCount)
        << "the first deep hover on this thread allocated more than the same hover on a second manager; "
           "a per-thread container on the hover path grew to the chain";
}

// The same shape for the scroll and key bubble chains, after both managers hover the leaf.
TEST(UIMouseDispatchAllocationTests, AThreadsFirstDeepScrollAndKeyAllocateNoMoreThanItsNext)
{
    DeepChainFixture first;
    DeepChainFixture second;
    if (!first.Init() || !second.Init())
        GTEST_SKIP() << "headless device or stylesheet unavailable";
    first.HoverLeaf();
    second.HoverLeaf();

    const size_t firstCount = AllocationsOver([&] { first.ScrollAndKey(); });
    const size_t secondCount = AllocationsOver([&] { second.ScrollAndKey(); });

    EXPECT_EQ(firstCount, secondCount)
        << "the first deep scroll and key on this thread allocated more than the same events on a second "
           "manager; a per-thread bubble chain grew to the chain";
}

// Each Update builds the :focus-within chain from the focused element to the root in a scope. Two identical
// managers focus their leaf in turn, so the counts differ only by what the thread kept from the first.
TEST(UIMouseDispatchAllocationTests, AThreadsFirstDeepFocusAllocatesNoMoreThanItsNext)
{
    DeepChainFixture first;
    DeepChainFixture second;
    if (!first.Init() || !second.Init())
        GTEST_SKIP() << "headless device or stylesheet unavailable";

    const size_t firstCount = AllocationsOver([&] { first.FocusLeaf(); });
    const size_t secondCount = AllocationsOver([&] { second.FocusLeaf(); });

    EXPECT_GT(firstCount, 0u) << "control: a first focus on a new manager allocates its own state";
    EXPECT_EQ(firstCount, secondCount)
        << "the first deep focus on this thread allocated more than the same focus on a second manager; "
           "a per-thread container on the focus path grew to the chain";
}

namespace
{

// A root with one child that has its own stylesheet. Init updates that shape once, so the cascade's
// per-thread scratch does not grow when AddChildren adds more children of the same shape.
struct LocalSheetRowFixture
{
    // Earlier tests grow a per-thread child stack to less than twice kLeafChildren, so a row this wide
    // still needs one more growth step, whatever the test order.
    static constexpr int kChildren = 2 * DeepChainFixture::kLeafChildren;

    std::unique_ptr<Rendering::IDevice> Dev;
    std::unique_ptr<UIManager> Ui;
    UIElement* Root = nullptr;
    StylesheetHandle LocalSheet;

    bool Init()
    {
        Dev = MakeHeadlessDevice();
        if (!Dev)
            return false;
        UIRegistration::RegisterBuiltInControls();

        Stylesheet sheet;
        if (!UIParsing::CSSParser::ParseStylesFromString(".item { width: 4px; height: 4px; background-color: #405060; }", sheet))
            return false;
        LocalSheet = std::make_shared<Stylesheet>(std::move(sheet));

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        Root = root.get();
        Ui = std::make_unique<UIManager>(Dev.get());
        Ui->SetRoot(std::move(root));
        AddChildren(1);
        return true;
    }

    // Adds count children that each carry the local sheet, so each one gets its own merged sheet set.
    void AddChildren(int count)
    {
        for (int i = 0; i < count; ++i)
        {
            auto child = std::make_unique<UIElement>();
            child->AddClass("item");
            child->AddStylesheet(LocalSheet);
            Root->AddChild(std::move(child));
        }
        Ui->Update(0.0f, /*interactive=*/false);
    }

    // Adds one child that carries count copies of the local sheet, so its one merged set has count sheets.
    void AddChildWithSheets(int count)
    {
        auto child = std::make_unique<UIElement>();
        child->AddClass("item");
        for (int i = 0; i < count; ++i)
            child->AddStylesheet(std::make_shared<Stylesheet>(*LocalSheet));
        Root->AddChild(std::move(child));
        Ui->Update(0.0f, /*interactive=*/false);
    }
};

// Allocations of every thread's scratch that went through a scope that was not the innermost one.
std::uint64_t OutOfOrderScratchAllocations()
{
    std::uint64_t total = 0;
    for (const Memory::StatsEntry& entry : Memory::SnapshotStats())
    {
        if (entry.Kind == Memory::StatsKind::Scratch)
            total += entry.OutOfOrder;
    }
    return total;
}

// Grows Yoga's per-thread flex-line scratch (port patch 0007) at depth 0 without entering
// UIManager::Update, so the test still catches any per-thread table kept on the Update path.
void WarmYogaFlexLineScratch(size_t childCount)
{
    if (!UILayout::YogaAdapter::IsAvailable())
        return;
    const auto root = UILayout::YogaAdapter::CreateNode();
    if (!root)
        return;
    std::vector<UILayout::YogaAdapter::ChildWithOrder> children;
    children.reserve(childCount);
    for (size_t i = 0; i < childCount; ++i)
        children.push_back({UILayout::YogaAdapter::CreateNode(), 0, i});
    UILayout::YogaAdapter::InsertChildrenSortedByOrder(root, children);
    UILayout::YogaAdapter::CalculateLayout(root, 200.0f, 40.0f);
    UILayout::YogaAdapter::InsertChildrenSortedByOrder(root, {});
    for (const auto& child : children)
        UILayout::YogaAdapter::DestroyNode(child.node);
    UILayout::YogaAdapter::DestroyNode(root);
}
} // namespace

// Each Update keeps its sheet-set table and the Yoga build's child stack on one scope. Two identical
// managers add the same row of children with local sheets in turn, so the counts differ only by what the
// thread kept from the first. Pre-warm the two kept per-thread buffers (flatHandles and Yoga flex-line scratch).
TEST(UIMouseDispatchAllocationTests, AThreadsFirstWideLocalSheetRowAllocatesNoMoreThanItsNext)
{
    LocalSheetRowFixture first;
    LocalSheetRowFixture second;
    if (!first.Init() || !second.Init())
        GTEST_SKIP() << "headless device or stylesheet unavailable";
    {
        LocalSheetRowFixture warm;
        if (!warm.Init())
            GTEST_SKIP() << "headless device or stylesheet unavailable";
        warm.AddChildWithSheets(8 * LocalSheetRowFixture::kChildren);
    }
    WarmYogaFlexLineScratch(static_cast<size_t>(LocalSheetRowFixture::kChildren) + 1);
    const std::uint64_t outOfOrderBefore = OutOfOrderScratchAllocations();

    const size_t firstCount = AllocationsOver([&] { first.AddChildren(LocalSheetRowFixture::kChildren); });
    const size_t secondCount = AllocationsOver([&] { second.AddChildren(LocalSheetRowFixture::kChildren); });

    EXPECT_GT(firstCount, 0u) << "control: new children allocate their own state";
    EXPECT_EQ(firstCount, secondCount)
        << "the first wide row on this thread allocated more than the same row on a second manager; "
           "a per-thread table on the Update path grew to the row";
    EXPECT_EQ(OutOfOrderScratchAllocations(), outOfOrderBefore)
        << "an Update table grew while a nested scope was open, so it grew on the heap";
}

// A frame in which nothing changed takes the idle gate. The work before that gate runs on every
// frame, so it must ask for no memory: a per-frame request there is paid by every idle UI.
TEST(UIMouseDispatchAllocationTests, ASteadyUpdateAsksForNoMemory)
{
    ClickFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    for (int i = 0; i < 4; ++i)
        f.Ui->Update(0.0f, /*interactive=*/false);

    constexpr int kFrames = 16;
    size_t count = 0;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        for (int i = 0; i < kFrames; ++i)
            f.Ui->Update(0.0f, /*interactive=*/false);
        count = probe.Count();
    }
    EXPECT_EQ(count, 0u) << "a UI in which nothing changed asked for memory " << count << " times over "
                         << kFrames << " frames";
}

TEST(UIMouseDispatchAllocationTests, WarmTabOrderRebuildAddsNoAllocationRequests)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    UIManager ui(device.get());
    auto root = std::make_unique<UIElement>();
    for (int i = 0; i < 4; ++i)
    {
        auto child = std::make_unique<UIElement>();
        child->SetId("dialogue_button_with_a_long_identifier_" + std::to_string(i));
        child->SetFocusable(true);
        root->AddChild(std::move(child));
    }
    ui.SetRoot(std::move(root));
    auto update = [&](unsigned flags) {
        ui.GetRootElement()->MarkDirty(flags);
        ui.Update(0.0f, false);
    };
    // A dirty child list counts as a structure change, so its frame builds the tab order again.
    update(UIElement::ChildrenDirty);
    update(UIElement::VisualDirty);
    const auto reused = AllocationsOver([&] { update(UIElement::VisualDirty); });

    // Change the order to prove that the measured frame built it.
    const auto& children = ui.GetRootElement()->GetChildren();
    children[1]->SetTabIndex(1);
    children[3]->SetTabIndex(1);
    EXPECT_EQ(AllocationsOver([&] { update(UIElement::ChildrenDirty); }), reused);

    // Equal positive indices precede zero indices and keep their tree order.
    for (int i : {1, 3, 0, 2})
    {
        ui.OnKey(258, 1, 0); // Tab press
        EXPECT_EQ(ui.GetFocusedElementId(), "dialogue_button_with_a_long_identifier_" + std::to_string(i));
    }
}

// A game asks the press query in every frame, so the query allocates nothing: 1,000 queries after a
// warm-up, half on the button and half on the bare root. The positive control of this file shows
// that this thread's count sees the allocations of Engine.dll.
TEST(UIMouseDispatchAllocationTests, AThousandPressQueriesAllocateNothing)
{
    ClickFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    const Mathematics::Vector2 onButton(f.Btn->GetLayoutX() + 5.0f, f.Btn->GetLayoutY() + 5.0f);
    const Mathematics::Vector2 onRoot(f.Btn->GetLayoutX() + f.Btn->GetLayoutWidth() + 20.0f, onButton.y);
    UIElement* receiver = nullptr;
    ASSERT_TRUE(UI::TakesPointerPressAt(*f.Ui, onButton, &receiver)) << "warm-up, and the button takes the press";
    ASSERT_EQ(receiver, f.Btn);
    ASSERT_FALSE(UI::TakesPointerPressAt(*f.Ui, onRoot, &receiver)) << "warm-up, and the bare root takes none";

    constexpr int kQueryPairs = 500;
    int taken = 0;
    const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
    for (int i = 0; i < kQueryPairs; ++i)
    {
        taken += UI::TakesPointerPressAt(*f.Ui, onButton, &receiver) ? 1 : 0;
        taken += UI::TakesPointerPressAt(*f.Ui, onRoot, &receiver) ? 1 : 0;
    }
    const size_t allocations = probe.Count();

    ASSERT_EQ(taken, kQueryPairs) << "control: every query on the button, and none on the root, took the press";
    EXPECT_EQ(allocations, 0u) << 2 * kQueryPairs << " press queries allocated " << allocations << " times";
}
