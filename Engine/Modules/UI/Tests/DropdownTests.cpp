
#include <gtest/gtest.h>

#include <memory>

#include "UI/Controls/Dropdown.h"
#include "UI/Controls/EnumField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Controls/Scrollbar.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/Internal/DropdownAccess.h"
#include "UI/Internal/LayoutAccess.h"

#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "IsolatedUIFixture.h"
#include "TestTempDir.h"
#include "UIRgTestHarness.h"

#include "Assets/AssetManager.h"
#include "FileSystem/FileReadQueue.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Rect.h"
#include "UI/ITextMeasurable.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIPrimitive.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

static void SendMouse(UIElement& el, EventId id, float x, float y, int button = 0)
{
    UIEvent e{};
    e.Id = id;
    e.X = x;
    e.Y = y;
    e.Button = button;
    e.Target = &el;
    e.CurrentTarget = &el;
    el.DispatchEvent(e);
}

// Hovers (x, y) past the hover delay; true when the tooltip bubble is placed in the window.
bool HoverShowsTooltip(UITesting::IsolatedUIFixture& fixture, float x, float y)
{
    fixture.Manager().OnMouseMove(x, y);
    for (int frame = 0; frame < 4; ++frame)
        fixture.PumpSeconds(0.3f);
    const UIElement* bubble = fixture.Element("ui-tooltip-wrapper");
    return bubble && bubble->GetLayoutWidth() > 0.0f && bubble->GetLayoutX() >= 0.0f && bubble->GetLayoutY() >= 0.0f;
}

} // namespace

TEST(DropdownTests, UiModeHeaderClickTogglesOpenClass)
{
    Dropdown dd;
    UILayoutAccess::SetLastLayoutRect(dd, 0.0f, 0.0f, 100.0f, 20.0f);
    dd.SetOptionsFromString("One,Two,Three");

    UIElement* header = dd.GetHeaderContainer();
    ASSERT_NE(header, nullptr);
    UILayoutAccess::SetLastLayoutRect(*header, 0.0f, 0.0f, 100.0f, 20.0f);

    EXPECT_FALSE(dd.HasClass("open"));
    SendMouse(*header, kEventMouseDown, 5.0f, 10.0f, 0);
    EXPECT_TRUE(dd.HasClass("open"));
}

TEST(DropdownTests, UiModeAddsOpenClassToItemsContainer)
{
    Dropdown dd;
    UILayoutAccess::SetLastLayoutRect(dd, 0.0f, 0.0f, 100.0f, 20.0f);
    dd.SetOptionsFromString("One,Two");

    UIElement* header = dd.GetHeaderContainer();
    ASSERT_NE(header, nullptr);
    UILayoutAccess::SetLastLayoutRect(*header, 0.0f, 0.0f, 100.0f, 20.0f);

    UIElement* items = dd.GetItemsContainer();
    ASSERT_NE(items, nullptr);

    EXPECT_FALSE(dd.HasClass("open"));
    EXPECT_FALSE(items->HasClass("open"));

    // First click opens the UI list and should mark both the dropdown and the
    // items container with an "open" class so CSS can target either.
    SendMouse(*header, kEventMouseDown, 5.0f, 10.0f, 0);
    EXPECT_TRUE(dd.HasClass("open"));
    EXPECT_TRUE(items->HasClass("open"));

    // Second click closes again.
    SendMouse(*header, kEventMouseDown, 5.0f, 10.0f, 0);
    EXPECT_FALSE(dd.HasClass("open"));
    EXPECT_FALSE(items->HasClass("open"));
}

TEST(DropdownTests, UiModeItemClickChangesSelection)
{
    Dropdown dd;
    UILayoutAccess::SetLastLayoutRect(dd, 0.0f, 0.0f, 100.0f, 20.0f);
    dd.SetOptionsFromString("One,Two,Three");

    UIElement* header = dd.GetHeaderContainer();
    ASSERT_NE(header, nullptr);
    UILayoutAccess::SetLastLayoutRect(*header, 0.0f, 0.0f, 100.0f, 20.0f);

    // Open the UI menu (builds items and adds "open" class).
    SendMouse(*header, kEventMouseDown, 5.0f, 10.0f, 0);
    EXPECT_TRUE(dd.HasClass("open"));

    UIElement* items = dd.GetItemsContainer();
    ASSERT_NE(items, nullptr);
    const auto& children = DropdownAccess::ItemRows(dd);
    ASSERT_EQ(children.size(), 3u);
    EXPECT_NE(children[0], nullptr);
    EXPECT_TRUE(children[0]->HasClass("selected"));

    UIElement* second = children[1];
    UILayoutAccess::SetLastLayoutRect(*second, 0.0f, 20.0f, 100.0f, 20.0f);

    SendMouse(*second, kEventMouseDown, 10.0f, 25.0f, 0);

    EXPECT_EQ(dd.GetSelectedIndex(), 1);
    EXPECT_EQ(dd.GetSelectedValue(), std::string("Two"));
    EXPECT_FALSE(children[0]->HasClass("selected"));
    EXPECT_TRUE(children[1]->HasClass("selected"));
    EXPECT_FALSE(dd.HasClass("open"));
}

TEST(DropdownTests, NativeModeUsesInvokerAndUpdatesSelection)
{
    Dropdown dd;
    UILayoutAccess::SetLastLayoutRect(dd, 0.0f, 0.0f, 100.0f, 20.0f);
    dd.SetOptionsFromString("Red,Green,Blue");
    dd.SetMode(Dropdown::Mode::Native);

    int invokedCount = 0;
    std::vector<std::string> lastLabels;
    int lastSelected = -1;
    std::function<void(int)> onSelected;

    dd.SetNativeMenuInvoker([&invokedCount,
                             &lastLabels,
                             &lastSelected,
                             &onSelected](Dropdown& dropdown, const std::vector<std::string>& labels, int selected, std::function<void(int)> cb)
                            {
        (void)dropdown;
        invokedCount++;
        lastLabels   = labels;
        lastSelected = selected;
        onSelected   = std::move(cb); });

    UIElement* header = dd.GetHeaderContainer();
    ASSERT_NE(header, nullptr);
    UILayoutAccess::SetLastLayoutRect(*header, 0.0f, 0.0f, 100.0f, 20.0f);

    // Activating the header in native mode should invoke the platform menu callback.
    SendMouse(*header, kEventMouseDown, 5.0f, 10.0f, 0);

    EXPECT_EQ(invokedCount, 1);
    ASSERT_EQ(lastLabels.size(), 3u);
    EXPECT_EQ(lastLabels[0], std::string("Red"));
    EXPECT_EQ(lastLabels[2], std::string("Blue"));
    EXPECT_EQ(lastSelected, dd.GetSelectedIndex());

    ASSERT_TRUE(static_cast<bool>(onSelected));
    onSelected(2); // choose "Blue"

    EXPECT_EQ(dd.GetSelectedIndex(), 2);
    EXPECT_EQ(dd.GetSelectedValue(), std::string("Blue"));
}

TEST(DropdownTests, NativeModeWithoutInvokerFallsBackToUiOpenClass)
{
    Dropdown dd;
    UILayoutAccess::SetLastLayoutRect(dd, 0.0f, 0.0f, 100.0f, 20.0f);
    dd.SetOptionsFromString("One,Two");
    dd.SetMode(Dropdown::Mode::Native);

    // Even in native mode, if no invoker is installed the control should
    // gracefully fall back to UI-mode behavior.
    EXPECT_EQ(dd.GetMode(), Dropdown::Mode::Native);

    UIElement* header = dd.GetHeaderContainer();
    ASSERT_NE(header, nullptr);
    UILayoutAccess::SetLastLayoutRect(*header, 0.0f, 0.0f, 100.0f, 20.0f);

    EXPECT_FALSE(dd.HasClass("open"));
    SendMouse(*header, kEventMouseDown, 5.0f, 10.0f, 0);
    EXPECT_TRUE(dd.HasClass("open"));
}

TEST(DropdownTests, UiModeFocusOutClosesOpenDropdown)
{
    Dropdown dd;
    UILayoutAccess::SetLastLayoutRect(dd, 0.0f, 0.0f, 100.0f, 20.0f);
    dd.SetOptionsFromString("One,Two");

    UIElement* header = dd.GetHeaderContainer();
    ASSERT_NE(header, nullptr);
    UILayoutAccess::SetLastLayoutRect(*header, 0.0f, 0.0f, 100.0f, 20.0f);

    // Open the UI dropdown.
    SendMouse(*header, kEventMouseDown, 5.0f, 10.0f, 0);
    EXPECT_TRUE(dd.HasClass("open"));

    UIElement* items = dd.GetItemsContainer();
    ASSERT_NE(items, nullptr);
    EXPECT_TRUE(items->HasClass("open"));

    // Simulate loss of focus as delivered by UIManager via UI.FocusOut.
    UIEvent e{};
    e.Id = kEventFocusOut;
    e.Target = &dd;
    e.CurrentTarget = &dd;
    dd.DispatchEvent(e);

    EXPECT_FALSE(dd.HasClass("open"));
    EXPECT_FALSE(items->HasClass("open"));
}

TEST(DropdownTests, SetSelectedValueUpdatesIndexAndHeader)
{
    Dropdown dd;
    dd.SetOptionsFromString("One,Two,Three");

    EXPECT_EQ(dd.GetSelectedIndex(), 0);
    EXPECT_EQ(dd.GetSelectedValue(), std::string("One"));

    dd.SetSelectedValue("Three");
    EXPECT_EQ(dd.GetSelectedIndex(), 2);
    EXPECT_EQ(dd.GetSelectedValue(), std::string("Three"));

    Label* header = dd.GetHeaderLabel();
    ASSERT_NE(header, nullptr);
    EXPECT_EQ(header->GetText(), std::string("Three"));
}

TEST(DropdownTests, SetSelectedIndexWithoutNotifyUpdatesStateButFiresNoCallback)
{
    Dropdown dd;
    dd.SetOptionsFromString("One,Two,Three");
    ASSERT_EQ(dd.GetSelectedIndex(), 0);  // SetOptions selects the first option

    // Wire the callback AFTER SetOptions so the initial selection isn't counted.
    int changedCount = 0;
    dd.SetOnValueChanged([&changedCount](const std::string&) { ++changedCount; });

    dd.SetSelectedIndexWithoutNotify(2);
    EXPECT_EQ(dd.GetSelectedIndex(), 2);
    EXPECT_EQ(dd.GetSelectedValue(), std::string("Three"));
    EXPECT_EQ(changedCount, 0);  // suppresses the value-changed callback

    Label* header = dd.GetHeaderLabel();
    ASSERT_NE(header, nullptr);
    EXPECT_EQ(header->GetText(), std::string("Three"));  // header label follows the selection

    // Equality short-circuit: re-selecting the same index is a no-op.
    dd.SetSelectedIndexWithoutNotify(2);
    EXPECT_EQ(dd.GetSelectedIndex(), 2);
    EXPECT_EQ(changedCount, 0);
}

TEST(DropdownTests, UiModePopupFlipsUpwardNearBottomEdge)
{
    auto* dev = SharedHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";

    auto root = std::make_unique<UIElement>();
    auto dropdown = std::make_unique<Dropdown>();
    Dropdown* dd = dropdown.get();
    root->AddChild(std::move(dropdown));

    UIManager ui(dev);
    ui.SetRoot(std::move(root));
    UILayoutAccess::SetLastLayoutRect(*ui.GetRootElement(), 0.0f, 0.0f, 400.0f, 400.0f);

    dd->SetOptionsFromString("One,Two,Three");

    // Header near the bottom edge: the estimated popup height does not fit
    // below, and the space above is larger, so the popup opens upward.
    UILayoutAccess::SetLastLayoutRect(*dd, 10.0f, 370.0f, 100.0f, 20.0f);
    dd->OpenMenuUi();
    EXPECT_TRUE(dd->HasClass("open"));
    EXPECT_TRUE(dd->HasClass("open-upward"));
    dd->CloseMenuUi();

    // Plenty of room below: the popup opens downward again.
    UILayoutAccess::SetLastLayoutRect(*dd, 10.0f, 10.0f, 100.0f, 20.0f);
    dd->OpenMenuUi();
    EXPECT_TRUE(dd->HasClass("open"));
    EXPECT_FALSE(dd->HasClass("open-upward"));
}

