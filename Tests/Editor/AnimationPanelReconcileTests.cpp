// The animation panel bound to its layout. Across a reconcile that destroys and creates elements, it
// holds no destroyed element, wires each new control once and keeps what was not replaced. A marker
// drag on its timeline view stops at time 0. Its properties search is the shared search field.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Panels/Animation/AnimationWindowPanel.h"
#include "Panels/TimeComposite/TimeCompositeView.h"
#include "ScopedEditorUserDataRoot.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UI/Assets/UILayoutAsset.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/SearchFieldWithFilter.h"
#include "UI/Controls/TextField.h"
#include "UI/EditorSearchBars.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{
const std::filesystem::path kLayoutRelative = std::filesystem::path("UI") / "panels" / "AnimationWindowPanel.uxml";
const std::filesystem::path kStyleRelative = std::filesystem::path("UI") / "panels" / "AnimationWindowPanel.css";

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

void WriteText(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

// Replaces the one occurrence of `from` in `text`; an absent or repeated `from` fails the test.
std::string ReplaceOnce(const std::string& text, const std::string& from, const std::string& to)
{
    const size_t at = text.find(from);
    EXPECT_NE(at, std::string::npos) << "the layout has no \"" << from << "\"";
    EXPECT_EQ(text.find(from, at + 1), std::string::npos) << "the layout has \"" << from << "\" twice";
    if (at == std::string::npos)
        return text;
    std::string out = text;
    out.replace(at, from.size(), to);
    return out;
}

bool WaitUntil(const std::function<bool()>& condition, std::chrono::seconds budget = std::chrono::seconds(20))
{
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void SendMouse(UIElement& element, EventId id, float x, float y, bool buttonDown)
{
    UIEvent e{};
    e.Id = id;
    e.Target = &element;
    e.CurrentTarget = &element;
    e.Button = 0;
    e.ButtonDown = buttonDown;
    e.X = x;
    e.Y = y;
    element.DispatchEvent(e);
}

void Click(UIElement& element)
{
    UIEvent e{};
    e.Id = kEventButtonClick;
    e.Target = &element;
    e.CurrentTarget = &element;
    element.DispatchEvent(e);
}

class AnimationPanelReconcileTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }

        // The panel resolves its layout through the editor source alias. The headless engine
        // mounts none, so the suite mounts a temporary copy of the staged layout it can edit.
        const std::filesystem::path staged = TestPaths::ExecutableDirectory() / "Assets";
        s_Root = TestUtils::MakeUniqueTempDirectory("animation_panel_reconcile");
        std::filesystem::create_directories((s_Root / kLayoutRelative).parent_path());
        s_PristineLayout = ReadText(staged / kLayoutRelative);
        ASSERT_FALSE(s_PristineLayout.empty()) << "the staged AnimationWindowPanel.uxml is missing";
        WriteText(s_Root / kLayoutRelative, s_PristineLayout);
        std::filesystem::copy_file(staged / kStyleRelative, s_Root / kStyleRelative);

        AssetManager& assets = engine.GetAssetManager();
        AssetSourceDesc source{};
        source.Alias = std::string(kAssetSourceAliasEditor);
        source.Root = s_Root;
        ASSERT_TRUE(assets.RegisterSource(source)) << "the editor source alias was already mounted";
        assets.WaitForStartupScan(kAssetSourceAliasEditor);
        s_LayoutGuid = assets.ResolveAssetGuid(kLayoutRelative, kAssetSourceAliasEditor);
        ASSERT_FALSE(s_LayoutGuid.IsNull());
    }

    static void TearDownTestSuite()
    {
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    // Each test starts from the shipped layout: a layout one test edited stays resident.
    void SetUp() override
    {
        if (ReadText(s_Root / kLayoutRelative) == s_PristineLayout)
            return;
        WriteText(s_Root / kLayoutRelative, s_PristineLayout);
        (void)Assets().ReloadAssetNow(s_LayoutGuid);
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    // One animation panel as the root of its own UIManager, bound to the layout.
    struct MountedPanel
    {
        UIManager Manager{nullptr, &Assets()};
        AnimationWindowPanel* Panel = nullptr;
        UIElement SecondSubtree;

        MountedPanel()
        {
            auto owned = std::make_unique<AnimationWindowPanel>();
            Panel = owned.get();
            Manager.SetRoot(std::move(owned));
            UILayoutAccess::SetLastLayoutRect(*Panel, 0.0f, 0.0f, 1280.0f, 720.0f);
        }

        // Runs the deferred bind and the asynchronous layout load to completion.
        bool Bind()
        {
            Panel->OnPostLayout();
            return WaitUntil(
                [this]
                {
                    Manager.GetDispatcher()->Drain();
                    return Panel->GetToolbarElement() != nullptr && Manager.GetDispatcher()->PendingCount() == 0;
                });
        }

        // Writes `layout` over the bound file, reloads it and binds it into a second subtree,
        // as a second animation panel does. The bind reconciles every subtree bound to the
        // layout, this panel's too, and announces kEventLayoutReconciled to each.
        void Reconcile(const std::string& layout)
        {
            WriteText(s_Root / kLayoutRelative, layout);
            ASSERT_EQ(Assets().ReloadAssetNow(s_LayoutGuid), ReloadOutcome::Reloaded);
            const auto asset = Assets().GetAsset(s_LayoutGuid);
            ASSERT_TRUE(asset && asset->GetType() == AssetType::UILayout);
            ASSERT_TRUE(Manager.BindLayoutToSubtreeChildrenFromAsset(&SecondSubtree,
                                                                     *static_cast<UILayoutAsset*>(asset.get())));
            Manager.GetDispatcher()->Drain();
        }

        // Renames the element `id` away and back: the second reconcile creates a new element
        // with the shipped id, which no earlier pass has seen.
        void ReplaceElement(const std::string& id)
        {
            const std::string attribute = "id=\"" + id + "\"";
            Reconcile(ReplaceOnce(s_PristineLayout, attribute, "id=\"" + id + "Renamed\""));
            Reconcile(s_PristineLayout);
        }

        Button* FindButton(const char* id) const { return dynamic_cast<Button*>(Panel->FindById(HashStringId(id))); }
    };

    static inline std::filesystem::path s_Root;
    static inline std::string s_PristineLayout;
    static inline GUID s_LayoutGuid;
};
} // namespace

// A reconcile that removes the toolbar leaves the panel holding no toolbar.
TEST_F(AnimationPanelReconcileTests, ARemovedElementIsNotHeld)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    UIElement::WeakRef<> toolbar = mounted.Panel->FindById<UIElement>("AnimationWindowToolbar"_sid);
    ASSERT_NE(toolbar.Get(), nullptr);

    mounted.Reconcile(ReplaceOnce(s_PristineLayout, "id=\"AnimationWindowToolbar\"", "id=\"AnimationWindowToolbarRenamed\""));

    ASSERT_EQ(toolbar.Get(), nullptr) << "the reconcile kept the toolbar, so this test proves nothing";
    EXPECT_EQ(mounted.Panel->GetToolbarElement(), nullptr) << "the panel holds the destroyed toolbar";
}

// A button the reconcile creates is wired: one click toggles looping once.
TEST_F(AnimationPanelReconcileTests, AReplacedButtonIsWired)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    UIElement::WeakRef<Button> original = UIElement::MakeWeakRef(mounted.FindButton("AnimationWindowLoop"));
    ASSERT_NE(original.Get(), nullptr);

    mounted.ReplaceElement("AnimationWindowLoop");

    ASSERT_EQ(original.Get(), nullptr) << "the reconcile kept the button, so this test proves nothing";
    Button* replaced = mounted.FindButton("AnimationWindowLoop");
    ASSERT_NE(replaced, nullptr);
    const bool loopBefore = mounted.Panel->GetTimelineState().loop;
    Click(*replaced);
    EXPECT_NE(mounted.Panel->GetTimelineState().loop, loopBefore) << "the replaced Loop button has no click handler";
}