TEST(DropdownTests, SetModeSwitchesUiAndNative)
{
    Dropdown dd;

    dd.SetMode(Dropdown::Mode::Ui);
    EXPECT_EQ(dd.GetMode(), Dropdown::Mode::Ui);

    dd.SetMode(Dropdown::Mode::Native);
    EXPECT_EQ(dd.GetMode(), Dropdown::Mode::Native);
}

namespace
{
UIElement* ChildWithClass(const UIElement& parent, const char* className)
{
    for (const auto& child : parent.GetChildren())
    {
        if (child->HasClass(className))
            return child.get();
    }
    return nullptr;
}

bool DrawsTexturedPrimitive(const UIManager& ui, const UIElement& element)
{
    for (uint16_t index = 0;; ++index)
    {
        const UI::UIPrimitive* primitive = ui.PeekPrimitiveForTesting(element, index);
        if (!primitive)
            return false;
        if (UI::GetMode(primitive->ModeAndFlags) == UI::PrimitiveMode::Textured)
            return true;
    }
}
} // namespace

TEST(DropdownTests, HeaderIconPaintsItsImageWithNoInteraction)
{
    // The closed header is the first thing the user sees. Its slot is created,
    // classed and laid out in one go, so it generates primitives exactly once —
    // and on a first-use image that is before the texture exists. The icon
    // therefore depends entirely on the asset load's completion arriving and
    // invalidating the frame: when that callback is not delivered, the slot
    // stays blank until something unrelated (a hover, a popup) redraws it, and
    // nothing in the control asks again.
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    UIRegistration::RegisterBuiltInControls();

    // An asset root of this run's own, so the icon is genuinely first used here
    // (a texture another test already cached would hide the defect) and a second
    // process of the suite cannot remove or rewrite it.
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir assetRoot(TestUtils::MakeUniqueTempDirectory("dropdown_header_icon_paint"));
    const fs::path iconPath = assetRoot.Path() / "probe-icon.svg";
    {
        std::ofstream out(iconPath, std::ios::binary);
        out << R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" )"
            << R"(viewBox="0 0 16 16"><rect x="2" y="2" width="12" height="12" fill="#FFFFFF"/></svg>)";
    }

    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(assetRoot.Path(), &readQueue));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(iconPath));

    auto root = std::make_unique<UIElement>();
    root->SetId("root");
    UIManager ui(device, &assets);
    ui.SetRoot(std::move(root));

    static constexpr const char* kProbeCss = R"CSS(
#root { width: 400px; height: 200px; }
.dropdown-header-icon { width: 16px; height: 16px; }
.dropdown-icon--probe { background-image: url("probe-icon.svg"); }
)CSS";
    Stylesheet sheet{};
    ASSERT_TRUE(UIParsing::CSSParser::ParseStylesFromString(kProbeCss, sheet));
    ui.AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    ui.GetRootElement()->AddChild(std::move(owned));
    dropdown->SetOptions({{"a", "First", {}, "dropdown-icon--probe"}});

    UIElement* icon = ChildWithClass(*dropdown->GetHeaderContainer(), "dropdown-header-icon");
    ASSERT_NE(icon, nullptr);

    // Frames and nothing else: no hover, no popup, no restyle.
    UiRgHarness rg(device);
    // The pool loads and bakes the icon, so a deadline bounds the wait, not a frame count.
    // Update drains the pool's completions before the frame paints. A frame that ends with
    // the asset loaded and nothing in flight is final.
    const GUID iconGuid = assets.GetRegistry().GetAssetGUID(iconPath);
    ASSERT_FALSE(iconGuid.IsNull());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    int frames = 0;
    bool painted = false;
    bool settled = false;
    while (!painted && !settled && std::chrono::steady_clock::now() < deadline)
    {
        ui.Update(0.001f, /*interactive=*/true);
        DriveUiRender(ui, rg);
        ++frames;
        painted = DrawsTexturedPrimitive(ui, *icon);
        settled = assets.GetAsset(iconGuid) && ui.BackgroundImages().PendingCount() == 0;
    }
    ASSERT_TRUE(assets.GetAsset(iconGuid)) << "the icon asset never loaded in 20 s";
    EXPECT_TRUE(painted) << "the header icon never drew its image (" << frames << " frames)";
    EXPECT_EQ(ui.BackgroundImages().PendingCount(), 0u) << "a background image is still in flight";
}

namespace
{
// An inspector row in a 150 px panel at the left of a 400 px window: the field sits in the right-hand
// column, 90 px from the window's left edge. `#tail` sets the room after the panel, so a test can put the
// field near the window's right edge. The list rules are the editor's (theme/widgets.css).
constexpr const char* kPlacementXml =
    R"(<uielement id="root"><uielement id="pane" class="panel"><uielement id="label"/><uielement id="host"/></uielement><uielement id="tail"/></uielement>)";
constexpr const char* kPlacementCss = R"(
#root { width: 400px; height: 300px; flex-direction: row; }
#pane { width: 150px; height: 300px; flex-direction: row; }
#label { width: 90px; }
#host { width: 60px; }
.dropdown { min-width: 60px; }
.dropdown-items { position: absolute; top: 100%; left: 0px; width: 100%; }
.dropdown-items.fit-content { width: auto; min-width: 100%; }
.dropdown-item-fit-content { white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.dropdown-item { margin: 1px 4px; padding: 2px 10px 2px 24px; }
)";
constexpr float kWindowWidth = 400.0f;
constexpr float kPlacementTolerance = 0.5f;
// The list's room ends this far inside the window's edge (DropdownPopupPlacement.cpp).
constexpr float kWindowClearance = 2.0f;

// An auto-width dropdown in #host, opened and laid out.
Dropdown* OpenAutoWidthDropdown(UITesting::IsolatedUIFixture& fixture, const std::vector<std::string>& labels)
{
    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetAutoWidthPopup(true);
    dropdown->SetOptionsFromLabels(labels, 0);
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();
    return dropdown;
}

// The width of a list whose rows each show their whole text: the widest text with the row's padding and margin.
float WidthOfWidestEntry(UITesting::IsolatedUIFixture& fixture, const Dropdown& dropdown)
{
    float widest = 0.0f;
    for (const Label* row : DropdownAccess::ItemRows(dropdown))
    {
        if (!row)
            continue;
        const auto& layout = row->GetResolvedStyle().Layout;
        const float chrome = layout.Padding.Left + layout.Padding.Right + layout.Margin.Left + layout.Margin.Right;
        widest = std::max(widest, fixture.Manager().MeasureTextWidth(*row, row->GetText()) + chrome);
    }
    return widest;
}
} // namespace

// The list is as wide as its widest entry and hangs from its header's left edge, also when that takes it
// past the panel: a list draws over the next panel.
TEST(DropdownTests, AListHangsFromItsHeaderAtTheWidthOfItsWidestEntry)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPlacementXml, kPlacementCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    Dropdown* dropdown = OpenAutoWidthDropdown(fixture, {"Claude (Subscription)", "Claude (API key)", "Codex"});
    const UIElement* list = dropdown->GetItemsContainer();
    const Mathematics::Rect header = dropdown->GetWindowRect();
    const Mathematics::Rect box = list->GetWindowRect();
    const float widest = WidthOfWidestEntry(fixture, *dropdown);
    ASSERT_GT(widest, header.Width) << "the entries need more than the header";
    EXPECT_NEAR(box.X, header.X, kPlacementTolerance) << "the list hangs from the header's left edge";
    EXPECT_NEAR(box.Width, widest, kPlacementTolerance) << "the list is as wide as its widest entry";
}

// A list of entries shorter than the header is as wide as the header, its edges on the header's.
TEST(DropdownTests, AListOfShortEntriesIsAsWideAsItsHeader)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPlacementXml, std::string(kPlacementCss) + "#host { width: 140px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    Dropdown* dropdown = OpenAutoWidthDropdown(fixture, {"A", "B"});
    const Mathematics::Rect header = dropdown->GetWindowRect();
    const Mathematics::Rect box = dropdown->GetItemsContainer()->GetWindowRect();
    ASSERT_LT(WidthOfWidestEntry(fixture, *dropdown), header.Width) << "the entries need less than the header";
    EXPECT_NEAR(box.X, header.X, kPlacementTolerance) << "the list hangs from the header's left edge";
    EXPECT_NEAR(box.Width, header.Width, kPlacementTolerance) << "the list is narrower than its header";
}

// A list that would leave the window from the header's left edge hangs from the header's right edge.
TEST(DropdownTests, AListThatWouldLeaveTheWindowHangsFromTheHeadersRightEdge)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPlacementXml,
                                     std::string(kPlacementCss) +
                                         "#root { justify-content: flex-end; }\n#tail { width: 20px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    Dropdown* dropdown = OpenAutoWidthDropdown(fixture, {"Claude (Subscription)", "Claude (API key)", "Codex"});
    const UIElement* list = dropdown->GetItemsContainer();
    const Mathematics::Rect header = dropdown->GetWindowRect();
    const Mathematics::Rect box = list->GetWindowRect();
    const float widest = WidthOfWidestEntry(fixture, *dropdown);
    ASSERT_GT(header.X + widest, kWindowWidth - kWindowClearance) << "the list does not fit right of the header";
    EXPECT_NEAR(box.Right(), header.Right(), kPlacementTolerance) << "the list hangs from the header's right edge";
    EXPECT_NEAR(box.Width, widest, kPlacementTolerance) << "the list is as wide as its widest entry";
}

// An entry wider than the room on both sides of the header: the list takes the larger room and the entry
// ends in an ellipsis, with the whole text in the row's tooltip.
TEST(DropdownTests, AnEntryWiderThanTheRoomEndsInAnEllipsisWithTheWholeTextInItsTooltip)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPlacementXml, kPlacementCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    Dropdown* dropdown = OpenAutoWidthDropdown(fixture, {"Short", std::string(120, 'W')});
    const UIElement* list = dropdown->GetItemsContainer();
    const Mathematics::Rect header = dropdown->GetWindowRect();
    const Mathematics::Rect box = list->GetWindowRect();
    ASSERT_GT(WidthOfWidestEntry(fixture, *dropdown), kWindowWidth) << "the entry is wider than the window";
    EXPECT_NEAR(box.X, header.X, kPlacementTolerance) << "the room right of the header is the larger";
    EXPECT_NEAR(box.Right(), kWindowWidth - kWindowClearance, kPlacementTolerance) << "the list takes that room";

    const auto& rows = DropdownAccess::ItemRows(*dropdown);
    ASSERT_EQ(rows.size(), 2u);
    const Label* row = rows[1];
    ASSERT_NE(row, nullptr);
    ASSERT_NE(row->GetTextMeasurable(), nullptr);
    EXPECT_TRUE(row->GetTextMeasurable()->WasLastRunEllipsized()) << "the long entry ends in an ellipsis";
    const Mathematics::Rect rowBox = row->GetWindowRect();
    EXPECT_TRUE(HoverShowsTooltip(fixture, rowBox.X + 40.0f, rowBox.Y + rowBox.Height * 0.5f))
        << "the cut entry shows its whole text in a tooltip";
}