// A button the reconcile keeps is not wired a second time: one click toggles looping once.
TEST_F(AnimationPanelReconcileTests, AKeptButtonFiresOnce)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    Button* loop = mounted.FindButton("AnimationWindowLoop");
    ASSERT_NE(loop, nullptr);
    const uint64 instance = loop->GetInstanceId();

    // One reconcile: a kept button wired again then has two handlers, and a click shows no change.
    mounted.Reconcile(ReplaceOnce(s_PristineLayout, "id=\"AnimationWindowRecord\"", "id=\"AnimationWindowRecordRenamed\""));

    ASSERT_EQ(mounted.FindButton("AnimationWindowLoop"), loop);
    ASSERT_EQ(loop->GetInstanceId(), instance);
    const bool loopBefore = mounted.Panel->GetTimelineState().loop;
    Click(*loop);
    EXPECT_NE(mounted.Panel->GetTimelineState().loop, loopBefore)
        << "one click toggled looping an even number of times: the reconcile wired the kept button again";
}

// A reconcile keeps the toolbar states the user set and the views it did not replace,
// so their selection and scroll stay.
TEST_F(AnimationPanelReconcileTests, AReconcileKeepsTheViewsAndToolbarValues)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    Button* loop = mounted.FindButton("AnimationWindowLoop");
    Button* stacked = mounted.FindButton("AnimationWindowCurvesStacked");
    ASSERT_NE(loop, nullptr);
    ASSERT_NE(stacked, nullptr);
    // Looping on: the layout's Loop button has no "active" class, so a replaced button
    // shows it only when the panel applies the state.
    if (!mounted.Panel->GetTimelineState().loop)
        Click(*loop);
    Click(*stacked);
    const bool looping = mounted.Panel->GetTimelineState().loop;
    ASSERT_TRUE(looping);
    ASSERT_TRUE(loop->HasClass("active"));
    ASSERT_TRUE(stacked->HasClass("active"));
    DopeSheetView* dopeSheet = mounted.Panel->GetDopeSheetView();
    CurvesGraphView* curves = mounted.Panel->GetCurvesGraphView();
    TreeView* properties = mounted.Panel->GetPropertiesTree();
    ASSERT_NE(dopeSheet, nullptr);
    ASSERT_NE(curves, nullptr);
    ASSERT_NE(properties, nullptr);
    const auto viewMode = curves->GetCurveViewMode();

    mounted.ReplaceElement("AnimationWindowLoop");

    Button* loopAfter = mounted.FindButton("AnimationWindowLoop");
    ASSERT_NE(loopAfter, nullptr);
    EXPECT_EQ(mounted.Panel->GetTimelineState().loop, looping);
    EXPECT_EQ(loopAfter->HasClass("active"), looping) << "the replaced Loop button does not show the looping state";
    EXPECT_TRUE(stacked->HasClass("active")) << "the kept Stacked button lost its state";
    EXPECT_EQ(mounted.Panel->GetDopeSheetView(), dopeSheet) << "the reconcile re-created the dope sheet";
    EXPECT_EQ(mounted.Panel->GetCurvesGraphView(), curves) << "the reconcile re-created the curves view";
    EXPECT_EQ(mounted.Panel->GetPropertiesTree(), properties) << "the reconcile re-created the properties tree";
    EXPECT_EQ(curves->GetCurveViewMode(), viewMode) << "the reconcile reset the curves view";
}

// A reconcile that replaces the properties search, then the panel's destruction: the destruction
// reads no destroyed search. An AddressSanitizer build reports it.
TEST_F(AnimationPanelReconcileTests, DestroyingThePanelAfterAReconcileReadsNoDestroyedElement)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    UIElement::WeakRef<> search = mounted.Panel->FindById<UIElement>("AnimationWindowPropertiesSearch"_sid);
    ASSERT_NE(search.Get(), nullptr);

    mounted.ReplaceElement("AnimationWindowPropertiesSearch");

    ASSERT_EQ(search.Get(), nullptr) << "the reconcile kept the search, so this test proves nothing";
    mounted.Manager.SetRoot(nullptr);
}

// A reconcile that removes the properties search, then a change of the search-bar focus outline:
// the change reaches no destroyed search. An AddressSanitizer build reports it.
TEST_F(AnimationPanelReconcileTests, AFocusOutlineChangeAfterTheSearchIsRemovedReadsNoDestroyedSearch)
{
    const TestUtils::ScopedTempDir userData(TestUtils::MakeUniqueTempDirectory("animation_panel_search_outline"));
    const ScopedEditorUserDataRoot userDataRoot(userData.Path());
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    UIElement::WeakRef<> search = mounted.Panel->FindById<UIElement>("AnimationWindowPropertiesSearch"_sid);
    ASSERT_NE(search.Get(), nullptr);

    mounted.Reconcile(ReplaceOnce(s_PristineLayout, "id=\"AnimationWindowPropertiesSearch\"",
                                  "id=\"AnimationWindowPropertiesSearchRenamed\""));

    ASSERT_EQ(search.Get(), nullptr) << "the reconcile kept the search, so this test proves nothing";
    const bool outline = EditorSearchBars::GetAccentFocusOutline();
    EditorSearchBars::SetAccentFocusOutline(!outline);
    EditorSearchBars::SetAccentFocusOutline(outline);
}

// A reconcile that replaces the properties search while a query filters the tree: the new search
// shows the query.
TEST_F(AnimationPanelReconcileTests, AReplacedSearchShowsTheQueryThatStillFilters)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    auto* search = dynamic_cast<SearchFieldWithFilter*>(mounted.Panel->FindById("AnimationWindowPropertiesSearch"_sid));
    ASSERT_NE(search, nullptr);
    const UIElement::WeakRef<SearchFieldWithFilter> searchRef = UIElement::MakeWeakRef(search);
    ASSERT_TRUE(search->GetField()->OnChar('k'));

    mounted.ReplaceElement("AnimationWindowPropertiesSearch");

    auto* replaced = dynamic_cast<SearchFieldWithFilter*>(mounted.Panel->FindById("AnimationWindowPropertiesSearch"_sid));
    ASSERT_NE(replaced, nullptr);
    ASSERT_EQ(searchRef.Get(), nullptr) << "the reconcile kept the search, so this test proves nothing";
    EXPECT_EQ(replaced->GetValue(), "k") << "the new search is empty while the query still filters the tree";
    EXPECT_FALSE(replaced->GetClearButton()->HasClass("hidden")) << "the new search offers no clear for its query";
}

// A reconcile that keeps the properties search keeps the field the control built and its query.
TEST_F(AnimationPanelReconcileTests, AKeptSearchKeepsItsFieldAndQuery)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    auto* search = dynamic_cast<SearchFieldWithFilter*>(mounted.Panel->FindById("AnimationWindowPropertiesSearch"_sid));
    ASSERT_NE(search, nullptr);
    TextField* field = search->GetField();
    ASSERT_TRUE(field->OnChar('k'));

    mounted.Reconcile(ReplaceOnce(s_PristineLayout, "id=\"AnimationWindowRecord\"", "id=\"AnimationWindowRecordRenamed\""));

    ASSERT_EQ(mounted.Panel->FindById("AnimationWindowPropertiesSearch"_sid), search) << "the reconcile replaced the search";
    EXPECT_EQ(search->GetField(), field);
    EXPECT_EQ(mounted.Panel->FindById("AnimationWindowPropertiesSearchField"_sid), field)
        << "the reconcile removed the field the control built";
    EXPECT_EQ(field->GetValue(), "k");
}