// An open list is placed when it opens: while it stays open and nothing changes, a frame lays out nothing.
TEST(DropdownTests, AnOpenListThatStaysOpenLaysOutNothing)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPlacementXml, kPlacementCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    std::vector<std::string> scrollingLabels;
    scrollingLabels.reserve(20u);
    for (int index = 0; index < 20; ++index)
        scrollingLabels.push_back("Entry " + std::to_string(index));

    // A list that fits, a list that cuts an entry horizontally, and a list that scrolls vertically.
    const std::vector<std::vector<std::string>> lists = {{"Claude (Subscription)", "Codex"},
                                                         {"Short", std::string(120, 'W')},
                                                         scrollingLabels};
    for (const std::vector<std::string>& labels : lists)
    {
        Dropdown* dropdown = OpenAutoWidthDropdown(fixture, labels);
        ASSERT_TRUE(dropdown->IsMenuOpen());
        fixture.Manager().SetUpdateProfilingEnabled(true);
        for (int frame = 0; frame < 5; ++frame)
        {
            fixture.StepFrame();
            UIManager::UpdateProfileFrame profile;
            ASSERT_TRUE(fixture.Manager().GetLastUpdateProfileFrame(profile));
            EXPECT_NE(profile.IdleFrame, 0u) << labels[0] << ": frame " << frame << " was not idle (decline "
                                             << profile.IdleDecline << ")";
        }
        fixture.Manager().SetUpdateProfilingEnabled(false);
        dropdown->CloseMenuUi();
        fixture.Element("host")->RemoveChild(dropdown);
        fixture.Settle();
    }
}

TEST(DropdownTests, HeaderIconResolvesItsImageWithNoInteraction)
{
    // The closed header is the first thing the user sees, so the slot must
    // resolve its image from the option's class with no popup ever opened.
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, R"(<uielement id="root"><uielement id="host"/></uielement>)",
        R"(
#root { width: 400px; height: 200px; }
.dropdown-icon--probe { background-image: url("editor:Icons/Probe/first.svg"); }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    UIElement* host = fixture.Element("host");
    ASSERT_NE(host, nullptr);
    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    host->AddChild(std::move(owned));
    dropdown->SetOptions({{"a", "First", {}, "dropdown-icon--probe"}});
    fixture.Settle();

    UIElement* icon = ChildWithClass(*dropdown->GetHeaderContainer(), "dropdown-header-icon");
    ASSERT_NE(icon, nullptr);
    const BackgroundImageSource& source = icon->GetResolvedStyle().Visual.BackgroundImage.Source;
    EXPECT_EQ(source.Kind, BackgroundImageSource::SourceKind::Path);
    EXPECT_EQ(source.Value, "Icons/Probe/first.svg");
    EXPECT_EQ(source.SourceAlias, "editor");
}

TEST(DropdownTests, OptionIconClassReachesHeaderAndRows)
{
    Dropdown dropdown;
    dropdown.SetOptions({{"a", "First", {}, "test-icon-first"},
                         {"b", "Second", {}, "test-icon-second"}});

    UIElement* headerIcon = ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon");
    ASSERT_NE(headerIcon, nullptr);
    EXPECT_TRUE(headerIcon->HasClass("test-icon-first"));
    // The control names a class and nothing else: no image, tint or visibility
    // is decided here, so the stylesheet stays the only authority on appearance.
    EXPECT_FALSE(headerIcon->Style().Get(Style::BackgroundImage).has_value());

    int changes = 0;
    dropdown.SetOnValueChanged([&](const std::string& value) { ++changes; EXPECT_EQ(value, "b"); });
    dropdown.SetSelectedIndex(1);
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(dropdown.GetSelectedValue(), "b");
    EXPECT_EQ(dropdown.GetHeaderLabel()->GetText(), "Second");
    EXPECT_FALSE(headerIcon->HasClass("test-icon-first"));
    EXPECT_TRUE(headerIcon->HasClass("test-icon-second"));

    dropdown.OpenMenuUi();
    EXPECT_EQ(changes, 1) << "Opening the popup must not commit a value";
    const auto& rows = DropdownAccess::ItemRows(dropdown);
    ASSERT_EQ(rows.size(), 2u);
    const char* expected[] = {"test-icon-first", "test-icon-second"};
    const char* text[] = {"First", "Second"};
    for (size_t i = 0; i < rows.size(); ++i)
    {
        UIElement* icon = ChildWithClass(*rows[i], "dropdown-item-icon");
        ASSERT_NE(icon, nullptr) << "row " << i;
        EXPECT_TRUE(icon->HasClass(expected[i]));
        auto* label = dynamic_cast<Label*>(ChildWithClass(*rows[i], "dropdown-item-label"));
        ASSERT_NE(label, nullptr) << "row " << i;
        EXPECT_EQ(label->GetText(), text[i]);
        EXPECT_TRUE(label->GetChildren().empty()) << "option text must stay a measure leaf";
    }
}