// The properties search is the shared search field: its query field shows the "Search" hint, and a
// typed query shows the clear button, which empties the query again.
TEST_F(AnimationPanelReconcileTests, ThePropertiesSearchIsTheSharedSearchWithItsHint)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    auto* search = dynamic_cast<SearchFieldWithFilter*>(mounted.Panel->FindById("AnimationWindowPropertiesSearch"_sid));
    ASSERT_NE(search, nullptr) << "the properties search is not the shared search field";
    TextField* field = search->GetField();
    ASSERT_EQ(mounted.Panel->FindById("AnimationWindowPropertiesSearchField"_sid), field);

    const Label* hint = nullptr;
    for (const auto& child : field->GetChildren())
    {
        if (child->HasClass("field-placeholder"))
            hint = dynamic_cast<const Label*>(child.get());
    }
    ASSERT_NE(hint, nullptr) << "the search shows no hint";
    EXPECT_EQ(hint->GetText(), "Search");

    ASSERT_TRUE(field->OnChar('k'));
    Button* clear = search->GetClearButton();
    ASSERT_NE(clear, nullptr);
    EXPECT_FALSE(clear->HasClass("hidden")) << "a typed query shows no clear button";
    Click(*clear);
    EXPECT_EQ(field->GetValue(), "");
    EXPECT_TRUE(clear->HasClass("hidden"));
}

// A reconcile that replaces a curve option field and keeps its drag label: a drag on the
// label changes the new field and reads no destroyed field.
TEST_F(AnimationPanelReconcileTests, AKeptDragLabelDragsTheReplacedField)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    UIElement* label = mounted.Panel->FindById("AnimationWindowNoiseFreqMinLabel"_sid);
    ASSERT_NE(label, nullptr);

    mounted.ReplaceElement("AnimationWindowNoiseFreqMin");

    ASSERT_EQ(mounted.Panel->FindById("AnimationWindowNoiseFreqMinLabel"_sid), label)
        << "the reconcile replaced the label, so this test proves nothing";
    auto* field = dynamic_cast<IntField*>(mounted.Panel->FindById("AnimationWindowNoiseFreqMin"_sid));
    ASSERT_NE(field, nullptr);
    const int before = field->GetValue();
    SendMouse(*label, kEventMouseDown, 0.0f, 0.0f, false);
    SendMouse(*label, kEventMouseMove, 100.0f, 0.0f, false);
    EXPECT_NE(field->GetValue(), before) << "the kept label does not drag the replaced field";
}

// A track marker dragged past the left edge of the timeline view stops at time 0, so the saved
// file loads again.
TEST_F(AnimationPanelReconcileTests, ATrackMarkerDraggedPastTheStartStopsAtZero)
{
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_marker_drag");
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "Marker.timeline";
    WriteText(path, R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": true,)"
                    R"( "markers": [{"time": 1.0, "name": "Hit"}]}]})");
    ASSERT_TRUE(mounted.Panel->OpenTimeline(path));
    TimeCompositeView* view = mounted.Panel->GetTimeCompositeView();
    ASSERT_NE(view, nullptr);

    // 100 px per second from x = 0, one 24 px row from y = 0: the marker is at x = 100.
    UILayoutAccess::SetLastLayoutRect(*view, 0.0f, 0.0f, 1000.0f, 200.0f);
    view->SetTimeRange(0.0f, 10.0f);
    view->SetHeaderOffset(0.0f);
    view->SetRowHeight(24.0f);
    // A press 3 px right of the marker, then a drag past the left edge.
    SendMouse(*view, kEventMouseDown, 103.0f, 12.0f, false);
    SendMouse(*view, kEventMouseMove, -50.0f, 12.0f, true);
    SendMouse(*view, kEventMouseUp, -50.0f, 12.0f, false);
    const bool saved = mounted.Panel->SaveCurrentTimeline();
    const nlohmann::json document = nlohmann::json::parse(ReadText(path), nullptr, false);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    ASSERT_TRUE(saved);
    ASSERT_TRUE(document.is_object()) << "the saved file is not JSON";
    const float time = document.at("tracks").at(0).at("markers").at(0).at("time").get<float>();
    EXPECT_NE(time, 1.0f) << "the drag did not move the marker, so this test proves nothing";
    EXPECT_EQ(time, 0.0f);
}