TEST(DropdownTests, UnannotatedOptionsCarryNoIconSlot)
{
    Dropdown dropdown;
    dropdown.SetOptionsFromString("One,Two");

    EXPECT_EQ(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon"), nullptr);
    EXPECT_EQ(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-picture"), nullptr);
    dropdown.OpenMenuUi();
    for (const Label* row : DropdownAccess::ItemRows(dropdown))
    {
        EXPECT_EQ(ChildWithClass(*row, "dropdown-item-icon"), nullptr);
        EXPECT_FALSE(row->HasClass("dropdown-item-picture"));
        // Without an icon the row keeps its own text, so it stays the Yoga
        // text-measure leaf it has always been.
        EXPECT_FALSE(row->GetText().empty());
        EXPECT_TRUE(row->GetChildren().empty());
    }
}

TEST(DropdownTests, AnIconBearingPopupFitsItsContent)
{
    // The header sizes the popup, so a column added by the control would come
    // out of the labels and wrap them. Only the icon case is the control's to
    // decide; a caller's own auto-width choice is untouched.
    Dropdown dropdown;
    dropdown.SetOptionsFromString("One,Two");
    EXPECT_FALSE(dropdown.GetItemsContainer()->HasClass("fit-content"));
    EXPECT_FALSE(dropdown.GetAutoWidthPopup());

    dropdown.SetOptions({{"a", "First", {}, "test-icon-first"}});
    EXPECT_TRUE(dropdown.GetItemsContainer()->HasClass("fit-content"));
    EXPECT_FALSE(dropdown.GetAutoWidthPopup());

    dropdown.SetOptions({{"a", "First"}});
    EXPECT_FALSE(dropdown.GetItemsContainer()->HasClass("fit-content"));
}

namespace
{
// The rows of a list that have the one-line class of a list sized to its entries (theme/widgets.css).
size_t CountOneLineRows(const Dropdown& dropdown)
{
    size_t count = 0;
    for (const Label* row : DropdownAccess::ItemRows(dropdown))
    {
        if (row->HasClass("dropdown-item-fit-content"))
            ++count;
    }
    return count;
}
} // namespace

TEST(DropdownTests, ATextRowHasTheOneLineClassOnlyWhileTheListFitsItsEntries)
{
    Dropdown dropdown;
    const UIElement& list = *dropdown.GetItemsContainer();
    dropdown.SetOptionsFromLabels({"One", "Two"});
    EXPECT_EQ(CountOneLineRows(dropdown), 0u);

    dropdown.SetAutoWidthPopup(true);
    EXPECT_EQ(CountOneLineRows(dropdown), 2u);

    // Rows built after the list is sized to its entries have the class too.
    dropdown.SetOptionsFromLabels({"One", "Two", "Three"});
    EXPECT_EQ(CountOneLineRows(dropdown), 3u);

    dropdown.SetAutoWidthPopup(false);
    EXPECT_EQ(CountOneLineRows(dropdown), 0u);

    // An icon row keeps its text in a child that has a one-line rule of its own.
    dropdown.SetOptions({{"a", "First", {}, "test-icon-first"}});
    ASSERT_TRUE(list.HasClass("fit-content"));
    EXPECT_EQ(CountOneLineRows(dropdown), 0u);
}

TEST(DropdownTests, ClearingTheIconsRemovesTheHeaderSlot)
{
    Dropdown dropdown;
    dropdown.SetOptions({{"a", "First", {}, "test-icon-first"}});
    ASSERT_NE(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon"), nullptr);

    // A control whose new options declare nothing gives the column back rather
    // than keeping an empty slot in the header's spacing.
    dropdown.SetOptions({{"a", "First"}});
    EXPECT_EQ(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon"), nullptr);
}

TEST(DropdownTests, PartiallyAnnotatedOptionsKeepTheIconColumn)
{
    Dropdown dropdown;
    dropdown.SetOptions({{"a", "Annotated", {}, "test-icon-first"}, {"b", "Plain", {}}});
    dropdown.OpenMenuUi();

    const auto& rows = DropdownAccess::ItemRows(dropdown);
    ASSERT_EQ(rows.size(), 2u);
    UIElement* plainIcon = ChildWithClass(*rows[1], "dropdown-item-icon");
    ASSERT_NE(plainIcon, nullptr) << "an unannotated row still reserves the column so text aligns";
    EXPECT_EQ(plainIcon->GetClasses().size(), 1u);

    // Selecting the unannotated option clears the header icon's art class.
    UIElement* headerIcon = ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon");
    ASSERT_NE(headerIcon, nullptr);
    EXPECT_TRUE(headerIcon->HasClass("test-icon-first"));
    dropdown.SetSelectedIndex(1);
    EXPECT_FALSE(headerIcon->HasClass("test-icon-first"));
}

TEST(DropdownTests, OptionColorLandsOnTheTextOfAnIconRow)
{
    Dropdown dropdown;
    dropdown.SetOptions({{"a", "Selected", "#ff0000", "test-icon-first"},
                         {"b", "Resting", "#00ff00", "test-icon-second"}});
    dropdown.OpenMenuUi();

    const auto& rows = DropdownAccess::ItemRows(dropdown);
    ASSERT_EQ(rows.size(), 2u);
    // The selected row takes its color from the stylesheet, a resting row from
    // the option — and with an icon the text is a child, not the row itself.
    auto* selectedLabel = dynamic_cast<Label*>(ChildWithClass(*rows[0], "dropdown-item-label"));
    ASSERT_NE(selectedLabel, nullptr);
    EXPECT_FALSE(selectedLabel->Style().Get(Style::Color).has_value());
    auto* restingLabel = dynamic_cast<Label*>(ChildWithClass(*rows[1], "dropdown-item-label"));
    ASSERT_NE(restingLabel, nullptr);
    EXPECT_EQ(restingLabel->Style().Get(Style::Color), 0xff00ff00u);
}

TEST(DropdownTests, EnumEntryIconClassReachesTheDropdown)
{
    enum class Mode { One, Two };
    const EnumEntry<Mode> entries[] = {
        {Mode::One, "One", "test-icon-first"},
        {Mode::Two, "Two", "test-icon-second"},
    };
    EnumField<Mode> field;
    field.SetEntries(entries, Mode::One);

    Dropdown* dropdown = field.GetDropdown();
    ASSERT_NE(dropdown, nullptr);
    UIElement* headerIcon = ChildWithClass(*dropdown->GetHeaderContainer(), "dropdown-header-icon");
    ASSERT_NE(headerIcon, nullptr);
    EXPECT_TRUE(headerIcon->HasClass("test-icon-first"));

    Mode selected = Mode::One;
    field.SetOnValueChanged([&](Mode mode) { selected = mode; });
    dropdown->SetSelectedIndex(1);
    EXPECT_EQ(selected, Mode::Two);
    EXPECT_EQ(dropdown->GetHeaderLabel()->GetText(), "Two");
    EXPECT_TRUE(headerIcon->HasClass("test-icon-second"));
}

TEST(DropdownTests, PictureOptionsShowTheSelectedPictureInTheHeader)
{
    Dropdown dropdown;
    dropdown.SetOptions({{"a", "Vivid", {}, {}, "test-picture-vivid", "Bright stars glow."},
                         {"b", "Plain", {}, {}, "test-picture-plain", {}}});

    // The closed header shows the selected picture in a slot of its own kind,
    // never the icon slot, and names a class and nothing else. The popup rows
    // come from the row layout asset (ShippedDropdownPictureRowTests).
    UIElement* headerPicture = ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-picture");
    ASSERT_NE(headerPicture, nullptr);
    EXPECT_EQ(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon"), nullptr);
    EXPECT_TRUE(headerPicture->HasClass("test-picture-vivid"));
    EXPECT_FALSE(headerPicture->Style().Get(Style::BackgroundImage).has_value());
    EXPECT_TRUE(dropdown.GetItemsContainer()->HasClass("fit-content"));

    dropdown.SetSelectedIndex(1);
    EXPECT_FALSE(headerPicture->HasClass("test-picture-vivid"));
    EXPECT_TRUE(headerPicture->HasClass("test-picture-plain"));
    EXPECT_EQ(dropdown.GetHeaderLabel()->GetText(), "Plain");
}

TEST(DropdownTests, ChangingFromIconsToPicturesReplacesTheHeaderSlot)
{
    Dropdown dropdown;
    dropdown.SetOptions({{"a", "First", {}, "test-icon-first"}});
    ASSERT_NE(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon"), nullptr);

    // Pictures take the leading slot when both are declared: one slot per row.
    dropdown.SetOptions({{"a", "First", {}, "test-icon-first", "test-picture-first"}});
    EXPECT_EQ(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-icon"), nullptr);
    UIElement* headerPicture = ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-picture");
    ASSERT_NE(headerPicture, nullptr);
    EXPECT_TRUE(headerPicture->HasClass("test-picture-first"));
    EXPECT_FALSE(headerPicture->HasClass("test-icon-first"));

    dropdown.SetOptions({{"a", "First"}});
    EXPECT_EQ(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-picture"), nullptr);
    EXPECT_EQ(dropdown.GetHeaderContainer()->GetChildren().size(), 2u) << "a text list keeps its label and chevron only";
}

TEST(DropdownTests, NoSelectionTextNamesTheStateWithoutAnEntry)
{
    // A preset list whose values match no preset reads "Custom" in its field, and
    // the list still offers only the presets: the state is not an entry.
    Dropdown dropdown;
    dropdown.SetOptions({{"vivid", "Vivid", {}, {}, "test-picture-vivid"},
                         {"physical", "Physical", {}, {}, "test-picture-physical"}});
    dropdown.SetNoSelectionText("Custom");
    int changes = 0;
    dropdown.SetOnValueChanged([&changes](const std::string&) { ++changes; });

    dropdown.SetSelectedIndexWithoutNotify(-1);
    EXPECT_EQ(dropdown.GetHeaderLabel()->GetText(), "Custom");
    EXPECT_EQ(ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-picture"), nullptr)
        << "no option is selected, so there is no picture to show";
    dropdown.OpenMenuUi();
    const auto& rows = DropdownAccess::ItemRows(dropdown);
    ASSERT_EQ(rows.size(), 2u);
    for (const Label* row : rows)
        EXPECT_FALSE(row->HasClass("selected"));

    // Picking a preset from the Custom state is a change, and shows its picture.
    dropdown.SetSelectedIndex(0);
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(dropdown.GetHeaderLabel()->GetText(), "Vivid");
    UIElement* headerPicture = ChildWithClass(*dropdown.GetHeaderContainer(), "dropdown-header-picture");
    ASSERT_NE(headerPicture, nullptr);
    EXPECT_TRUE(headerPicture->HasClass("test-picture-vivid"));
}

// An inspector row that re-labels its options when the asset it shows changes
// state rebuilds the entry list and re-selects the value it already holds. That
// must be silent: a notification there is indistinguishable from a user edit, so
// it commits a write, which reloads the asset, which rebuilds the row — the loop
// that killed an editor session before the panel's value sources were reduced to
// one each. The contract is two-sided: the same value never notifies, a changed
// value notifies exactly once.
TEST(DropdownTests, ReSelectingTheSameValueNotifiesNobody)
{
    Dropdown dd;
    dd.SetOptionsFromString("One,Two,Three");
    dd.SetSelectedIndex(1);
    ASSERT_EQ(dd.GetSelectedValue(), std::string("Two"));

    // Wired after the initial selection, as an inspector wires its rows: the
    // build-time selection is not an edit either.
    int changes = 0;
    dd.SetOnValueChanged([&changes](const std::string&) { ++changes; });

    dd.SetSelectedIndex(1);
    EXPECT_EQ(changes, 0);

    // The list rebuilt with the same values and the same selection, which is
    // what a re-labelled row does. (The label-only overloads reselect the first
    // option, so a row that rebuilds has to name the selection it wants.)
    const std::vector<Dropdown::Option> sameOptions = {{"One", "One"}, {"Two", "Two"}, {"Three", "Three"}};
    dd.SetOptions(sameOptions, 1);
    EXPECT_EQ(changes, 0) << "rebuilding the list on the same value is not an edit";

    dd.SetSelectedIndex(2);
    EXPECT_EQ(changes, 1) << "a value the user did change notifies once";
    EXPECT_EQ(dd.GetSelectedValue(), std::string("Three"));
}

TEST(DropdownTests, SetEntriesWithTheValueAlreadySelectedNotifiesNobody)
{
    enum class Usage { Auto, Color, Mask, Packed };
    const EnumEntry<Usage> plain[] = {
        {Usage::Auto, "Auto"},
        {Usage::Color, "Color"},
        {Usage::Mask, "Mask"},
        {Usage::Packed, "Packed data"},
    };
    // The same values, relabelled — the shape an inspector row takes when the
    // asset it describes turns out to carry no authored value of its own.
    const EnumEntry<Usage> relabelled[] = {
        {Usage::Auto, "Not set"},
        {Usage::Color, "Color (sRGB)"},
        {Usage::Mask, "Mask (single channel)"},
        {Usage::Packed, "Packed data (ORM)"},
    };

    EnumField<Usage> field;
    field.SetEntries(plain, Usage::Mask);

    int changes = 0;
    Usage lastSeen = Usage::Auto;
    field.SetOnValueChanged([&](Usage value) { ++changes; lastSeen = value; });

    field.SetEntries(relabelled, Usage::Mask);
    EXPECT_EQ(changes, 0) << "the row was re-labelled, not edited";

    field.SetEntries(relabelled, Usage::Packed);
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(lastSeen, Usage::Packed);
}

// A dropdown inside a popover that sets a z-index above its list's: the open list paints
// over the popover (a nested overlay paints after the overlay that holds it), so a press on
// an item must reach the item, not the popover under it.
TEST(DropdownTests, AnItemOfAListOpenInsideAPopoverTakesThePress)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f,
        R"(<uielement id="root"><uielement id="popover"><uielement id="host"/></uielement></uielement>)",
        R"(
#root { width: 400px; height: 300px; }
#popover { position: absolute; left: 20px; top: 20px; width: 300px; height: 250px; z-index: 10000; }
#host { width: 120px; }
.dropdown-items { position: absolute; top: 100%; left: 0px; width: 100%; z-index: 1000; }
.dropdown-item { height: 20px; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    UIElement* popover = fixture.Element("popover");
    ASSERT_NE(popover, nullptr);
    popover->SetOverlayLayer(OverlayLayer::Dropdown);
    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromString("One,Two,Three");
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();

    const auto& rows = DropdownAccess::ItemRows(*dropdown);
    ASSERT_EQ(rows.size(), 3u);
    const UIElement* second = rows[1];
    const float x = second->GetLayoutX() + second->GetLayoutWidth() * 0.5f;
    const float y = second->GetLayoutY() + second->GetLayoutHeight() * 0.5f;
    ASSERT_GT(second->GetLayoutHeight(), 0.0f);
    ASSERT_TRUE(x > popover->GetLayoutX() && y < popover->GetLayoutY() + popover->GetLayoutHeight())
        << "the item lies over the popover";

    fixture.Manager().OnMouseMove(x, y);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, true);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, false);
    fixture.StepFrame();
    EXPECT_EQ(dropdown->GetSelectedValue(), std::string("Two"));
}

// An open list covers the space under its dropdown, so neither the dropdown nor an item of its list
// brings up the dropdown's tooltip over it; the closed dropdown shows it again.
TEST(DropdownTests, AnOpenListShowsNoTooltipOverIt)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f,
        R"(<uielement id="root"><uielement id="host"/></uielement>)",
        R"(
#root { width: 400px; height: 300px; }
#host { position: absolute; left: 20px; top: 20px; width: 120px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; width: 100%; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown-item { height: 20px; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromString("One,Two,Three");
    dropdown->SetTooltip("The value this dropdown sets.");
    fixture.Settle();

    const float headerX = dropdown->GetLayoutX() + 5.0f;
    const float headerY = dropdown->GetLayoutY() + 5.0f;
    EXPECT_TRUE(HoverShowsTooltip(fixture, headerX, headerY)) << "the closed dropdown shows its tooltip";

    fixture.Manager().OnMouseMove(300.0f, 250.0f);
    fixture.PumpSeconds(0.3f);
    dropdown->OpenMenuUi();
    fixture.Settle();
    const auto& rows = DropdownAccess::ItemRows(*dropdown);
    ASSERT_EQ(rows.size(), 3u);
    const UIElement* second = rows[1];
    ASSERT_GT(second->GetLayoutHeight(), 0.0f);
    EXPECT_FALSE(HoverShowsTooltip(fixture, headerX, headerY)) << "the open dropdown shows its tooltip over its list";
    EXPECT_FALSE(HoverShowsTooltip(fixture, second->GetLayoutX() + 5.0f, second->GetLayoutY() + 5.0f))
        << "an item of the open list shows the dropdown's tooltip";
}

// A list of targets ends in a rule and a row that makes a new one: the row draws the rule, and a pick
// of the action row runs the action with its value, closes the list and leaves the value as it was.
TEST(DropdownTests, AnActionRowRunsItsActionAndNeverBecomesTheValue)
{
    Dropdown dropdown;
    Dropdown::Option make{"new", "New Target"};
    make.action = true;
    make.separatorBefore = true;
    dropdown.SetOptions({{"auto", "Auto"}, {"a", "Target A"}, make}, 1);
    int changes = 0;
    dropdown.SetOnValueChanged([&changes](const std::string&) { ++changes; });
    std::vector<std::string> actions;
    dropdown.SetOnAction([&actions](const std::string& value) { actions.push_back(value); });

    dropdown.OpenMenuUi();
    const auto& children = DropdownAccess::ItemRows(dropdown);
    ASSERT_EQ(children.size(), 3u) << "one row per option: the action row draws its own rule";
    EXPECT_TRUE(children[2]->HasClass("dropdown-item-separated"));
    UIElement& actionRow = *children[2];
    EXPECT_TRUE(actionRow.HasClass("dropdown-item-action"));
    EXPECT_TRUE(children[1]->HasClass("selected")) << "the rule moved the selection mark off its row";

    SendMouse(actionRow, kEventMouseDown, 5.0f, 5.0f, 0);
    EXPECT_EQ(actions, std::vector<std::string>{"new"});
    EXPECT_EQ(changes, 0);
    EXPECT_EQ(dropdown.GetSelectedIndex(), 1);
    EXPECT_EQ(dropdown.GetSelectedValue(), "a");
    EXPECT_FALSE(dropdown.IsMenuOpen());
    EXPECT_FALSE(actionRow.HasClass("selected"));

    // No path makes the action row the value.
    dropdown.SetSelectedIndex(2);
    EXPECT_EQ(dropdown.GetSelectedIndex(), -1);
    EXPECT_EQ(dropdown.GetSelectedValue(), "");
    dropdown.SetSelectedIndexWithoutNotify(2);
    EXPECT_EQ(dropdown.GetSelectedIndex(), -1);
    // An action row's value names no selection: the selection stays as it is.
    dropdown.SetSelectedIndex(1);
    dropdown.SetSelectedValue("new");
    EXPECT_EQ(dropdown.GetSelectedIndex(), 1) << "an action row's value cleared the selection";
}

// The header can say more than the selected row ("Auto: Target A" for the row "Auto"); the rows keep
// their labels, and an empty header text shows the label again.
TEST(DropdownTests, TheHeaderTextTakesThePlaceOfTheSelectedLabelUntilItIsCleared)
{
    Dropdown dropdown;
    dropdown.SetOptions({{"auto", "Auto"}, {"a", "Target A"}}, 0);
    dropdown.SetHeaderText("Auto: Target A");
    EXPECT_EQ(dropdown.GetHeaderLabel()->GetText(), "Auto: Target A");
    EXPECT_EQ(dropdown.GetSelectedLabel(), "Auto");
    dropdown.OpenMenuUi();
    EXPECT_EQ(DropdownAccess::ItemRows(dropdown)[0]->GetText(), "Auto");

    dropdown.SetSelectedIndexWithoutNotify(-1);
    EXPECT_EQ(dropdown.GetHeaderLabel()->GetText(), "Auto: Target A") << "the header text names a state with no row";

    dropdown.SetHeaderText({});
    dropdown.SetSelectedIndexWithoutNotify(1);
    EXPECT_EQ(dropdown.GetHeaderLabel()->GetText(), "Target A");
}

namespace
{

template <typename T>
T* FindDescendantOfType(UIElement& root)
{
    if (auto* matched = dynamic_cast<T*>(&root))
        return matched;
    for (const auto& child : root.GetChildren())
    {
        if (T* found = FindDescendantOfType<T>(*child))
            return found;
    }
    return nullptr;
}

void CollectDropdownItemRows(const UIElement& root, std::vector<const Label*>& outRows)
{
    for (const auto& child : root.GetChildren())
    {
        if (child->HasClass("dropdown-item"))
        {
            if (const auto* row = dynamic_cast<const Label*>(child.get()))
                outRows.push_back(row);
        }
        CollectDropdownItemRows(*child, outRows);
    }
}

std::vector<std::string> NumberedOptionLabels(int count)
{
    std::vector<std::string> labels;
    labels.reserve(static_cast<size_t>(count));
    for (int index = 0; index < count; ++index)
        labels.push_back("Option " + std::to_string(index));
    return labels;
}

void SendKeyDirect(UIElement& element, int key)
{
    UIEvent event{};
    event.Id = kEventKeyDown;
    event.Key = key;
    event.Target = &element;
    event.CurrentTarget = &element;
    element.DispatchEvent(event);
}

void PressKey(UITesting::IsolatedUIFixture& fixture, int key)
{
    constexpr int kKeyActionPress = 1;
    fixture.Manager().OnKey(key, kKeyActionPress, 0);
    fixture.Settle();
}

void ClickHeader(UITesting::IsolatedUIFixture& fixture, const Dropdown& dropdown)
{
    const UIElement* header = dropdown.GetHeaderContainer();
    ASSERT_NE(header, nullptr);
    const Mathematics::Rect box = header->GetWindowRect();
    const float centerX = box.X + box.Width * 0.5f;
    const float centerY = box.Y + box.Height * 0.5f;
    fixture.Manager().OnMouseMove(centerX, centerY);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, true);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, false);
    fixture.Settle();
}

bool RowIsInsideViewport(const UIElement& row, const UIElement& viewport)
{
    constexpr float kViewportTolerancePx = 1.0f;
    const Mathematics::Rect rowBox = row.GetWindowRect();
    const Mathematics::Rect viewBox = viewport.GetWindowRect();
    return rowBox.Height > 0.0f && rowBox.Y >= viewBox.Y - kViewportTolerancePx &&
           rowBox.Bottom() <= viewBox.Bottom() + kViewportTolerancePx;
}

// The rows that show whole inside `viewport`.
int RowsInsideViewport(const std::vector<Label*>& rows, const UIElement& viewport)
{
    return static_cast<int>(std::count_if(rows.begin(), rows.end(),
                                          [&viewport](const Label* row) { return RowIsInsideViewport(*row, viewport); }));
}

constexpr const char* kLongPopupXml =
    R"(<uielement id="root"><uielement id="host"/></uielement>)";
constexpr const char* kLongPopupBaseCss = R"(
#root { width: 400px; height: 300px; position: relative; }
.dropdown { min-width: 140px; position: relative; }
.dropdown-header { height: 24px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; margin-top: 2px; width: 100%; border-width: 1px; overflow: hidden; }
.dropdown.open-upward > .dropdown-items { top: auto; bottom: 100%; margin-top: 0px; margin-bottom: 2px; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown-item { height: 24px; flex-shrink: 0; }
)";

} // namespace

// A long list near the bottom opens upward inside the window, never past the top edge, and scrolls so both ends are reachable.
TEST(DropdownTests, ALongListNearTheBottomOpensUpwardInsideTheWindowAndScrolls)
{
    constexpr int kOptionCount = 20;
    constexpr float kWindowHeight = 300.0f;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) + "#host { position: absolute; left: 20px; top: 210px; width: 160px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    fixture.Settle();

    dropdown->OpenMenuUi();
    fixture.Settle();

    ASSERT_TRUE(dropdown->IsMenuOpen());
    EXPECT_TRUE(dropdown->HasClass("open-upward"));

    UIElement* popup = dropdown->GetItemsContainer();
    ASSERT_NE(popup, nullptr);
    const Mathematics::Rect headerBox = dropdown->GetWindowRect();
    const Mathematics::Rect popupBox = popup->GetWindowRect();
    EXPECT_GE(popupBox.Y, 0.0f) << "the upward popup ran past the window's top edge";
    EXPECT_LE(popupBox.Bottom(), headerBox.Y + kPlacementTolerance);
    EXPECT_LE(popupBox.Bottom(), kWindowHeight);
    EXPECT_LE(popupBox.Height, headerBox.Y);

    ScrollView* scroll = FindDescendantOfType<ScrollView>(*popup);
    ASSERT_NE(scroll, nullptr) << "the popup has no ScrollView to scroll its overflowing list";
    ASSERT_NE(scroll->GetClipViewport(), nullptr);
    EXPECT_GT(scroll->GetContentHeight(), scroll->GetViewportHeight());

    std::vector<const Label*> rows;
    CollectDropdownItemRows(*popup, rows);
    ASSERT_EQ(rows.size(), static_cast<size_t>(kOptionCount));
    EXPECT_TRUE(RowIsInsideViewport(*rows.front(), *scroll->GetClipViewport()))
        << "the first entry must be reachable at the top of the scroll range";

    scroll->SetScrollY(scroll->GetContentHeight());
    fixture.Settle();
    EXPECT_GT(scroll->GetScrollY(), 0.0f);
    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()))
        << "the last entry must be reachable at the bottom of the scroll range";
}

// A long list near the top opens downward inside the window, never past the bottom edge, and scrolls through every entry.
TEST(DropdownTests, ALongListNearTheTopOpensDownwardInsideTheWindowAndScrolls)
{
    constexpr int kOptionCount = 20;
    constexpr float kWindowHeight = 300.0f;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) + "#host { position: absolute; left: 20px; top: 20px; width: 160px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    fixture.Settle();

    dropdown->OpenMenuUi();
    fixture.Settle();

    ASSERT_TRUE(dropdown->IsMenuOpen());
    EXPECT_FALSE(dropdown->HasClass("open-upward"));

    UIElement* popup = dropdown->GetItemsContainer();
    ASSERT_NE(popup, nullptr);
    const Mathematics::Rect headerBox = dropdown->GetWindowRect();
    const Mathematics::Rect popupBox = popup->GetWindowRect();
    EXPECT_GE(popupBox.Y, headerBox.Bottom() - kPlacementTolerance);
    EXPECT_LE(popupBox.Bottom(), kWindowHeight) << "the downward popup ran past the window's bottom edge";

    ScrollView* scroll = FindDescendantOfType<ScrollView>(*popup);
    ASSERT_NE(scroll, nullptr) << "the popup has no ScrollView to scroll its overflowing list";
    ASSERT_NE(scroll->GetClipViewport(), nullptr);
    EXPECT_GT(scroll->GetContentHeight(), scroll->GetViewportHeight());

    std::vector<const Label*> rows;
    CollectDropdownItemRows(*popup, rows);
    ASSERT_EQ(rows.size(), static_cast<size_t>(kOptionCount));
    EXPECT_TRUE(RowIsInsideViewport(*rows.front(), *scroll->GetClipViewport()));

    scroll->SetScrollY(scroll->GetContentHeight());
    fixture.Settle();
    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()));
}

// Arrow, Home, End and Page keys move through an open list and scroll the active row into view; Enter commits and Escape cancels.
TEST(DropdownTests, ArrowKeysNavigateAnOpenListScrollItIntoViewAndCommitOnEnter)
{
    constexpr int kOptionCount = 20;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) + "#host { position: absolute; left: 20px; top: 210px; width: 160px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    int valueChanges = 0;
    dropdown->SetOnValueChanged([&valueChanges](const std::string&) { ++valueChanges; });
    fixture.Settle();

    // Open by clicking the header so keyboard focus and popup state follow the real user path.
    ClickHeader(fixture, *dropdown);
    ASSERT_TRUE(dropdown->IsMenuOpen());

    UIElement* popup = dropdown->GetItemsContainer();
    ASSERT_NE(popup, nullptr);
    ScrollView* scroll = FindDescendantOfType<ScrollView>(*popup);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(scroll->GetClipViewport(), nullptr);
    std::vector<const Label*> rows;
    CollectDropdownItemRows(*popup, rows);
    ASSERT_EQ(rows.size(), static_cast<size_t>(kOptionCount));

    // Step down to the last entry; browsing moves the highlight and scrolls without committing early.
    for (int step = 0; step < kOptionCount - 1; ++step)
        PressKey(fixture, Input::kKeyCode_Down);
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), kOptionCount - 1);
    EXPECT_EQ(valueChanges, 0) << "arrow keys browse the open list without committing each intermediate row";
    EXPECT_GT(scroll->GetScrollY(), 0.0f);
    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()));

    PressKey(fixture, Input::kKeyCode_Enter);
    EXPECT_FALSE(dropdown->IsMenuOpen());
    EXPECT_EQ(dropdown->GetSelectedIndex(), kOptionCount - 1);
    EXPECT_EQ(dropdown->GetSelectedValue(), "Option 19");
    EXPECT_EQ(valueChanges, 1);

    // Re-opening brings the selected last entry into view immediately.
    PressKey(fixture, Input::kKeyCode_Enter);
    ASSERT_TRUE(dropdown->IsMenuOpen());
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), kOptionCount - 1);
    EXPECT_GT(scroll->GetScrollY(), 0.0f);
    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()));

    // Step up back to the first entry and commit with Enter.
    for (int step = 0; step < kOptionCount - 1; ++step)
        PressKey(fixture, Input::kKeyCode_Up);
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), 0);
    EXPECT_FLOAT_EQ(scroll->GetScrollY(), 0.0f);
    EXPECT_TRUE(RowIsInsideViewport(*rows.front(), *scroll->GetClipViewport()));

    PressKey(fixture, Input::kKeyCode_Enter);
    EXPECT_FALSE(dropdown->IsMenuOpen());
    EXPECT_EQ(dropdown->GetSelectedIndex(), 0);
    EXPECT_EQ(dropdown->GetSelectedValue(), "Option 0");
    EXPECT_EQ(valueChanges, 2);

    // End, PageUp, PageDown, Home move within bounds and Escape closes without committing.
    PressKey(fixture, Input::kKeyCode_Space);
    ASSERT_TRUE(dropdown->IsMenuOpen());
    PressKey(fixture, Input::kKeyCode_End);
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), kOptionCount - 1);
    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()));
    PressKey(fixture, Input::kKeyCode_PageUp);
    EXPECT_LT(DropdownAccess::HighlightedIndex(*dropdown), kOptionCount - 1);
    EXPECT_TRUE(RowIsInsideViewport(*rows[static_cast<size_t>(DropdownAccess::HighlightedIndex(*dropdown))],
                                    *scroll->GetClipViewport()))
        << "Page Up from the last row goes to the first row in view";
    PressKey(fixture, Input::kKeyCode_Home);
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), 0);
    EXPECT_FLOAT_EQ(scroll->GetScrollY(), 0.0f);
    PressKey(fixture, Input::kKeyCode_PageDown);
    EXPECT_GT(DropdownAccess::HighlightedIndex(*dropdown), 0);
    PressKey(fixture, Input::kKeyCode_Escape);
    EXPECT_FALSE(dropdown->IsMenuOpen());
    EXPECT_EQ(dropdown->GetSelectedIndex(), 0) << "Escape closes the list without changing the value";
    EXPECT_EQ(valueChanges, 2);
}

// Page Down and Page Up move the highlight by the rows that the list shows whole, less one, so one row of the
// view that the list leaves stays in view.
TEST(DropdownTests, PageKeysMoveByTheRowsInViewLessOne)
{
    constexpr int kOptionCount = 40;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) +
            "#host { position: absolute; left: 20px; top: 20px; width: 160px; }\n"
            ".dropdown-item { margin: 1px 4px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    fixture.Settle();
    ClickHeader(fixture, *dropdown);
    ASSERT_TRUE(dropdown->IsMenuOpen());

    const ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    const UIElement& viewport = *scroll->GetClipViewport();
    const auto& rows = DropdownAccess::ItemRows(*dropdown);

    PressKey(fixture, Input::kKeyCode_Home);
    const int firstPage = RowsInsideViewport(rows, viewport) - 1;
    ASSERT_GT(firstPage, 1) << "the list shows too few rows for a page";
    PressKey(fixture, Input::kKeyCode_PageDown);
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), firstPage) << "Page Down goes to the last row in view";

    const int secondPage = RowsInsideViewport(rows, viewport) - 1;
    PressKey(fixture, Input::kKeyCode_PageDown);
    const int afterSecond = firstPage + secondPage;
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), afterSecond);
    EXPECT_TRUE(RowIsInsideViewport(*rows[static_cast<size_t>(afterSecond)], viewport));

    const int backPage = RowsInsideViewport(rows, viewport) - 1;
    PressKey(fixture, Input::kKeyCode_PageUp);
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), afterSecond - backPage) << "Page Up goes one page back";
}

// After a key moves the highlight away from the row under the pointer, the next pointer motion, one pixel inside that
// same row, puts the highlight back under the pointer.
TEST(DropdownTests, APointerMotionInsideItsRowAfterAKeyTakesTheHighlightBack)
{
    constexpr int kOptionCount = 5;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) + "#host { position: absolute; left: 20px; top: 20px; width: 160px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    fixture.Settle();
    ClickHeader(fixture, *dropdown);
    ASSERT_TRUE(dropdown->IsMenuOpen());

    const auto& rows = DropdownAccess::ItemRows(*dropdown);
    ASSERT_EQ(rows.size(), static_cast<size_t>(kOptionCount));
    const Mathematics::Rect box = rows[1]->GetWindowRect();
    const float x = box.X + 0.5f * box.Width;
    const float y = box.Y + 0.5f * box.Height;
    fixture.Manager().OnMouseMove(x, y);
    fixture.Settle();
    ASSERT_EQ(DropdownAccess::HighlightedIndex(*dropdown), 1) << "the pointer did not take the highlight";

    PressKey(fixture, Input::kKeyCode_Down);
    ASSERT_EQ(DropdownAccess::HighlightedIndex(*dropdown), 2) << "the key did not move the highlight";

    fixture.Manager().OnMouseMove(x + 1.0f, y);
    fixture.Settle();
    EXPECT_EQ(DropdownAccess::HighlightedIndex(*dropdown), 1) << "the pointer's motion did not take the highlight back";
    EXPECT_TRUE(rows[1]->HasClass("dropdown-item-highlighted"));
    EXPECT_FALSE(rows[2]->HasClass("dropdown-item-highlighted")) << "two rows hold the highlight";
}

// An action row can be reached with the arrow keys and triggered with Enter without changing the selection.
TEST(DropdownTests, ArrowKeysAndEnterTriggerAnActionRowWithoutChangingTheSelection)
{
    Dropdown dropdown;
    Dropdown::Option action{"new", "New Target"};
    action.action = true;
    dropdown.SetOptions({{"auto", "Auto"}, {"a", "Target A"}, action}, 0);

    int valueChanges = 0;
    dropdown.SetOnValueChanged([&valueChanges](const std::string&) { ++valueChanges; });
    std::vector<std::string> triggeredActions;
    dropdown.SetOnAction([&triggeredActions](const std::string& value) { triggeredActions.push_back(value); });

    dropdown.OpenMenuUi();
    ASSERT_TRUE(dropdown.IsMenuOpen());
    SendKeyDirect(dropdown, Input::kKeyCode_Down);
    SendKeyDirect(dropdown, Input::kKeyCode_Down);
    SendKeyDirect(dropdown, Input::kKeyCode_Enter);

    EXPECT_FALSE(dropdown.IsMenuOpen());
    EXPECT_EQ(dropdown.GetSelectedIndex(), 0);
    EXPECT_EQ(valueChanges, 0);
    EXPECT_EQ(triggeredActions, std::vector<std::string>{"new"});
}

// A disabled dropdown ignores activation and navigation keys.
TEST(DropdownTests, DisabledDropdownIgnoresNavigationKeys)
{
    Dropdown dropdown;
    dropdown.SetOptionsFromLabels({"First", "Second", "Third"}, 1);
    dropdown.SetEnabled(false);

    SendKeyDirect(dropdown, Input::kKeyCode_Down);
    SendKeyDirect(dropdown, Input::kKeyCode_Up);
    SendKeyDirect(dropdown, Input::kKeyCode_Home);
    SendKeyDirect(dropdown, Input::kKeyCode_End);
    SendKeyDirect(dropdown, Input::kKeyCode_PageDown);
    SendKeyDirect(dropdown, Input::kKeyCode_PageUp);
    SendKeyDirect(dropdown, Input::kKeyCode_Enter);
    SendKeyDirect(dropdown, Input::kKeyCode_Space);
    EXPECT_FALSE(dropdown.IsMenuOpen());
    EXPECT_EQ(dropdown.GetSelectedIndex(), 1);
}

// A long list opened inside a scrolled ScrollView uses the header's scrolled position during
// post-layout convergence, so its popup stays inside the scroll viewport and scrolls rather than
// expanding past the top edge.
TEST(DropdownTests, ALongListInsideAScrolledContainerStaysInsideItsViewport)
{
    constexpr int kOptionCount = 20;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, R"(<uielement id="root"><uielement id="toolbar"/><uielement id="panel"/></uielement>)",
        R"(
#root { width: 400px; height: 340px; display: flex; flex-direction: column; }
#toolbar { height: 60px; flex-shrink: 0; }
#panel { height: 260px; flex-shrink: 0; display: flex; flex-direction: column; }
.spacer { height: 600px; flex-shrink: 0; }
.footer { height: 40px; flex-shrink: 0; }
.dropdown { width: 160px; position: relative; flex-shrink: 0; }
.dropdown-header { height: 24px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; margin-top: 2px; width: 100%; border-width: 1px; overflow: hidden; }
.dropdown.open-upward > .dropdown-items { top: auto; bottom: 100%; margin-top: 0px; margin-bottom: 2px; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown-item { height: 24px; flex-shrink: 0; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto outerScrollOwned = std::make_unique<ScrollView>();
    ScrollView* outerScroll = outerScrollOwned.get();
    auto spacer = std::make_unique<UIElement>();
    spacer->AddClass("spacer");
    outerScroll->AddContent(std::move(spacer));

    auto dropdownOwned = std::make_unique<Dropdown>();
    Dropdown* dropdown = dropdownOwned.get();
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    outerScroll->AddContent(std::move(dropdownOwned));

    auto footer = std::make_unique<UIElement>();
    footer->AddClass("footer");
    outerScroll->AddContent(std::move(footer));

    fixture.Element("panel")->AddChild(std::move(outerScrollOwned));
    fixture.Settle();

    // Scroll the outer panel so the dropdown sits in the lower half of the 260px viewport.
    outerScroll->SetScrollY(400.0f);
    fixture.Settle();

    dropdown->OpenMenuUi();
    fixture.Settle();

    ASSERT_TRUE(dropdown->IsMenuOpen());
    EXPECT_TRUE(dropdown->HasClass("open-upward"));

    UIElement* outerViewport = outerScroll->GetClipViewport();
    UIElement* popup = dropdown->GetItemsContainer();
    ASSERT_NE(outerViewport, nullptr);
    ASSERT_NE(popup, nullptr);

    const Mathematics::Rect viewportBox = outerViewport->GetWindowRect();
    const Mathematics::Rect headerBox = dropdown->GetWindowRect();
    const Mathematics::Rect popupBox = popup->GetWindowRect();
    EXPECT_GE(popupBox.Y, viewportBox.Y) << "the upward popup ran past the scrolled viewport's top edge";
    EXPECT_LE(popupBox.Bottom(), headerBox.Y + kPlacementTolerance);

    ScrollView* listScroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(listScroll, nullptr);
    EXPECT_GT(listScroll->GetContentHeight(), listScroll->GetViewportHeight());

    fixture.Manager().SetUpdateProfilingEnabled(true);
    for (int frame = 0; frame < 4; ++frame)
    {
        fixture.StepFrame();
        UIManager::UpdateProfileFrame profile;
        ASSERT_TRUE(fixture.Manager().GetLastUpdateProfileFrame(profile));
        EXPECT_NE(profile.IdleFrame, 0u) << "frame " << frame << " was not idle";
    }
    fixture.Manager().SetUpdateProfilingEnabled(false);
}

// The room of a list is the part of its panel that the user sees, not the window: in a panel shorter than the window
// a long list stays inside the panel.
TEST(DropdownTests, ALongListInAPanelShorterThanTheWindowStaysInThePanel)
{
    constexpr int kOptionCount = 60;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f,
        R"(<uielement id="root"><uielement id="top"/><uielement id="pane" class="panel"><uielement id="above"/><uielement id="host"/></uielement></uielement>)",
        R"(
#root { width: 400px; height: 900px; flex-direction: column; }
#top { height: 200px; flex-shrink: 0; }
#pane { width: 400px; height: 400px; flex-direction: column; flex-shrink: 0; }
#above { height: 180px; flex-shrink: 0; }
#host { width: 200px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; width: 100%; border-width: 1px; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown.open-upward > .dropdown-items { top: auto; bottom: 100%; }
.dropdown-item { margin: 1px 4px; padding: 2px 10px 2px 24px; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();

    const Mathematics::Rect pane = fixture.Element("pane")->GetWindowRect();
    const Mathematics::Rect list = dropdown->GetItemsContainer()->GetWindowRect();
    ASSERT_GT(list.Height, 0.0f);
    EXPECT_GE(list.Y, pane.Y - kPlacementTolerance) << "the list leaves its panel at the top";
    EXPECT_LE(list.Bottom(), pane.Bottom() + kPlacementTolerance) << "the list leaves its panel at the bottom";
}

// A dropdown in a scrolled panel (an inspector row far down its content) is placed where the panel shows it: near the
// top of the panel the list opens downward, and it stays inside the window.
TEST(DropdownTests, AListInAScrolledPanelIsPlacedWhereThePanelShowsItsHeader)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, R"(<uielement id="root"/>)", R"(
#root { width: 400px; height: 600px; }
#sv { width: 400px; height: 600px; }
#above { height: 900px; flex-shrink: 0; }
#host { width: 200px; flex-shrink: 0; }
#below { height: 900px; flex-shrink: 0; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; width: 100%; border-width: 1px; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown.open-upward > .dropdown-items { top: auto; bottom: 100%; }
.dropdown-item { margin: 1px 4px; padding: 2px 10px 2px 24px; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    // The panel's content: a tall block, the dropdown's row, a tall block.
    auto ownedPanel = std::make_unique<ScrollView>();
    ScrollView* panel = ownedPanel.get();
    panel->SetId("sv");
    UIElement* host = nullptr;
    for (const char* id : {"above", "host", "below"})
    {
        auto part = std::make_unique<UIElement>();
        part->SetId(id);
        if (std::string_view(id) == "host")
            host = part.get();
        panel->AddContent(std::move(part));
    }
    fixture.Element("root")->AddChild(std::move(ownedPanel));
    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    host->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(9), 0);
    fixture.Settle();
    // The height of #above, and a scroll that leaves the header 100 px below the panel's top.
    constexpr float kAboveHeight = 900.0f;
    constexpr float kScroll = 800.0f;
    panel->SetScrollY(kScroll);
    fixture.Settle();
    const Mathematics::Rect header = dropdown->GetWindowRect();
    ASSERT_NEAR(header.Y, kAboveHeight - kScroll, kPlacementTolerance)
        << "the scroll puts the header near the top of the panel";

    dropdown->OpenMenuUi();
    fixture.Settle();
    EXPECT_FALSE(dropdown->HasClass("open-upward")) << "the room below the header is the larger";
    const Mathematics::Rect list = dropdown->GetItemsContainer()->GetWindowRect();
    EXPECT_GE(list.Y, header.Bottom() - kPlacementTolerance) << "the list opens below its header";
    EXPECT_LE(list.Bottom(), fixture.Element("root")->GetWindowRect().Bottom() + kPlacementTolerance)
        << "the list leaves the window";
}

// A press on the thumb of an open list's scroll bar and a drag scroll the list, keep it open and pick nothing, with the
// editor's stacking: the list at z-index 1000, the scroll bar at 50.
TEST(DropdownTests, DraggingTheThumbOfAnOpenListScrollsIt)
{
    constexpr int kOptionCount = 20;
    constexpr float kDragStepPx = 20.0f;
    constexpr int kDragSteps = 5;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) +
            "#host { position: absolute; left: 20px; top: 20px; width: 160px; }\n"
            ".dropdown-items { z-index: 1000; }\n"
            ".scrollbar { z-index: 50; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), 0);
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();
    ASSERT_TRUE(dropdown->IsMenuOpen());

    ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    ASSERT_GT(scroll->GetContentHeight(), scroll->GetViewportHeight()) << "the list does not scroll";
    ASSERT_FLOAT_EQ(scroll->GetScrollY(), 0.0f);
    const auto* bar = dynamic_cast<const Scrollbar*>(scroll->GetVerticalScrollbar());
    ASSERT_NE(bar, nullptr);
    ASSERT_NE(bar->GetThumbElement(), nullptr);
    const Mathematics::Rect thumb = bar->GetThumbElement()->GetWindowRect();
    ASSERT_GT(thumb.Height, 0.0f) << "the thumb has no box";
    const float x = thumb.X + 0.5f * thumb.Width;
    const float y = thumb.Y + 0.5f * thumb.Height;

    fixture.Manager().OnMouseMove(x, y);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, true);
    fixture.StepFrame();
    for (int step = 1; step <= kDragSteps; ++step)
    {
        fixture.Manager().OnMouseMove(x, y + kDragStepPx * static_cast<float>(step));
        fixture.StepFrame();
    }
    fixture.Manager().OnMouseButton(0, false);
    fixture.Settle();
    EXPECT_GT(scroll->GetScrollY(), 0.0f) << "the drag did not scroll the list";
    EXPECT_TRUE(dropdown->IsMenuOpen()) << "the drag closed the list";
    EXPECT_EQ(dropdown->GetSelectedIndex(), 0) << "the drag picked a row";
}

// A list one pixel taller than the room its panel leaves above its field keeps its own height: a two-entry list
// in a short page shows both rows and has nothing to scroll.
TEST(DropdownTests, AListOnePixelTallerThanItsPanelsRoomKeepsItsHeight)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f,
        R"(<uielement id="root"><uielement id="top"/><uielement id="pane" class="panel"><uielement id="above"/><uielement id="host"/></uielement></uielement>)",
        R"(
#root { width: 400px; height: 600px; flex-direction: column; }
#top { height: 100px; flex-shrink: 0; }
#pane { width: 400px; height: 400px; flex-direction: column; flex-shrink: 0; }
#above { height: 200px; flex-shrink: 0; }
#host { width: 200px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; width: 100%; border-width: 1px; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown.open-upward > .dropdown-items { top: auto; bottom: 100%; margin-bottom: 2px; }
.dropdown-item { margin: 1px 4px; padding: 2px 10px 2px 24px; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels({"Accent Color", "Gray"}, 0);
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();
    const float listHeight = dropdown->GetItemsContainer()->GetLayoutHeight();
    const float headerHeight = dropdown->GetLayoutHeight();
    ASSERT_GT(listHeight, 0.0f);
    dropdown->CloseMenuUi();

    // The field sits listHeight + 1 below the panel's top and 4 px above its bottom: the list opens upward, and the
    // room above, less the 2 px gap to the field, is one pixel short of the list.
    fixture.Element("above")->Style().Set(Style::Height, StyleLength::Px(listHeight + 1.0f));
    fixture.Element("pane")->Style().Set(Style::Height, StyleLength::Px(listHeight + 1.0f + headerHeight + 4.0f));
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();
    ASSERT_TRUE(dropdown->HasClass("open-upward"));
    EXPECT_NEAR(dropdown->GetItemsContainer()->GetLayoutHeight(), listHeight, kPlacementTolerance)
        << "the list lost a pixel to its panel";
    const ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    EXPECT_LE(scroll->GetContentHeight(), scroll->GetViewportHeight() + kPlacementTolerance)
        << "the list has rows to scroll";
}

namespace
{
// The gap above the field that the CSS below gives an upward list, and the room left below the field (layout pixels).
constexpr float kListGap = 2.0f;
constexpr float kSpaceBelowField = 4.0f;

// A two-entry list in a field at the top of a short window, opened upward. The window is sized so that the list is
// `overflowPx` taller than the room between the window's clearance and the field. Returns null when the setup failed.
Dropdown* OpenTwoEntryListAtTheWindowsTop(UITesting::IsolatedUIFixture& fixture, float overflowPx)
{
    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels({"Accent Color", "Gray"}, 0);
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();
    const float listHeight = dropdown->GetItemsContainer()->GetLayoutHeight();
    const float headerHeight = dropdown->GetLayoutHeight();
    dropdown->CloseMenuUi();
    if (listHeight <= 0.0f)
        return nullptr;

    const float room = listHeight - overflowPx;
    const float above = room + kListGap + kWindowClearance;
    fixture.Element("above")->Style().Set(Style::Height, StyleLength::Px(above));
    fixture.Element("root")->Style().Set(Style::Height, StyleLength::Px(above + headerHeight + kSpaceBelowField));
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();
    return dropdown;
}

constexpr const char* kWindowTopXml = R"(<uielement id="root"><uielement id="above"/><uielement id="host"/></uielement>)";
constexpr const char* kWindowTopCss = R"(
#root { width: 400px; height: 600px; flex-direction: column; }
#above { height: 200px; flex-shrink: 0; }
#host { width: 200px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; width: 100%; border-width: 1px; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown.open-upward > .dropdown-items { top: auto; bottom: 100%; margin-bottom: 2px; }
.dropdown-item { margin: 1px 4px; padding: 2px 10px 2px 24px; }
)";
} // namespace

// At the window's edge a list one pixel taller than its room uses the window's clearance and keeps its own height:
// it shows both rows, has nothing to scroll, and stays inside the window.
TEST(DropdownTests, AListOnePixelTallerThanItsWindowsRoomKeepsItsHeight)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kWindowTopXml, kWindowTopCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    Dropdown* dropdown = OpenTwoEntryListAtTheWindowsTop(fixture, 1.0f);
    ASSERT_NE(dropdown, nullptr);
    ASSERT_TRUE(dropdown->HasClass("open-upward"));
    const ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    EXPECT_LE(scroll->GetContentHeight(), scroll->GetViewportHeight() + kPlacementTolerance)
        << "the list has rows to scroll";
    EXPECT_GE(dropdown->GetItemsContainer()->GetWindowRect().Y, fixture.Element("root")->GetWindowRect().Y)
        << "the list leaves the window";
}

// At the window's edge a list three pixels taller than its room is capped: it scrolls and stays inside the window.
TEST(DropdownTests, AListThreePixelsTallerThanItsWindowsRoomIsCappedInsideTheWindow)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kWindowTopXml, kWindowTopCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    Dropdown* dropdown = OpenTwoEntryListAtTheWindowsTop(fixture, 3.0f);
    ASSERT_NE(dropdown, nullptr);
    ASSERT_TRUE(dropdown->HasClass("open-upward"));
    const ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    EXPECT_GT(scroll->GetContentHeight(), scroll->GetViewportHeight() + kPlacementTolerance)
        << "the list kept a height that its room does not have";
    EXPECT_GE(dropdown->GetItemsContainer()->GetWindowRect().Y,
              fixture.Element("root")->GetWindowRect().Y + kWindowClearance - kPlacementTolerance)
        << "the capped list does not keep the window's clearance";
}

// A capped fixed-width popup widens by its vertical scrollbar gutter so row text keeps the same width
// as an uncapped list, while an uncapped list stays at the header width and the widened popup stays in the window.
TEST(DropdownTests, ACappedFixedWidthPopupKeepsTheSameRowWidthAsAnUncappedPopup)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) +
            "#host { position: absolute; left: 220px; top: 210px; width: 160px; }\n"
            ".scrollbar.vertical { margin-right: 6px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto shortOwned = std::make_unique<Dropdown>();
    Dropdown* shortDropdown = shortOwned.get();
    fixture.Element("host")->AddChild(std::move(shortOwned));
    shortDropdown->SetOptionsFromLabels(NumberedOptionLabels(3), 0);
    fixture.Settle();
    shortDropdown->OpenMenuUi();
    fixture.Settle();

    ASSERT_EQ(DropdownAccess::ItemRows(*shortDropdown).size(), 3u);
    const float uncappedPopupWidth = shortDropdown->GetItemsContainer()->GetWindowRect().Width;
    const float uncappedRowWidth = DropdownAccess::ItemRows(*shortDropdown).front()->GetLayoutWidth();
    EXPECT_NEAR(uncappedPopupWidth, shortDropdown->GetWindowRect().Width, kPlacementTolerance);

    shortDropdown->CloseMenuUi();
    fixture.Element("host")->RemoveChild(shortDropdown);
    fixture.Settle();

    auto tallOwned = std::make_unique<Dropdown>();
    Dropdown* tallDropdown = tallOwned.get();
    fixture.Element("host")->AddChild(std::move(tallOwned));
    tallDropdown->SetOptionsFromLabels(NumberedOptionLabels(20), 0);
    fixture.Settle();
    tallDropdown->OpenMenuUi();
    fixture.Settle();

    ASSERT_EQ(DropdownAccess::ItemRows(*tallDropdown).size(), 20u);
    ScrollView* scroll = DropdownAccess::ItemsScrollView(*tallDropdown);
    ASSERT_NE(scroll, nullptr);
    EXPECT_GT(scroll->GetContentHeight(), scroll->GetViewportHeight());

    const Mathematics::Rect cappedPopupBox = tallDropdown->GetItemsContainer()->GetWindowRect();
    const float cappedRowWidth = DropdownAccess::ItemRows(*tallDropdown).front()->GetLayoutWidth();
    EXPECT_NEAR(cappedRowWidth, uncappedRowWidth, kPlacementTolerance)
        << "the vertical scrollbar stole horizontal space from the popup's rows";
    EXPECT_LE(cappedPopupBox.Right(), kWindowWidth)
        << "the widened popup ran past the window's right edge";
    EXPECT_GE(cappedPopupBox.X, 0.0f);
}

// Opening a capped list whose selected item sits past the first screen scrolls that item into view on
// the first settled open frame, and Home / End reach the true top (0) and bottom (maxScrollY) even when
// the scroll content carries vertical padding.
TEST(DropdownTests, OpeningACappedListWithTheLastItemSelectedScrollsItIntoView)
{
    constexpr int kOptionCount = 20;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) +
            "#host { position: absolute; left: 20px; top: 210px; width: 160px; }\n"
            ".dropdown-items-scroll .scroll-content { padding-top: 6px; padding-bottom: 6px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), kOptionCount - 1);
    fixture.Settle();

    ClickHeader(fixture, *dropdown);
    ASSERT_TRUE(dropdown->IsMenuOpen());

    ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(scroll->GetClipViewport(), nullptr);
    const auto& rows = DropdownAccess::ItemRows(*dropdown);
    ASSERT_EQ(rows.size(), static_cast<size_t>(kOptionCount));
    const float maxScrollY = std::max(0.0f, scroll->GetContentHeight() - scroll->GetViewportHeight());
    ASSERT_GT(maxScrollY, 0.0f);

    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()))
        << "opening with the last option selected left it scrolled out of view";
    EXPECT_NEAR(scroll->GetScrollY(), maxScrollY, kPlacementTolerance)
        << "opening at the last option must reach true maxScrollY with bottom padding intact";

    PressKey(fixture, Input::kKeyCode_Home);
    EXPECT_FLOAT_EQ(scroll->GetScrollY(), 0.0f)
        << "Home must scroll to true 0 so the scrollbar thumb sits flush at the track top";
    EXPECT_TRUE(RowIsInsideViewport(*rows.front(), *scroll->GetClipViewport()));

    PressKey(fixture, Input::kKeyCode_End);
    EXPECT_NEAR(scroll->GetScrollY(), maxScrollY, kPlacementTolerance)
        << "End must scroll to true maxScrollY so the scrollbar thumb sits flush at the track bottom";
    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()));
}

// A capped fixed-width list with wrapping labels and a margined vertical scrollbar still scrolls its
// last selected item fully into view on the first settled open frame (no key pressed).
TEST(DropdownTests, OpeningACappedWrappingListWithTheLastItemSelectedScrollsItIntoView)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml, R"(
#root { width: 400px; height: 300px; position: relative; }
#host { position: absolute; left: 20px; top: 230px; width: 148px; }
.dropdown { width: 100%; position: relative; }
.dropdown-header { height: 24px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; margin-top: 2px; width: 100%; border-width: 1px; overflow: hidden; }
.dropdown.open-upward > .dropdown-items { top: auto; bottom: 100%; margin-top: 0px; margin-bottom: 2px; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown-item { padding: 4px 10px 4px 24px; margin: 1px 4px; flex-shrink: 0; }
.scrollbar.vertical { margin-right: 6px; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    const std::vector<std::string> labels = {
        "Custom", "Standard 8 mm", "Super 8", "16 mm", "Super 16",
        "35 mm 2-perf", "35 mm 3-perf", "35 mm Academy (4-perf)", "Super 35", "65 mm (5-perf)",
        "IMAX 15/70", "Micro Four Thirds", "APS-C", "Full Frame 35 mm",
        "Medium Format 44x33 (Fujifilm GFX)", "Medium Format 54x40 (Phase One)",
        "ARRI Alexa 35", "ARRI Alexa LF", "ARRI Alexa 65",
    };

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(labels, static_cast<int>(labels.size()) - 1);
    fixture.Settle();

    ClickHeader(fixture, *dropdown);
    ASSERT_TRUE(dropdown->IsMenuOpen());

    ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(scroll->GetClipViewport(), nullptr);
    const auto& rows = DropdownAccess::ItemRows(*dropdown);
    ASSERT_EQ(rows.size(), labels.size());
    const float maxScrollY = std::max(0.0f, scroll->GetContentHeight() - scroll->GetViewportHeight());
    ASSERT_GT(maxScrollY, 0.0f);

    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()))
        << "the last selected option in a wrapping capped list was clipped below the viewport";
    EXPECT_NEAR(scroll->GetScrollY(), maxScrollY, kPlacementTolerance);
}

// When popup bounds settle on the first open pass, labels that fit on one line before the shown
// vertical scrollbar leaves display none wrap once it appears. Waiting for resolved display scrolls
// the last selected item all the way into view.
TEST(DropdownTests, OpeningACappedWrappingListWaitsForTheScrollbarToShowBeforeSettlingScroll)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml, R"(
#root { width: 400px; height: 220px; position: relative; }
#host { position: absolute; left: 20px; top: 20px; width: 120px; }
.dropdown { width: 100%; position: relative; }
.dropdown-header { height: 24px; }
.dropdown-items { display: none; position: absolute; top: 100%; left: 0px; margin-top: 2px; width: 100%; border-width: 1px; overflow: hidden; }
.dropdown-items.open { display: flex; flex-direction: column; }
.dropdown-item { padding: 4px 8px; font-size: 14px; flex-shrink: 0; }
)");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    // Step label widths in ~7 px increments across the 12 px scrollbar-gutter wrap band so multiple
    // rows fit on one line before the vertical scrollbar shows and wrap to two lines once it does.
    std::vector<std::string> labels;
    for (int repeat = 0; repeat < 3; ++repeat)
    {
        for (size_t suffixLen = 5; suffixLen <= 12; ++suffixLen)
            labels.push_back("Alpha " + std::string(suffixLen, 'a'));
    }

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(labels, static_cast<int>(labels.size()) - 1);
    fixture.Settle();

    dropdown->OpenMenuUi();
    fixture.Settle();
    ASSERT_TRUE(dropdown->IsMenuOpen());

    ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(scroll->GetClipViewport(), nullptr);
    const auto* verticalBar = dynamic_cast<const Scrollbar*>(scroll->GetVerticalScrollbar());
    ASSERT_NE(verticalBar, nullptr);
    ASSERT_FALSE(verticalBar->IsHidden());
    ASSERT_GT(verticalBar->GetLayoutWidth(), 0.0f);

    const auto& rows = DropdownAccess::ItemRows(*dropdown);
    ASSERT_EQ(rows.size(), labels.size());
    const float maxScrollY = std::max(0.0f, scroll->GetContentHeight() - scroll->GetViewportHeight());
    ASSERT_GT(maxScrollY, 0.0f);

    EXPECT_TRUE(RowIsInsideViewport(*rows.back(), *scroll->GetClipViewport()))
        << "scrolling before the vertical scrollbar left display none left the last option clipped below the viewport";
    EXPECT_NEAR(scroll->GetScrollY(), maxScrollY, kPlacementTolerance);
}

// A shown vertical scrollbar laid out at zero width still resolves to a visible display, so display
// resolution ends the open-scroll wait and user wheel scroll or later scroll holds across relayout.
TEST(DropdownTests, AZeroWidthScrollbarStopsWaitingAndDoesNotUndoUserScroll)
{
    constexpr int kOptionCount = 20;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) + "#host { position: absolute; left: 20px; top: 210px; width: 160px; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), kOptionCount - 1);
    fixture.Settle();

    ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    UIElement* verticalBar = scroll->GetVerticalScrollbar();
    ASSERT_NE(verticalBar, nullptr);
    verticalBar->Style()
        .Set(Style::Width, StyleLength::Px(0.0f))
        .Set(Style::MinWidth, StyleLength::Px(0.0f));

    dropdown->OpenMenuUi();
    fixture.Settle();

    ASSERT_TRUE(dropdown->IsMenuOpen());
    ASSERT_FALSE(static_cast<const Scrollbar*>(verticalBar)->IsHidden());
    ASSERT_NE(verticalBar->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
    ASSERT_EQ(verticalBar->GetLayoutWidth(), 0.0f);
    const float maxScrollY = std::max(0.0f, scroll->GetContentHeight() - scroll->GetViewportHeight());
    ASSERT_GT(maxScrollY, 0.0f);
    ASSERT_NEAR(scroll->GetScrollY(), maxScrollY, kPlacementTolerance);

    // User wheel scroll far enough upward to move the initially active row out of the viewport must
    // survive a subsequent relayout pass.
    const Mathematics::Rect clipBox = scroll->GetClipViewport()->GetWindowRect();
    fixture.Manager().OnMouseMove(clipBox.X + clipBox.Width * 0.5f, clipBox.Y + clipBox.Height - 4.0f);
    fixture.StepFrame();
    fixture.Manager().OnScroll(0.0f, 12.0f);
    fixture.Settle();
    const float userScrollY = scroll->GetScrollY();
    ASSERT_LT(userScrollY, maxScrollY - 100.0f) << "wheel scroll upward did not move the open list";

    // Move the pointer away so hover does not retarget m_HighlightedIndex, then force a layout pass.
    fixture.Manager().OnMouseMove(0.0f, 0.0f);
    fixture.StepFrame();
    dropdown->GetItemsContainer()->RequestRelayout();
    fixture.Settle();
    EXPECT_NEAR(scroll->GetScrollY(), userScrollY, kPlacementTolerance)
        << "a zero-width scrollbar kept pending open scroll alive and undid the user's wheel scroll";

    // Without wheel input, display resolution still clears the wait on a zero-width scrollbar so a later scroll holds across relayout.
    dropdown->CloseMenuUi();
    fixture.Settle();
    dropdown->OpenMenuUi();
    fixture.Settle();
    ASSERT_NEAR(scroll->GetScrollY(), maxScrollY, kPlacementTolerance);

    scroll->SetScrollY(0.0f);
    fixture.Settle();
    dropdown->GetItemsContainer()->RequestRelayout();
    fixture.Settle();
    EXPECT_FLOAT_EQ(scroll->GetScrollY(), 0.0f)
        << "a zero-width visible scrollbar did not clear pending open scroll on display resolution";
}

// A shown vertical scrollbar kept at display: none by CSS cannot stay pending forever: once
// placement-settled passes reach the wait bound, pending open scroll clears and later scroll holds.
TEST(DropdownTests, AStyleDisplayNoneScrollbarStopsWaitingAfterBoundedPasses)
{
    constexpr int kOptionCount = 20;
    constexpr int kBoundPasses = 2;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(
        1.0f, kLongPopupXml,
        std::string(kLongPopupBaseCss) +
            "#host { position: absolute; left: 20px; top: 210px; width: 160px; }\n"
            ".popup-bar-display-none { display: none; }\n");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();

    auto owned = std::make_unique<Dropdown>();
    Dropdown* dropdown = owned.get();
    fixture.Element("host")->AddChild(std::move(owned));
    dropdown->SetOptionsFromLabels(NumberedOptionLabels(kOptionCount), kOptionCount - 1);
    fixture.Settle();

    ScrollView* scroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(scroll, nullptr);
    UIElement* verticalBar = scroll->GetVerticalScrollbar();
    ASSERT_NE(verticalBar, nullptr);
    verticalBar->AddClass("popup-bar-display-none");

    dropdown->OpenMenuUi();
    fixture.Settle();

    ASSERT_TRUE(dropdown->IsMenuOpen());
    ASSERT_FALSE(static_cast<const Scrollbar*>(verticalBar)->IsHidden());
    ASSERT_EQ(verticalBar->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
    const float maxScrollY = std::max(0.0f, scroll->GetContentHeight() - scroll->GetViewportHeight());
    ASSERT_GT(maxScrollY, 0.0f);
    ASSERT_NEAR(scroll->GetScrollY(), maxScrollY, kPlacementTolerance);

    // Drive placement-settled passes past the wait bound so only the pass bound can clear pending open scroll.
    for (int pass = 0; pass < kBoundPasses; ++pass)
    {
        dropdown->GetItemsContainer()->RequestRelayout();
        fixture.Settle();
    }

    // Scroll without wheel or key input, then relayout: pending open scroll must be cleared and not snap back.
    scroll->SetScrollY(0.0f);
    fixture.Settle();
    dropdown->GetItemsContainer()->RequestRelayout();
    fixture.Settle();
    EXPECT_FLOAT_EQ(scroll->GetScrollY(), 0.0f)
        << "bounded settled passes did not clear pending open scroll when CSS kept the vertical scrollbar at display: none";
}
