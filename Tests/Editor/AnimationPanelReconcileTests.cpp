// The animation panel bound to its layout. Across a reconcile that destroys and creates elements, it
// holds no destroyed element, wires each new control once and keeps what was not replaced. A marker
// drag on its timeline view stops at time 0. Its properties search is the shared search field. Its
// timeline inspector keeps each boolean row's label beside the switch at the row's end. The first edit of
// a model's clip goes to an editable copy: the selected keys, the locks and pins and a running drag go on in it.

#include <gtest/gtest.h>

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Engine.h"
#include "Editor/DragDropPayloads.h"
#include "EditorContext.h"
#include "EditorContextMenu/InterceptableContextMenu.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileSystem.h"
#include "GltfTestFiles.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "InspectorLayoutFixture.h"
#include "Logger/Logger.h"
#include "Panels/DopeSheetView.h"
#include "Panels/Animation/AnimationWindowPanel.h"
#include "Panels/CurvesGraphView.h"
#include "Panels/LaneClipModel.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/RenameLayoutModal.h"
#include "Panels/TimeComposite/TimeCompositeModel.h"
#include "Panels/TimeComposite/TimeCompositeTimelineBridge.h"
#include "Panels/TimeComposite/TimeCompositeView.h"
#include "Panels/TimelineBarElement.h"
#include "Platform/Capabilities.h"
#include "Platform/Window.h"
#include "ScopedEditorUserDataRoot.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedReadOnlyFile.h"
#include "StagedTestPaths.h"
#include "TestLinks.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UIElementSearch.h"
#include "UI/Assets/UILayoutAsset.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/SearchFieldWithFilter.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/Controls/TreeView.h"
#include "UI/StyleProperties.h"
#include "UI/EditorSearchBars.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{
const std::filesystem::path kLayoutRelative = std::filesystem::path("UI") / "panels" / "AnimationWindowPanel.uxml";
const std::filesystem::path kStyleRelative = std::filesystem::path("UI") / "panels" / "AnimationWindowPanel.css";

// The boolean rows of the timeline inspector for an Audio track with a clip selected: five of the track, one of
// the clip.
constexpr std::array<const char*, 6> kTimelineToggleLabels{"Enabled",   "Imported",          "Loop Wrap",
                                                            "Use Blend", "Sync Linked Video", "Muted"};
// The default Inspector widths (20% of a 1280, 1440 and 1920 px window) and a wide panel, in logical px. The
// panel is padded as the Inspector pads its sections: the scroll content's padding, then the scrollbar.
constexpr std::array<uint32_t, 4> kInspectorWidths{255, 287, 383, 600};
constexpr float kPanelPaddingLeftPx = 8.0f;
constexpr float kPanelPaddingRightPx = 26.0f;
constexpr float kTolerancePx = 0.5f;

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

std::vector<AnimKeyframe> KeysOfClipFile(const std::filesystem::path& path)
{
    AnimationClip clip(GUID::Generate(), path);
    EXPECT_TRUE(clip.Load());
    return clip.GetChannels().empty() ? std::vector<AnimKeyframe>{} : clip.GetChannels().front().keys;
}

std::string ChannelsTextOfClipFile(const std::filesystem::path& path)
{
    const nlohmann::json document = nlohmann::json::parse(ReadText(path), nullptr, false);
    return document.is_object() ? document.value("channels", nlohmann::json()).dump(1) : "no clip file";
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

// Drags the label `text` of the stats bar 25 px to the left.
void DragStatsLabel(AnimationWindowPanel& panel, const std::string& text)
{
    Label* label = EditorTesting::FindLabel(*panel.FindById("AnimationWindowStatsBar"_sid), text);
    ASSERT_NE(label, nullptr) << "the stats bar has no label " << text;
    SendMouse(*label, kEventMouseDown, 10.0f, 5.0f, true);
    SendMouse(*label, kEventMouseMove, -15.0f, 5.0f, true);
    SendMouse(*label, kEventMouseUp, -15.0f, 5.0f, false);
}

// Drags the key at time 1 to time 1.2 in a view of 100 px per second. An import mirrors x, so its value is -1, at y = 110.
void DragKeyInCurves(CurvesGraphView& curves)
{
    UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
    curves.SetTimeRange(0.0f, 10.0f);
    curves.SetValueRange(-10.0f, 10.0f);
    SendMouse(curves, kEventMouseDown, 100.0f, 110.0f, true);
    SendMouse(curves, kEventMouseMove, 110.0f, 110.0f, true);
    SendMouse(curves, kEventMouseMove, 120.0f, 110.0f, true);
    SendMouse(curves, kEventMouseUp, 120.0f, 110.0f, false);
}

// Drags the keys at 1 s and 2 s of the first channel 0.1 s to the right.
void DragTwoKeysInDopeSheet(DopeSheetView& sheet)
{
    // 100 px per second from x = 0, one 24 px row from y = 0.
    UILayoutAccess::SetLastLayoutRect(sheet, 0.0f, 0.0f, 1000.0f, 200.0f);
    sheet.SetTimeRange(0.0f, 10.0f);
    sheet.SetRowTopOffset(0.0f);
    sheet.SetScrollOffset(0.0f);
    sheet.SetRowHeight(24.0f);
    sheet.SetTrackRows({{0, true}});
    // A box around the second key and the third, then a press on the third.
    SendMouse(sheet, kEventMouseDown, 50.0f, 1.0f, true);
    SendMouse(sheet, kEventMouseMove, 250.0f, 23.0f, true);
    SendMouse(sheet, kEventMouseUp, 250.0f, 23.0f, false);
    ASSERT_EQ(sheet.GetSelectedKeyframes().size(), 2u);
    SendMouse(sheet, kEventMouseDown, 200.0f, 8.0f, true);
    SendMouse(sheet, kEventMouseMove, 205.0f, 8.0f, true);
    SendMouse(sheet, kEventMouseMove, 210.0f, 8.0f, true);
    SendMouse(sheet, kEventMouseUp, 210.0f, 8.0f, false);
}

// A tree makes rows only for the height that it has. Gives `element` and all below it a rect.
void SetLayoutRectOfAll(UIElement& element, float width, float height)
{
    UILayoutAccess::SetLastLayoutRect(element, 0.0f, 0.0f, width, height);
    for (const auto& child : element.GetChildren())
        SetLayoutRectOfAll(*child, width, height);
}

// The button of the class `buttonClass` in the property row that shows `name`; null for no such row.
UIElement* FindPropertyRowButton(UIElement& tree, const std::string& name, const std::string& buttonClass)
{
    for (UIElement* row = EditorTesting::FindLabel(tree, name); row && row != &tree; row = row->GetParent())
        if (UIElement* button = InspectorLayoutTesting::FindByClass(row, buttonClass))
            return button;
    return nullptr;
}

// Moves the playhead to `x` by a drag with the middle button in the Dope Sheet, as one undo step.
void SeekInDopeSheet(DopeSheetView& sheet, float x)
{
    for (const EventId id : {kEventMouseDown, kEventMouseUp})
    {
        UIEvent e{};
        e.Id = id;
        e.Target = &sheet;
        e.CurrentTarget = &sheet;
        e.Button = 1;
        e.ButtonDown = id == kEventMouseDown;
        e.X = x;
        e.Y = 8.0f;
        sheet.DispatchEvent(e);
    }
}

// A click as the window delivers it. While the mark of a running event is set (UIElement::IsInEventDispatch), a handler
// posts the work that destroys its own button, such as a new list of tracks. So the button lives until the handlers end.
void Click(UIElement& element)
{
    UIManager* const window = element.GetOwnerManager();
    UIEvent e{};
    e.Id = kEventButtonClick;
    e.Target = &element;
    e.CurrentTarget = &element;
    UIElement::SetInEventDispatch(true);
    element.DispatchEvent(e);
    UIElement::SetInEventDispatch(false);
    if (window)
        window->GetDispatcher()->Drain();
}

std::filesystem::path s_AnsweredPath; // what the next file dialog answers

Button* FindButtonWithText(UIElement& root, const std::string& text)
{
    std::vector<Button*> buttons;
    EditorTesting::CollectAll<Button>(root, buttons);
    const auto hasText = [&text](const Button* button) { return button->GetText() == text; };
    const auto found = std::find_if(buttons.begin(), buttons.end(), hasText);
    return found == buttons.end() ? nullptr : *found;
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

    // One animation panel of `kind` as the root of its own UIManager, bound to the layout.
    struct MountedPanel
    {
        UIManager Manager{nullptr, &Assets()};
        AnimationWindowPanel* Panel = nullptr;
        UIElement SecondSubtree;

        explicit MountedPanel(AnimationWindowPanel::PanelKind kind = AnimationWindowPanel::PanelKind::Animation)
        {
            auto owned = std::make_unique<AnimationWindowPanel>(kind);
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

        // Makes the rows of the property tree in a height of 400 px. Below a manager the tree leaves that to the next frame,
        // which needs a graphics device, so it is out of the panel for this moment.
        void ShowPropertyRows()
        {
            TreeView& tree = *Panel->GetPropertiesTree();
            SetLayoutRectOfAll(tree, 300.0f, 400.0f);
            UIElement& parent = *tree.GetParent();
            std::unique_ptr<UIElement> taken = parent.TakeChild(&tree);
            taken->OnPostLayout();
            parent.AddChild(std::move(taken));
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

    // The question that the window shows now, or null. The window can hold more of them, which are hidden.
    static ConfirmActionModal* OpenQuestion(MountedPanel& mounted)
    {
        std::vector<ConfirmActionModal*> questions;
        EditorTesting::CollectAll<ConfirmActionModal>(*mounted.Manager.GetRootElement(), questions);
        const auto open = std::ranges::find_if(questions, &ConfirmActionModal::IsVisible);
        return open == questions.end() ? nullptr : *open;
    }

    static void PressKey(MountedPanel& mounted, int key)
    {
        mounted.Manager.FocusElement(mounted.FindButton("AnimationWindowSave"));
        UIEvent press;
        press.Id = kEventKeyDown;
        press.Key = key;
        mounted.Panel->OnEvent(press);
    }

    static void PressInsertKey(MountedPanel& mounted) { PressKey(mounted, Input::kKeyCode_K); }

    // Saves a timeline with one selected key to `first` and a copy of it to `second`. The window shows `first`.
    static void ShowTimelineWithASelectedKey(MountedPanel& mounted, const std::filesystem::path& first,
                                             const std::filesystem::path& second)
    {
        AnimationWindowPanel::PanelEditSnapshot edit;
        CompositeTrack& track = edit.CompositeModel.tracks.emplace_back();
        track.type = CompositeTrackType::Property;
        track.name = "Glow";
        track.valueKeys.emplace_back().time = 0.5f;
        edit.SelectedTimelineKeyType = CompositeTrackType::Property;
        edit.SelectedTimelineKeyTrack = 0u;
        edit.SelectedTimelineKey = 0u;
        mounted.Panel->ApplyPanelEditSnapshot(edit);
        s_AnsweredPath = first;
        Click(*mounted.FindButton("AnimationWindowSave"));
        ASSERT_FALSE(mounted.Panel->HasUnsavedChanges());
        ASSERT_NE(ReadText(first).find("0.5"), std::string::npos) << "the file has no key: " << ReadText(first);
        std::filesystem::copy_file(first, second);
    }

    // A panel with a timeline file open, or the file `name`, its asset menu and the history that its steps go to. The
    // files that the steps delete go to the system trash, as an editor delete does.
    struct OpenedTimelineFile
    {
        explicit OpenedTimelineFile(const char* name = "Rows.timeline") : File(Folder.Path() / name) {}

        static constexpr const char* kText =
            R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": true}]})";
        static constexpr const char* kOtherText = R"({"schemaVersion": 1, "tracks": []})";
        static constexpr const char* kClipText =
            R"({"version": 1, "channels": [{"keys": [{"time": 0.0}, {"time": 3.0}]}]})";

        const TestUtils::ScopedTempDir Folder{TestUtils::MakeUniqueTempDirectory("animation_asset_files")};
        const std::filesystem::path File;
        std::filesystem::path Shown;
        Platform::Window Window;
        EditorContext Context;
        Editor::UndoRedoService History;
        std::optional<MountedPanel> Mounted;

        void Open(const std::string& text = kText)
        {
            Context.MainWindow = &Window;
            Mounted.emplace();
            ASSERT_TRUE(Mounted->Bind());
            Mounted->Panel->SetContext(&Context);
            Mounted->Panel->SetUndoRedoService(&History);
            Mounted->Panel->SetOnRevealInAssetsPanel([this](const std::filesystem::path& path) { Shown = path; });
            WriteText(File, text);
            ASSERT_TRUE(Mounted->Panel->OpenAnimationAssetPath(File));
        }

        // Runs the row `title` of the panel's asset menu, with no menu on the screen.
        void RunMenuRow(const std::string& title)
        {
            std::optional<InterceptableContextMenu::Capture> menu;
            InterceptableContextMenu::SetInterceptor(
                [&menu](InterceptableContextMenu::Capture&& capture)
                {
                    menu = std::move(capture);
                    return true;
                });
            Button* button = Mounted->FindButton("AnimationWindowAnimationMenu");
            if (button)
                Click(*button);
            InterceptableContextMenu::SetInterceptor(nullptr);
            ASSERT_TRUE(menu) << "the asset menu did not open";
            for (const InterceptableContextMenu::CapturedItem& item : menu->Items)
                if (item.Path == title && item.Enabled)
                    return menu->Invoke(item.CommandId);
            FAIL() << "the asset menu has no enabled row " << title;
        }

        void Remove()
        {
            ASSERT_NO_FATAL_FAILURE(RunMenuRow("Remove"));
            ConfirmActionModal* question = OpenQuestion(*Mounted);
            ASSERT_NE(question, nullptr) << "the panel did not ask before the remove";
            Click(*FindButtonWithText(*question, "Remove"));
            ASSERT_FALSE(std::filesystem::exists(File));
        }

        // Types `name` as the answer to the row Rename... and confirms it.
        void Rename(const std::string& name)
        {
            ASSERT_NO_FATAL_FAILURE(RunMenuRow("Rename..."));
            auto* field = dynamic_cast<TextField*>(Mounted->Panel->FindById("rename-layout-name"_sid));
            Button* confirm = Mounted->FindButton("rename-layout-rename");
            ASSERT_TRUE(field && confirm) << "the panel did not ask for the name";
            field->SetValue(name);
            Click(*confirm);
        }
    };

    static inline std::filesystem::path s_Root;
    static inline std::string s_PristineLayout;
    static inline GUID s_LayoutGuid;
};

// Types `text` at the caret of the number or text field, as a keyboard does. The edit stays open: no Enter.
void TypeText(UIElement& field, const std::string& text)
{
    auto* editor = EditorTesting::FindFirst<TextInput>(field);
    ASSERT_NE(editor, nullptr);
    for (const char letter : text)
        ASSERT_TRUE(editor->OnChar(static_cast<unsigned char>(letter)));
}

// Types `text` in the place of what the field shows.
void TypeOver(UIElement& field, const std::string& text)
{
    auto* editor = EditorTesting::FindFirst<TextInput>(field);
    ASSERT_NE(editor, nullptr);
    editor->SetValueWithoutNotify("");
    TypeText(field, text);
}

void PressFieldKey(UIElement& field, int key)
{
    auto* editor = EditorTesting::FindFirst<TextInput>(field);
    ASSERT_NE(editor, nullptr);
    (void)editor->OnKey(key, 0, nullptr);
}

void PressEnter(UIElement& field)
{
    PressFieldKey(field, Input::kKeyCode_Enter);
}

// The keyboard goes to another element, which ends the typing as Enter does.
void LeaveField(UIElement& field)
{
    auto* editor = EditorTesting::FindFirst<TextInput>(field);
    ASSERT_NE(editor, nullptr);
    editor->OnFocusChanged(false);
}

// A clip with two moves. The first has keys at 1, 5 and 8 s with x = 10, 50 and 80, the second one key at 5 s with x = 70.
void WriteClipOfTwoMoves(const std::filesystem::path& path)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const size_t hips = clip.FindOrAddChannel(0u, "Hips", AnimPath::Translation);
    const size_t spine = clip.FindOrAddChannel(1u, "Spine", AnimPath::Translation);
    for (const float time : {1.0f, 5.0f, 8.0f})
    {
        ASSERT_TRUE(clip.AddKeyframe(hips, time));
        ASSERT_TRUE(clip.SetKeyframeComponentValue(hips, time, 0u, time * 10.0f));
    }
    ASSERT_TRUE(clip.AddKeyframe(spine, 5.0f));
    ASSERT_TRUE(clip.SetKeyframeComponentValue(spine, 5.0f, 0u, 70.0f));
    ASSERT_TRUE(clip.SaveToPath(path));
}

// The time and x of each key of the clip that `panel` shows, with '|' between two channels.
std::string ShownKeys(AnimationWindowPanel& panel)
{
    std::string text;
    for (const AnimChannel& channel : panel.GetCurvesGraphView()->GetClip()->GetChannels())
    {
        text += text.empty() ? "" : "| ";
        for (const AnimKeyframe& key : channel.keys)
            text += std::format("{}:{} ", key.time, key.translation[0]);
    }
    return text;
}

// A timeline with one property track with the name "Glow", and a clip set with one lane with the name "Attack".
AnimationWindowPanel::PanelEditSnapshot MakeTrackAndLane()
{
    AnimationWindowPanel::PanelEditSnapshot edit;
    CompositeTrack& track = edit.CompositeModel.tracks.emplace_back();
    track.type = CompositeTrackType::Property;
    track.name = "Glow";
    edit.LaneModel.lanes.emplace_back().name = "Attack";
    return edit;
}
} // namespace

namespace GameEngine::Platform
{
std::filesystem::path SaveFile(const std::filesystem::path&, const char*, const char*)
{
    return std::exchange(s_AnsweredPath, {});
}
} // namespace GameEngine::Platform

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

// The title shows the name of the open clip as UTF-8. On Windows a name outside the code page has no other text form.
TEST_F(AnimationPanelReconcileTests, TheTitleShowsANameInAnotherScript)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_title")};
    const std::string name = "\xE8\xB5\xB0\xE3\x82\x8B.anim";
    const std::filesystem::path path = dir.Path() / PathFromUtf8(name);
    WriteText(path, R"({"version": 1, "duration": 1.0, "channels": []})");
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(path));
    EXPECT_NE(mounted.Panel->GetTitle().find(name), std::string::npos) << mounted.Panel->GetTitle();
}

// Each command on the selected key gives a model's clip the keys that it gives an .anim file with the same content.
TEST_F(AnimationPanelReconcileTests, ACommandEditsTheSelectedKeyOfAModelsClip)
{
    struct Command
    {
        const char* Name;
        std::function<void(AnimationWindowPanel&)> Run;
    };
    const auto click = [](StringId button)
    { return [button](AnimationWindowPanel& panel) { Click(*panel.FindById(button)); }; };
    const Command commands[] = {
        {"Delete",
         [](AnimationWindowPanel& panel)
         {
             UIEvent press{};
             press.Id = kEventKeyDown;
             press.Key = Input::kKeyCode_Backspace;
             panel.OnEvent(press);
         }},
        {"Duplicate", click("AnimationWindowDuplicateKeyframe"_sid)},
        {"Ease", click("AnimationWindowEaseEase"_sid)},
        {"Tangent type",
         [](AnimationWindowPanel& panel)
         {
             UIElement* types = panel.FindById("AnimationWindowDefaultTangentDropdown"_sid);
             dynamic_cast<Dropdown&>(*types).SetSelectedValue("Flat");
         }},
        {"Drag of the time", [](AnimationWindowPanel& panel) { DragStatsLabel(panel, "T:"); }},
        {"Drag of the value", [](AnimationWindowPanel& panel) { DragStatsLabel(panel, "V:"); }},
        {"Paste",
         [](AnimationWindowPanel& panel)
         {
             for (const StringId button :
                  {"AnimationWindowCopy"_sid, "AnimationWindowNextFrame"_sid, "AnimationWindowPaste"_sid})
                 Click(*panel.FindById(button));
         }},
    };
    for (const Command& command : commands)
    {
        SCOPED_TRACE(command.Name);
        const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_command")};
        const std::filesystem::path model = dir.Path() / "Walk.glb";
        const std::filesystem::path file = dir.Path() / "Walk.anim";
        WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
        AnimationClip source(GUID::Generate(), model);
        ASSERT_TRUE(source.Load());
        Vector<uint8> bytes;
        ASSERT_TRUE(source.SaveToData(bytes));
        WriteText(file, std::string(bytes.begin(), bytes.end()));
        const std::string unedited = ChannelsTextOfClipFile(file);

        for (const std::filesystem::path& opened : {file, model})
        {
            MountedPanel mounted;
            ASSERT_TRUE(mounted.Bind());
            ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(opened));
            mounted.Panel->GetCurvesGraphView()->SelectKeyAtTime(0, 1.0f);
            ASSERT_EQ(mounted.Panel->GetCurvesGraphView()->GetSelectedKeyframes().size(), 1u);
            command.Run(*mounted.Panel);
            EXPECT_TRUE(mounted.Panel->GetCurvesGraphView()->GetClip()->IsEditable())
                << "the command changed the clip that every user of the model shares";
            ASSERT_TRUE(mounted.Panel->SaveCurrentClip());
        }
        const std::string expected = ChannelsTextOfClipFile(file);
        EXPECT_NE(expected, unedited) << "the command changes nothing, so this case proves nothing";
        EXPECT_EQ(ChannelsTextOfClipFile(dir.Path() / "Walk_anim_0.anim"), expected);
    }
}

// The first drag of keys in a model's clip moves them. The editable copy that the drag makes takes neither the drag nor
// the shown range away.
TEST_F(AnimationPanelReconcileTests, ADragInTheCurvesMovesAKeyOfAModelsClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_curve_drag")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(model));
    ASSERT_NE(mounted.Panel->GetCurvesGraphView(), nullptr);
    DragKeyInCurves(*mounted.Panel->GetCurvesGraphView());
    ASSERT_TRUE(mounted.Panel->SaveCurrentClip());

    const std::vector<AnimKeyframe> keys = KeysOfClipFile(dir.Path() / "Walk_anim_0.anim");
    ASSERT_EQ(keys.size(), 3u);
    EXPECT_FLOAT_EQ(keys[1].time, 1.2f);
}

// A lock and a pin on a track of a model's clip hold in the first drag: a locked key does not move, and a pinned curve
// keeps its place in the value range, so a drag to the side changes no value.
TEST_F(AnimationPanelReconcileTests, ALockAndAPinHoldInTheFirstDragOfAModelsClip)
{
    struct Case
    {
        const char* Button;
        float DraggedTime;
    };
    for (const Case& track : {Case{"tree-row-action-lock", 1.0f}, Case{"tree-row-action-pin", 1.2f}})
    {
        SCOPED_TRACE(track.Button);
        const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_track_state")};
        const std::filesystem::path model = dir.Path() / "Walk.glb";
        WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        TreeView* tree = mounted.Panel->GetPropertiesTree();
        ASSERT_NE(tree, nullptr);
        ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(model));
        mounted.Manager.GetDispatcher()->Drain();
        mounted.ShowPropertyRows();
        UIElement* button = FindPropertyRowButton(*tree, "Translation", track.Button);
        ASSERT_NE(button, nullptr);
        SendMouse(*button, kEventMouseDown, 0.0f, 0.0f, true);
        ASSERT_TRUE(button->HasClass("active"));

        DragKeyInCurves(*mounted.Panel->GetCurvesGraphView());
        ASSERT_TRUE(mounted.Panel->SaveCurrentClip());
        const std::vector<AnimKeyframe> keys = KeysOfClipFile(dir.Path() / "Walk_anim_0.anim");
        ASSERT_EQ(keys.size(), 3u);
        EXPECT_FLOAT_EQ(keys[1].time, track.DraggedTime);
        EXPECT_FLOAT_EQ(keys[1].translation[0], -1.0f);
        EXPECT_TRUE(button->HasClass("active"));
    }
}

// The same for two keys in the Dope Sheet, where the copy is made between the first key and the second. One undo takes
// the whole drag back.
TEST_F(AnimationPanelReconcileTests, ADragInTheDopeSheetMovesTwoKeysOfAModelsClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_dope_sheet_drag")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    mounted.Panel->SetUndoRedoService(&undo);
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(model));
    ASSERT_NO_FATAL_FAILURE(DragTwoKeysInDopeSheet(*mounted.Panel->GetDopeSheetView()));
    ASSERT_TRUE(mounted.Panel->SaveCurrentClip());

    const std::filesystem::path saved = dir.Path() / "Walk_anim_0.anim";
    const std::vector<AnimKeyframe> dragged = KeysOfClipFile(saved);
    ASSERT_EQ(dragged.size(), 3u);
    EXPECT_FLOAT_EQ(dragged[1].time, 1.1f);
    EXPECT_FLOAT_EQ(dragged[2].time, 2.1f);

    undo.Undo();
    ASSERT_TRUE(mounted.Panel->SaveCurrentClip());
    const std::vector<AnimKeyframe> undone = KeysOfClipFile(saved);
    ASSERT_EQ(undone.size(), 3u);
    EXPECT_FLOAT_EQ(undone[1].time, 1.0f);
    EXPECT_FLOAT_EQ(undone[2].time, 2.0f);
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
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(path));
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

// The timeline inspector of an Audio track with a clip selected, built through the Timeline panel. Each of its boolean
// rows keeps its label beside the switch, and the switch at the row's end, at every default Inspector width.
TEST_F(AnimationPanelReconcileTests, TheTimelineInspectorKeepsEachLabelBesideItsSwitch)
{
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_inspector_rows");
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "Rows.timeline";
    WriteText(path, R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": true}]})");
    const bool opened = mounted.Panel->OpenAnimationAssetPath(path);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    ASSERT_TRUE(opened) << "the timeline did not open";

    std::function<void(UIElement*)> build;
    mounted.Panel->SetOnTimelineInspectorRequested(
        [&build](const std::string&, std::function<void(UIElement*)> builder) { build = std::move(builder); });
    AnimationWindowPanel::PanelEditSnapshot snapshot;
    CompositeTrack& track = snapshot.CompositeModel.tracks.emplace_back();
    track.type = CompositeTrackType::Audio;
    track.name = "Music";
    track.clips.emplace_back().name = "Theme";
    snapshot.SelectedCompositeTrack = 0;
    snapshot.SelectedCompositeClip = 0;
    mounted.Panel->ApplyPanelEditSnapshot(snapshot);
    ASSERT_TRUE(build) << "the panel asked for no timeline inspector";

    auto inspector = std::make_unique<UIElement>();
    inspector->AddClass("inspector-panel");
    inspector->Style()
        .Set(Style::PaddingLeft, StyleLength::Px(kPanelPaddingLeftPx))
        .Set(Style::PaddingRight, StyleLength::Px(kPanelPaddingRightPx));
    build(inspector.get());
    std::array<UIElement*, kTimelineToggleLabels.size()> rows{};
    std::array<Toggle*, kTimelineToggleLabels.size()> switches{};
    for (size_t i = 0; i < kTimelineToggleLabels.size(); ++i)
    {
        rows[i] = EditorTesting::FindLabelRow(*inspector, kTimelineToggleLabels[i]);
        ASSERT_NE(rows[i], nullptr) << "the timeline inspector has no \"" << kTimelineToggleLabels[i] << "\" row";
        switches[i] = EditorTesting::FindFirst<Toggle>(*rows[i]);
        ASSERT_NE(switches[i], nullptr) << "\"" << kTimelineToggleLabels[i] << "\" has no switch";
    }

    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.UseEditorTheme = true;
    if (!fixture.Build(std::move(inspector)))
        GTEST_SKIP() << fixture.Diagnostic;
    for (const uint32_t width : kInspectorWidths)
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        for (size_t i = 0; i < kTimelineToggleLabels.size(); ++i)
        {
            SCOPED_TRACE(kTimelineToggleLabels[i]);
            const UIElement& row = *rows[i];
            const UIElement& labelCell = *EditorTesting::FindLabel(*rows[i], kTimelineToggleLabels[i])->GetParent();
            const UIElement& toggle = *switches[i];
            EXPECT_LT(toggle.GetLayoutY(), labelCell.GetLayoutY() + labelCell.GetLayoutHeight())
                << "the switch is under its label";
            EXPECT_GT(toggle.GetLayoutY() + toggle.GetLayoutHeight(), labelCell.GetLayoutY())
                << "the switch is over its label";
            EXPECT_NEAR(toggle.GetLayoutX() + toggle.GetLayoutWidth(), row.GetLayoutX() + row.GetLayoutWidth(),
                        kTolerancePx)
                << "the switch is not at the row's end";
        }
    }
}

namespace
{
constexpr const char* kNoiseButton = "AnimationWindowAddNoise";

// A clip with one move, with keys at 1, 2 and 3 s and with x = `value` in each key.
void WriteFlatClip(const std::filesystem::path& path, float value)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const size_t channel = clip.FindOrAddChannel(0u, "Hips", AnimPath::Translation);
    for (const float time : {1.0f, 2.0f, 3.0f})
    {
        ASSERT_TRUE(clip.AddKeyframe(channel, time));
        ASSERT_TRUE(clip.SetKeyframeComponentValue(channel, time, 0u, value));
    }
    ASSERT_TRUE(clip.SaveToPath(path));
}

// The channels of the clip that `panel` shows, as ChannelsTextOfClipFile gives those of a file.
std::string ShownChannelsText(AnimationWindowPanel& panel)
{
    Vector<uint8> bytes;
    EXPECT_TRUE(panel.GetCurvesGraphView()->GetClip()->SaveToData(bytes));
    return nlohmann::json::parse(bytes.begin(), bytes.end()).at("channels").dump(1);
}

// Presses the key at 2 s in a view of 100 px per second and moves the mouse `up` pixels up. Its value is about 1, at y = 90.
void DragFlatKeyInCurves(CurvesGraphView& curves, float up)
{
    UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
    curves.SetTimeRange(0.0f, 10.0f);
    curves.SetValueRange(-10.0f, 10.0f);
    SendMouse(curves, kEventMouseDown, 200.0f, 90.0f, true);
    if (up != 0.0f)
        SendMouse(curves, kEventMouseMove, 200.0f, 90.0f - up, true);
    SendMouse(curves, kEventMouseUp, 200.0f, 90.0f - up, false);
}

bool IsOptionsBarShown(AnimationWindowPanel& panel) { return !panel.FindById("AnimationWindowOptionsBar"_sid)->HasClass("hidden"); }

void PressPanelKey(AnimationWindowPanel& panel, int key, int mods = 0)
{
    UIEvent press{};
    press.Id = kEventKeyDown;
    press.Key = key;
    press.Mods = mods;
    panel.OnEvent(press);
}

// Selects the key at 2 s and opens the options of Noise, whose preview changes that key.
void OpenNoise(AnimationWindowPanel& panel)
{
    const std::string before = ShownChannelsText(panel);
    panel.GetCurvesGraphView()->SelectKeyAtTime(0, 2.0f);
    Click(*panel.FindById(HashStringId(kNoiseButton)));
    ASSERT_TRUE(IsOptionsBarShown(panel));
    ASSERT_NE(ShownChannelsText(panel), before) << "the preview changes nothing, so this case proves nothing";
}

SaveSceneChangesModal& QuestionOf(UIManager& window)
{
    return *EditorTesting::FindFirst<SaveSceneChangesModal>(*window.GetRootElement());
}
} // namespace

// The options of a curve tool belong to the clip that they were opened for. After the open of another clip, no way to end or
// change them writes the first clip into it.
TEST_F(AnimationPanelReconcileTests, TheCurveOptionsOfAClipNeverChangeAnotherOne)
{
    struct Way
    {
        const char* Name;
        std::function<void(AnimationWindowPanel&)> Run;
    };
    const Way ways[] = {
        {"Escape", [](AnimationWindowPanel& panel) { PressPanelKey(panel, Input::kKeyCode_Escape); }},
        {"another number",
         [](AnimationWindowPanel& panel)
         {
             UIElement& magnitude = *panel.FindById("AnimationWindowNoiseMagnitude"_sid);
             TypeOver(magnitude, "3");
             (void)EditorTesting::FindFirst<TextInput>(magnitude)->OnKey(Input::kKeyCode_Enter, 0, nullptr);
         }},
        {"the same button, for the open clip",
         [](AnimationWindowPanel& panel)
         {
             Click(*panel.FindById(HashStringId(kNoiseButton)));
             PressPanelKey(panel, Input::kKeyCode_Escape);
         }},
        {"Confirm", [](AnimationWindowPanel& panel) { Click(*panel.FindById("AnimationWindowNoiseConfirm"_sid)); }},
    };
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_options_other")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(first, 1.0f));
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(second, 50.0f));
    const std::string firstText = ChannelsTextOfClipFile(first);
    const std::string secondText = ChannelsTextOfClipFile(second);
    for (const Way& way : ways)
    {
        SCOPED_TRACE(way.Name);
        Editor::UndoRedoService undo;
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
        ASSERT_NO_FATAL_FAILURE(OpenNoise(panel));
        ASSERT_FALSE(panel.OpenAnimationAssetPath(second));
        QuestionOf(mounted.Manager).ChooseDontSave();
        ASSERT_EQ(ShownChannelsText(panel), secondText);
        EXPECT_FALSE(IsOptionsBarShown(panel));

        way.Run(panel);
        EXPECT_EQ(ShownChannelsText(panel), secondText);
        while (undo.CanUndo())
            undo.Undo();
        EXPECT_EQ(ShownChannelsText(panel), secondText);
        ASSERT_TRUE(panel.SaveCurrentClip());
        EXPECT_EQ(ChannelsTextOfClipFile(second), secondText);
        EXPECT_EQ(ChannelsTextOfClipFile(first), firstText);
        ASSERT_NO_FATAL_FAILURE(WriteFlatClip(second, 50.0f));
    }
}

// The question about a clip with open curve options: Save writes what the user sees, Don't Save writes nothing, and Cancel
// leaves the options and their preview.
TEST_F(AnimationPanelReconcileTests, TheAnswerAboutAClipWithOpenCurveOptions)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_options_answer")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(second, 50.0f));
    const std::string secondText = ChannelsTextOfClipFile(second);
    for (const std::string_view answer : {"Save", "Don't Save", "Cancel"})
    {
        SCOPED_TRACE(answer);
        ASSERT_NO_FATAL_FAILURE(WriteFlatClip(first, 1.0f));
        const std::string firstText = ChannelsTextOfClipFile(first);
        Editor::UndoRedoService undo;
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
        ASSERT_NO_FATAL_FAILURE(OpenNoise(panel));
        const std::string preview = ShownChannelsText(panel);
        ASSERT_FALSE(panel.OpenAnimationAssetPath(second));
        SaveSceneChangesModal& question = QuestionOf(mounted.Manager);
        if (answer == "Save")
            question.ChooseSave();
        else if (answer == "Cancel")
            question.ChooseCancel();
        else
            question.ChooseDontSave();

        EXPECT_EQ(ChannelsTextOfClipFile(first), answer == "Save" ? preview : firstText);
        EXPECT_EQ(ShownChannelsText(panel), answer == "Cancel" ? preview : secondText);
        EXPECT_EQ(IsOptionsBarShown(panel), answer == "Cancel");
        PressPanelKey(panel, Input::kKeyCode_Escape);
        EXPECT_EQ(ShownChannelsText(panel), answer == "Cancel" ? firstText : secondText);
        EXPECT_FALSE(panel.HasUnsavedChanges()) << "the window shows what the file has";
        EXPECT_EQ(ChannelsTextOfClipFile(second), secondText);
    }
}

// The preview of the curve options is one thing to undo: the first undo takes only the preview away and closes the options.
TEST_F(AnimationPanelReconcileTests, AnUndoTakesThePreviewOfTheCurveOptionsBeforeTheEarlierStep)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_options_undo")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(path, 1.0f));
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    panel.GetCurvesGraphView()->SelectKeyAtTime(0, 3.0f);
    const std::string start = ShownChannelsText(panel);
    PressPanelKey(panel, Input::kKeyCode_Backspace);
    const std::string edited = ShownChannelsText(panel);
    ASSERT_NE(edited, start);
    ASSERT_NO_FATAL_FAILURE(OpenNoise(panel));
    const std::string preview = ShownChannelsText(panel);
    EXPECT_FALSE(undo.HasHeldGesture()) << "the open options hold back the notice of a failed autosave";

    undo.Undo();
    EXPECT_EQ(ShownChannelsText(panel), edited);
    EXPECT_FALSE(IsOptionsBarShown(panel));
    undo.Redo();
    EXPECT_EQ(ShownChannelsText(panel), preview);
    undo.Undo();
    while (undo.CanUndo() && ShownChannelsText(panel) == edited)
        undo.Undo();
    EXPECT_EQ(ShownChannelsText(panel), start);
}

// An edit with open curve options keeps the preview as a step of its own and closes them. A number of the options or Escape
// does not take the edit back. A click on a key is no edit.
TEST_F(AnimationPanelReconcileTests, AnEditKeepsThePreviewOfTheCurveOptions)
{
    struct Edit
    {
        const char* Name;
        std::function<void(AnimationWindowPanel&)> Run;
    };
    const auto type = [](StringId field, const char* text)
    {
        return [field, text](AnimationWindowPanel& panel)
        {
            UIElement& typed = *panel.FindById(field);
            TypeOver(typed, text);
            EXPECT_FALSE(IsOptionsBarShown(panel)) << "the typing is no edit yet";
            EditorTesting::FindFirst<TextInput>(typed)->OnFocusChanged(false);
        };
    };
    const Edit edits[] = {
        {"a drag in the curves", [](AnimationWindowPanel& panel) { DragFlatKeyInCurves(*panel.GetCurvesGraphView(), 60.0f); }},
        {"a command", [](AnimationWindowPanel& panel) { Click(*panel.FindById("AnimationWindowEaseEase"_sid)); }},
        {"a paste",
         [](AnimationWindowPanel& panel)
         {
             const int shortcut = Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl;
             PressPanelKey(panel, Input::kKeyCode_C, shortcut);
             PressPanelKey(panel, Input::kKeyCode_V, shortcut);
         }},
        {"a drag of a region",
         [](AnimationWindowPanel& panel)
         {
             CurvesGraphView& curves = *panel.GetCurvesGraphView();
             curves.SetActiveTool(CurvesGraphView::CurveTool::Retime);
             curves.SetRetimeRegion({true, 0.0f, 3.0f});
             SendMouse(curves, kEventMouseDown, 300.0f, 20.0f, true);
             SendMouse(curves, kEventMouseMove, 250.0f, 20.0f, true);
             SendMouse(curves, kEventMouseUp, 250.0f, 20.0f, false);
         }},
        {"a drag of a label", [](AnimationWindowPanel& panel) { DragStatsLabel(panel, "V:"); }},
        {"a typed value", type("AnimationWindowStatsValue"_sid, "7")},
        {"a typed time", type("AnimationWindowStatsTime"_sid, "2.5")},
    };
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_options_edit")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(path, 1.0f));
    for (const Edit& edit : edits)
    {
        SCOPED_TRACE(edit.Name);
        Editor::UndoRedoService undo;
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
        const std::string start = ShownChannelsText(panel);
        ASSERT_NO_FATAL_FAILURE(OpenNoise(panel));
        const std::string preview = ShownChannelsText(panel);
        DragFlatKeyInCurves(*panel.GetCurvesGraphView(), 0.0f);
        EXPECT_TRUE(IsOptionsBarShown(panel)) << "a click closed the options";
        ASSERT_EQ(ShownChannelsText(panel), preview);

        edit.Run(panel);
        const std::string edited = ShownChannelsText(panel);
        ASSERT_NE(edited, preview) << "the edit changes nothing, so this case proves nothing";
        EXPECT_FALSE(IsOptionsBarShown(panel));
        PressPanelKey(panel, Input::kKeyCode_Escape);
        EXPECT_EQ(ShownChannelsText(panel), edited) << "Escape took the edit back";
        std::vector<std::string> undone;
        while (undo.CanUndo())
        {
            undo.Undo();
            if (undone.empty() ? ShownChannelsText(panel) != edited : ShownChannelsText(panel) != undone.back())
                undone.push_back(ShownChannelsText(panel));
        }
        EXPECT_EQ(undone, (std::vector<std::string>{preview, start}));
    }
}

// The buffer curve belongs to the clip that it was taken from, so Swap Buffer changes no other clip.
TEST_F(AnimationPanelReconcileTests, TheBufferCurveOfAClipNeverChangesAnotherOne)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_buffer_other")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(first, 1.0f));
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(second, 50.0f));
    const std::string secondText = ChannelsTextOfClipFile(second);
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
    Click(*panel.FindById("AnimationWindowBufferSnapshot"_sid));
    ASSERT_TRUE(panel.GetCurvesGraphView()->HasBufferSnapshot());

    ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
    Click(*panel.FindById("AnimationWindowSwapBuffer"_sid));
    EXPECT_EQ(ShownChannelsText(panel), secondText);
}

// A drag of the lattice begins from the keys of the open clip as they are now, also after another clip opened and after an
// undo or a command changed the keys below the lattice.
TEST_F(AnimationPanelReconcileTests, ALatticeDragBeginsFromTheKeysAsTheyAre)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_lattice_keys")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(first, 20.0f));
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(second, 50.0f));
    // Moves the point of the lattice at 2 s by 10 px, which is a value of 5, and returns the value of the key there.
    const auto dragLattice = [](AnimationWindowPanel& panel)
    {
        CurvesGraphView& curves = *panel.GetCurvesGraphView();
        SendMouse(curves, kEventMouseMove, 0.0f, 0.0f, false);
        const std::vector<CurvesGraphView::LatticeCP> points = curves.GetLatticePointsForTest();
        if (points.size() != 5u)
            return -1.0f;
        const float x = 100.0f * points[2].Time;
        const float y = 200.0f - 2.0f * points[2].Value;
        SendMouse(curves, kEventMouseDown, x, y, true);
        SendMouse(curves, kEventMouseMove, x, y - 10.0f, true);
        SendMouse(curves, kEventMouseUp, x, y - 10.0f, false);
        return curves.GetClip()->GetChannels()[0].keys[1].translation[0];
    };
    for (const std::string_view change : {"another clip", "an undo", "an undo without a selected key", "a command", "a drag of a key"})
    {
        SCOPED_TRACE(change);
        Editor::UndoRedoService undo;
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
        CurvesGraphView& curves = *panel.GetCurvesGraphView();
        // An open and an undo show another range, so each drag needs this one again: 100 px per second and 2 px per unit.
        const auto show = [&curves](std::vector<CurvesGraphView::SelectedKey> selected)
        {
            UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
            curves.SetTimeRange(0.0f, 10.0f);
            curves.SetValueRange(0.0f, 100.0f);
            curves.RestoreSelection(std::move(selected), 0, 0u);
        };
        const std::vector<CurvesGraphView::SelectedKey> allKeys{{0, 1.0f}, {0, 2.0f}, {0, 3.0f}};
        show(allKeys);
        Click(*panel.FindById("AnimationWindowBufferSnapshot"_sid));
        curves.SetActiveTool(CurvesGraphView::CurveTool::Lattice);
        if (change == "another clip")
        {
            ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
            show(allKeys);
            EXPECT_NEAR(dragLattice(panel), 55.0f, 0.1f);
            continue;
        }
        if (change == "a drag of a key")
        {
            // With 4 points no point of the lattice is above the key at 2 s. The drag moves the three keys up by 5.
            curves.SetLatticePointCount(4);
            SendMouse(curves, kEventMouseDown, 200.0f, 160.0f, true);
            SendMouse(curves, kEventMouseMove, 200.0f, 150.0f, true);
            SendMouse(curves, kEventMouseUp, 200.0f, 150.0f, false);
            const float value = curves.GetClip()->GetChannels()[0].keys[1].translation[0];
            ASSERT_GT(value, 21.0f) << "the drag changed nothing, so this case proves nothing";
            ASSERT_EQ(curves.GetLatticePointsForTest().size(), 4u);
            EXPECT_NEAR(curves.GetLatticePointsForTest()[1].Value, value, 0.1f);
            continue;
        }
        ASSERT_NEAR(dragLattice(panel), 25.0f, 0.1f);
        if (change == "an undo without a selected key")
            curves.ClearSelection();
        if (change == "a command")
            Click(*panel.FindById("AnimationWindowSwapBuffer"_sid));
        else
            undo.Undo();
        ASSERT_NEAR(curves.GetClip()->GetChannels()[0].keys[1].translation[0], 20.0f, 0.1f);
        show(change == "an undo without a selected key" ? std::vector<CurvesGraphView::SelectedKey>{} : allKeys);
        EXPECT_NEAR(dragLattice(panel), 25.0f, 0.1f);
    }
}

// A drag of a region and a drawn curve that still run when another clip opens end there and change no key of it.
TEST_F(AnimationPanelReconcileTests, AGestureThatRunsEndsWithItsClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_running_gesture")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(first, 20.0f));
    ASSERT_NO_FATAL_FAILURE(WriteFlatClip(second, 50.0f));
    const std::string secondText = ChannelsTextOfClipFile(second);
    for (const auto tool : {CurvesGraphView::CurveTool::Retime, CurvesGraphView::CurveTool::DrawCurve})
    {
        SCOPED_TRACE(tool == CurvesGraphView::CurveTool::Retime ? "a drag of a region" : "a drawn curve");
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
        CurvesGraphView& curves = *panel.GetCurvesGraphView();
        UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
        curves.SetTimeRange(0.0f, 10.0f);
        curves.SetValueRange(0.0f, 100.0f);
        curves.SetActiveTool(tool);
        curves.SetRetimeRegion({true, 0.0f, 3.0f});
        SendMouse(curves, kEventMouseDown, 300.0f, 20.0f, true);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
        ASSERT_EQ(ShownChannelsText(panel), secondText);
        curves.SetTimeRange(0.0f, 10.0f);
        SendMouse(curves, kEventMouseMove, 200.0f, 60.0f, true);
        SendMouse(curves, kEventMouseUp, 200.0f, 60.0f, false);
        EXPECT_EQ(ShownChannelsText(panel), secondText);
    }
}

// An edit of a clip that a model file holds makes a copy in a file of its own. A second copy keeps the first one.
TEST_F(AnimationPanelReconcileTests, ASecondCopyOfAModelsClipKeepsTheFirstOne)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_model_clip")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 30.0f, "{}"));
    std::filesystem::path copies[2];
    std::string first;
    for (std::filesystem::path& copy : copies)
    {
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(model));
        PressInsertKey(mounted);
        ASSERT_TRUE(mounted.Panel->HasUnsavedChanges()) << "the key made no edit, so this test proves nothing";
        ASSERT_TRUE(mounted.Panel->SaveCurrentClip());
        copy = mounted.Panel->GetCurrentAnimationPath();
        EXPECT_NE(mounted.Panel->GetTitle().find(copy.filename().string()), std::string::npos) << mounted.Panel->GetTitle();
        if (first.empty())
        {
            first = ReadText(copy) + "\n";
            WriteText(copy, first);
        }
    }
    EXPECT_NE(copies[0], copies[1]);
    EXPECT_TRUE(std::filesystem::is_regular_file(copies[1]));
    EXPECT_EQ(ReadText(copies[0]), first) << "the second copy replaced the first one";
}

// The copy has the name with a number, because an older copy has the first name. The user deletes the older copy before the
// first save. The save keeps the name that the window shows: a scene can still name the deleted file.
TEST_F(AnimationPanelReconcileTests, TheFirstSaveOfACopyKeepsItsNameWhileThatIsFree)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_model_clip_name")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    const std::filesystem::path older = dir.Path() / "Walk_anim_0.anim";
    WriteText(model, TestFiles::ClipGlb(3u, 30.0f, "{}"));
    WriteText(older, "an older copy");
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(model));
    PressInsertKey(mounted);
    const std::filesystem::path shown = mounted.Panel->GetCurrentAnimationPath();
    ASSERT_NE(shown, older);

    ASSERT_TRUE(std::filesystem::remove(older));
    Editor::TestStubs::LastSceneViewNotice().clear();
    ASSERT_TRUE(mounted.Panel->SaveCurrentClip());
    EXPECT_EQ(mounted.Panel->GetCurrentAnimationPath(), shown);
    EXPECT_FALSE(ReadText(shown).empty());
    EXPECT_FALSE(std::filesystem::exists(older)) << "the clip took the name of the deleted copy";
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "") << "nobody took the name of the copy";
}

// A scene still has the clip of a deleted copy. The next copy gets the name of that file, so the scene has to get its keys.
TEST_F(AnimationPanelReconcileTests, TheFirstSaveOfACopyReachesASceneWithTheDeletedCopyOfItsName)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_model_clip_again")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 30.0f, "{}"));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    const auto saveCopyWithKeyAt = [&](float time)
    {
        ASSERT_TRUE(panel.OpenAnimationAssetPath(model));
        panel.GetTimelineState().currentTime = time;
        PressInsertKey(mounted);
        ASSERT_TRUE(panel.SaveCurrentClip());
    };
    ASSERT_NO_FATAL_FAILURE(saveCopyWithKeyAt(0.01f));
    const std::filesystem::path copy = panel.GetCurrentAnimationPath();
    const GUID guid = Assets().ResolveAssetGuid(copy);
    const auto channelsOfScene = [guid]() -> std::string
    {
        const auto clip = std::dynamic_pointer_cast<AnimationClip>(Assets().LoadAssetAsync(guid).get());
        Vector<uint8> bytes;
        if (!clip || !clip->SaveToData(bytes))
            return "no clip";
        return nlohmann::json::parse(bytes.begin(), bytes.end()).at("channels").dump(1);
    };
    const auto heldByScene = Assets().LoadAssetAsync(guid).get();
    ASSERT_EQ(channelsOfScene(), ShownChannelsText(panel)) << "the scene has no clip, so this test proves nothing";

    ASSERT_TRUE(std::filesystem::remove(copy));
    ASSERT_NO_FATAL_FAILURE(saveCopyWithKeyAt(0.05f));
    ASSERT_EQ(panel.GetCurrentAnimationPath(), copy);
    EXPECT_EQ(channelsOfScene(), ShownChannelsText(panel)) << "the scene has the keys of the deleted copy";
}

// Two windows can have a copy of one clip, and both name it before one of them saves. The first save of a copy takes the next
// free name when its own is gone. Until then the copy has no file, so Remove does not offer the file of the other window.
TEST_F(AnimationPanelReconcileTests, TheFirstSaveOfACopyKeepsTheFileThatHasItsName)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_model_clip_twice")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 30.0f, "{}"));
    MountedPanel other;
    MountedPanel mounted;
    for (MountedPanel* window : {&other, &mounted})
    {
        ASSERT_TRUE(window->Bind());
        ASSERT_TRUE(window->Panel->OpenAnimationAssetPath(model));
        PressInsertKey(*window);
        ASSERT_EQ(window->Panel->GetCurrentAnimationPath().filename(), "Walk_anim_0.anim");
    }
    ASSERT_TRUE(other.Panel->SaveCurrentClip());
    const std::filesystem::path taken = other.Panel->GetCurrentAnimationPath();
    const std::string saved = ReadText(taken) + "\n";
    WriteText(taken, saved);

    AnimationWindowPanel& panel = *mounted.Panel;
    panel.RemoveCurrentAnimationAsset();
    std::vector<ConfirmActionModal*> questions;
    EditorTesting::CollectAll<ConfirmActionModal>(*mounted.Manager.GetRootElement(), questions);
    EXPECT_TRUE(std::ranges::none_of(questions, &ConfirmActionModal::IsVisible)) << "Remove asks about the file of the other window";
    Editor::TestStubs::LastSceneViewNotice().clear();
    ASSERT_TRUE(panel.SaveCurrentClip());
    EXPECT_EQ(ReadText(taken), saved) << "the save replaced the file of the other window";
    EXPECT_EQ(panel.GetCurrentAnimationPath(), dir.Path() / "Walk_anim_01.anim");
    EXPECT_FALSE(ReadText(panel.GetCurrentAnimationPath()).empty());
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Walk_anim_01.anim"), std::string::npos) << "no notice names the file";

    ASSERT_TRUE(panel.SaveCurrentClip());
    EXPECT_EQ(panel.GetCurrentAnimationPath(), dir.Path() / "Walk_anim_01.anim") << "the second save made one more file";
}

// Another program put a file in the place of the model's folder, so the copy gets no file there.
TEST_F(AnimationPanelReconcileTests, AFirstSaveOfACopyThatMakesNoFileSaysWhy)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_model_clip_no_folder")};
    const std::filesystem::path folder = dir.Path() / "Models";
    std::filesystem::create_directories(folder);
    WriteText(folder / "Walk.glb", TestFiles::ClipGlb(3u, 30.0f, "{}"));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(folder / "Walk.glb"));
    PressInsertKey(mounted);
    const std::filesystem::path shown = mounted.Panel->GetCurrentAnimationPath();
    std::filesystem::remove_all(folder);
    WriteText(folder, "a file");
    std::error_code error;
    ASSERT_FALSE(FileSystem::CreateNewFile(shown, error));

    Editor::TestStubs::LastSceneViewNotice().clear();
    EXPECT_FALSE(mounted.Panel->SaveCurrentClip());
    Editor::NoteSourceAssetSaved(shown);
    EXPECT_EQ(mounted.Panel->GetCurrentAnimationPath(), shown);
    EXPECT_TRUE(mounted.Panel->HasUnsavedChanges());
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find(FileSystem::SystemReason(error)), std::string::npos) << notice;
}

// A person removes the copy of a model's clip and makes a new one, which gets the same name. An undo and a redo of that Remove
// take the old file and leave the new copy, which has no file yet.
TEST_F(AnimationPanelReconcileTests, AnUnsavedCopyIsNotTheRemovedFileWithItsName)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_copy_of_removed")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 30.0f, "{}"));
    Editor::UndoRedoService history;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&history);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(model));
    PressInsertKey(mounted);
    ASSERT_TRUE(panel.SaveCurrentClip());
    const std::filesystem::path removed = panel.GetCurrentAnimationPath();
    panel.RemoveCurrentAnimationAsset();
    ConfirmActionModal* question = OpenQuestion(mounted);
    ASSERT_NE(question, nullptr);
    Click(*FindButtonWithText(*question, "Remove"));
    ASSERT_FALSE(std::filesystem::exists(removed));

    ASSERT_TRUE(panel.OpenAnimationAssetPath(model));
    const std::string start = ShownChannelsText(panel);
    panel.GetTimelineState().currentTime = 0.01f; // between the first two keys
    PressInsertKey(mounted);
    ASSERT_EQ(panel.GetCurrentAnimationPath(), removed) << "the new copy has another name, so this test proves nothing";
    const std::string edited = ShownChannelsText(panel);
    ASSERT_NE(edited, start) << "the key made no edit, so this test proves nothing";
    while (!std::filesystem::exists(removed) && history.CanUndo())
        history.Undo();
    ASSERT_TRUE(std::filesystem::exists(removed));
    const auto* asked = EditorTesting::FindFirst<SaveSceneChangesModal>(*mounted.Manager.GetRootElement());
    EXPECT_FALSE(asked && asked->IsVisible()) << "the undo opens the old file over the new copy";
    history.Redo();
    EXPECT_FALSE(std::filesystem::exists(removed));
    ASSERT_EQ(panel.GetCurrentAnimationPath(), removed) << "the redo closed the new copy";
    EXPECT_TRUE(panel.HasUnsavedChanges());
    while (history.CanRedo())
        history.Redo();
    EXPECT_EQ(ShownChannelsText(panel), edited) << "the edit of the new copy is lost";
}

// The answer Save before the open of another clip: when the save cannot write, the window keeps the clip and its changes.
TEST_F(AnimationPanelReconcileTests, ASaveThatFailsBeforeAnOpenKeepsTheClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_save_before_open")};
    const std::filesystem::path first = dir.Path() / "First.anim";
    const std::filesystem::path second = dir.Path() / "Second.anim";
    for (const std::filesystem::path& path : {first, second})
        ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    const std::string saved = ReadText(first);
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimation(first));
    mounted.Panel->GetCurvesGraphView()->SelectKeyAtTime(0, 5.0f);
    ASSERT_NO_FATAL_FAILURE(DragStatsLabel(*mounted.Panel, "V:"));
    ASSERT_TRUE(mounted.Panel->HasUnsavedChanges());
    const std::string edited = ShownKeys(*mounted.Panel);
    ASSERT_FALSE(mounted.Panel->OpenAnimation(second)) << "the open asked nothing";
    auto* question = EditorTesting::FindFirst<SaveSceneChangesModal>(*mounted.Panel);
    ASSERT_NE(question, nullptr);

    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(first);
        question->ChooseSave();
    }
    Editor::NoteSourceAssetSaved(first);
    EXPECT_EQ(mounted.Panel->GetCurrentAnimationPath(), first);
    EXPECT_TRUE(mounted.Panel->HasUnsavedChanges()) << "the changes are lost";
    EXPECT_EQ(ShownKeys(*mounted.Panel), edited);
    EXPECT_EQ(ReadText(first), saved);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("Animation Clip: cannot write"), std::string::npos) << notice;
    EXPECT_NE(notice.find("First.anim"), std::string::npos) << notice;
}

// The Save button on a timeline or a clip set that has no file yet writes what the window shows into the new file.
TEST_F(AnimationPanelReconcileTests, SaveOfANewTimelineOrClipSetWritesItsContent)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_save_new")};
    for (const bool isTimeline : {true, false})
    {
        SCOPED_TRACE(isTimeline ? "timeline" : "clip set");
        MountedPanel mounted(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                        : AnimationWindowPanel::PanelKind::ClipEditor);
        ASSERT_TRUE(mounted.Bind());
        mounted.Panel->ApplyPanelEditSnapshot(MakeTrackAndLane());
        ASSERT_TRUE(mounted.Panel->HasUnsavedChanges());
        Button* save = mounted.FindButton("AnimationWindowSave");
        ASSERT_NE(save, nullptr);

        const std::filesystem::path path = dir.Path() / (isTimeline ? "New.timeline" : "New.clipset");
        s_AnsweredPath = path;
        Click(*save);

        const std::string written = ReadText(path);
        EXPECT_NE(written.find(isTimeline ? "Glow" : "Attack"), std::string::npos) << written;
        EXPECT_FALSE(mounted.Panel->HasUnsavedChanges());
        Click(*save);
        EXPECT_EQ(ReadText(path), written) << "the window does not show what the file has";
    }
}

// The save shortcut saves what the window shows, as the Save button does.
TEST_F(AnimationPanelReconcileTests, TheSaveShortcutSavesTheShownTimeline)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_save_shortcut")};
    const std::filesystem::path path = dir.Path() / "Open.timeline";
    WriteText(path, Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{}).dump());
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(path));
    mounted.Panel->ApplyPanelEditSnapshot(MakeTrackAndLane());
    mounted.Manager.FocusElement(mounted.FindButton("AnimationWindowSave"));

    UIEvent press;
    press.Id = kEventKeyDown;
    press.Key = Input::kKeyCode_S;
    press.Mods = (Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl) | Input::kModShift;
    mounted.Panel->OnEvent(press);

    EXPECT_NE(ReadText(path).find("Glow"), std::string::npos) << ReadText(path);
    EXPECT_FALSE(mounted.Panel->HasUnsavedChanges());
}

// The New button asks before it replaces unsaved work.
TEST_F(AnimationPanelReconcileTests, ANewFileDoesNotDropUnsavedChanges)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_new_unsaved")};
    for (const bool isTimeline : {true, false})
    {
        SCOPED_TRACE(isTimeline ? "timeline" : "clip set");
        const std::filesystem::path open = dir.Path() / (isTimeline ? "Open.timeline" : "Open.clipset");
        WriteText(open, (isTimeline ? Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{})
                                    : SerializeLaneClipModel(LaneClipModel{}))
                            .dump());
        MountedPanel mounted(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                        : AnimationWindowPanel::PanelKind::ClipEditor);
        ASSERT_TRUE(mounted.Bind());
        ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(open));
        mounted.Panel->ApplyPanelEditSnapshot(MakeTrackAndLane());
        Button* newFile = mounted.FindButton("AnimationWindowNewAnimation");
        ASSERT_NE(newFile, nullptr);

        s_AnsweredPath = dir.Path() / (isTimeline ? "New.timeline" : "New.clipset");
        Click(*newFile);

        EXPECT_TRUE(mounted.Panel->HasUnsavedChanges()) << "the changes are lost";
        EXPECT_FALSE(s_AnsweredPath.empty()) << "the window took a name before it asked about the changes";
        auto* question = EditorTesting::FindFirst<SaveSceneChangesModal>(*mounted.Panel);
        ASSERT_NE(question, nullptr);
        s_AnsweredPath = dir.Path() / "missing" / s_AnsweredPath.filename();
        Editor::TestStubs::LastSceneViewNotice().clear();
        question->ChooseDontSave();
        EXPECT_TRUE(mounted.Panel->HasUnsavedChanges()) << "a new file that cannot be written took the place of the open one";
        const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
        EXPECT_NE(notice.find("was not created in the folder \"missing\""), std::string::npos) << notice;
        EXPECT_TRUE(isTimeline ? mounted.Panel->SaveCurrentTimeline() : mounted.Panel->SaveCurrentClipSet());
        EXPECT_NE(ReadText(open).find(isTimeline ? "Glow" : "Attack"), std::string::npos)
            << "the save went into another file: " << ReadText(open);
    }
    s_AnsweredPath.clear();
}

// A star in the title and beside the Save button says that a file has unsaved changes. It goes with that file, and the title
// names the next one.
TEST_F(AnimationPanelReconcileTests, TheUnsavedStarGoesWithItsFile)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_unsaved_star")};
    for (const bool isTimeline : {true, false})
        for (const bool isNew : {false, true})
        {
            SCOPED_TRACE(std::format("{} {}", isNew ? "New" : "an open", isTimeline ? "timeline" : "clip set"));
            const std::string extension = isTimeline ? ".timeline" : ".clipset";
            const std::filesystem::path first = dir.Path() / ("First" + extension);
            const std::filesystem::path second = dir.Path() / ((isNew ? "New" : "Second") + extension);
            for (const std::filesystem::path& path : {first, second})
                WriteText(path, (isTimeline ? Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{})
                                            : SerializeLaneClipModel(LaneClipModel{})).dump());
            MountedPanel mounted(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                            : AnimationWindowPanel::PanelKind::ClipEditor);
            ASSERT_TRUE(mounted.Bind());
            AnimationWindowPanel& panel = *mounted.Panel;
            const auto hasStar = [&panel]
            { return !panel.FindById("AnimationWindowUnsavedIndicator"_sid)->HasClass("hidden"); };
            ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
            EXPECT_FALSE(hasStar());
            panel.ApplyPanelEditSnapshot(MakeTrackAndLane());
            ASSERT_TRUE(hasStar());

            s_AnsweredPath = second;
            if (isNew)
                Click(*mounted.FindButton("AnimationWindowNewAnimation"));
            else
                ASSERT_FALSE(panel.OpenAnimationAssetPath(second));
            auto* question = EditorTesting::FindFirst<SaveSceneChangesModal>(panel);
            ASSERT_NE(question, nullptr);
            question->ChooseDontSave();
            ASSERT_FALSE(panel.HasUnsavedChanges());
            EXPECT_FALSE(hasStar()) << "the star of the first file stays";
            EXPECT_TRUE(panel.GetTitle().ends_with(second.filename().string())) << panel.GetTitle();
        }
    s_AnsweredPath.clear();
}

// The part of the window in the question before a quit: it names each changed file, saves them all, and gives the reason for
// one that is not saved.
TEST_F(AnimationPanelReconcileTests, AQuitCanSaveOrDiscardTheUnsavedFiles)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_quit")};
    const std::filesystem::path boss = dir.Path() / "Boss.timeline";
    const std::string old = Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{}).dump();
    WriteText(boss, old);
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(boss));
    EXPECT_TRUE(panel.UnsavedDocumentNames().empty());
    panel.ApplyPanelEditSnapshot(MakeTrackAndLane());
    EXPECT_EQ(panel.UnsavedDocumentNames(), std::vector<std::string>{"Boss.timeline"});

    int saves = 0;
    std::vector<std::string> texts;
    Editor::TestStubs::LastSceneViewNotice().clear();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(boss);
        panel.SaveUnsavedDocuments(&panel, [&texts](std::vector<std::string> notSaved) { texts = std::move(notSaved); });
    }
    Editor::NoteSourceAssetSaved(boss);
    ASSERT_EQ(texts.size(), 1u) << "the quit goes on after a save that failed";
    EXPECT_NE(texts[0].find("Boss.timeline"), std::string::npos) << texts[0];
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "") << "the question before the quit has the text already";
    EXPECT_TRUE(panel.HasUnsavedChanges());
    ASSERT_FALSE(panel.OpenAnimationAssetPath(boss)) << "the open asked nothing";
    const auto* question = EditorTesting::FindFirst<SaveSceneChangesModal>(panel);
    ASSERT_NE(question, nullptr);
    panel.SaveUnsavedDocuments(&panel, [&saves](const std::vector<std::string>& notSaved) { saves += notSaved.empty(); });
    EXPECT_EQ(saves, 1);
    EXPECT_FALSE(question->IsVisible()) << "an answer opens a file of the closed project";
    EXPECT_NE(ReadText(boss).find("Glow"), std::string::npos) << ReadText(boss);
    EXPECT_TRUE(panel.UnsavedDocumentNames().empty());

    const std::string saved = ReadText(boss);
    panel.ApplyPanelEditSnapshot({});
    ASSERT_FALSE(panel.OpenAnimationAssetPath(boss)) << "the open asked nothing";
    panel.DiscardUnsavedDocuments();
    EXPECT_FALSE(question->IsVisible()) << "an answer opens a file of the closed project";
    EXPECT_TRUE(panel.UnsavedDocumentNames().empty());
    EXPECT_FALSE(panel.SaveCurrentTimeline()) << "the discarded timeline is still open";
    EXPECT_EQ(ReadText(boss), saved);
}

// A number in the Inspector of a timeline changes the timeline while the user types, before Enter. From the first letter
// it is an unsaved change. Enter after a save brings nothing new, so the timeline stays saved.
TEST_F(AnimationPanelReconcileTests, ATypedNumberOfATimelineIsAnUnsavedChange)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_typed_number")};
    const std::filesystem::path path = dir.Path() / "Boss.timeline";
    TimeCompositeModel model;
    CompositeTrack& track = model.tracks.emplace_back();
    track.type = CompositeTrackType::Audio;
    track.clips.emplace_back().outTime = 1.0f;
    WriteText(path, Editor::SaveTimelineDocumentFromCompositeModel(model).dump());
    Editor::UndoRedoService undo;
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    std::function<void(UIElement*)> build;
    panel.SetOnTimelineInspectorRequested(
        [&build](const std::string&, std::function<void(UIElement*)> builder) { build = std::move(builder); });
    AnimationWindowPanel::PanelEditSnapshot shown;
    shown.CompositeModel = model;
    shown.SelectedCompositeTrack = 0;
    shown.SelectedCompositeClip = 0;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    panel.ApplyPanelEditSnapshot(shown);
    ASSERT_TRUE(build) << "the panel asked for no timeline inspector";
    ASSERT_TRUE(panel.SaveCurrentTimeline());
    UIElement inspector;
    build(&inspector);
    UIElement* row = EditorTesting::FindLabelRow(inspector, "Offset");
    ASSERT_NE(row, nullptr);
    auto* offset = EditorTesting::FindFirst<FloatField>(*row);
    ASSERT_NE(offset, nullptr);
    const auto savedOffset = [&path]
    {
        TimeCompositeModel saved;
        const nlohmann::json document = nlohmann::json::parse(ReadText(path), nullptr, false);
        EXPECT_TRUE(Editor::LoadCompositeModelFromTimelineDocument(document, saved, nullptr)) << document;
        return saved.tracks.empty() || saved.tracks[0].clips.empty() ? -1.0f : saved.tracks[0].clips[0].offsetOnTimeline;
    };
    ASSERT_FALSE(panel.HasUnsavedChanges());

    ASSERT_NO_FATAL_FAILURE(TypeOver(*offset, "7"));
    EXPECT_TRUE(panel.HasUnsavedChanges()) << "a quit drops the number without a question";
    ASSERT_TRUE(panel.SaveCurrentTimeline());
    EXPECT_FLOAT_EQ(savedOffset(), 7.0f);
    ASSERT_FALSE(panel.HasUnsavedChanges());

    ASSERT_NO_FATAL_FAILURE(PressEnter(*offset));
    EXPECT_FALSE(panel.HasUnsavedChanges()) << "Enter after the save changed nothing, and the timeline is marked again";
    ASSERT_NO_FATAL_FAILURE(TypeOver(*offset, "8"));
    EXPECT_TRUE(panel.HasUnsavedChanges());
}

// The time and the value of a key change the clip while the user types. From the first letter each is an unsaved change.
// The clip of a model file goes into an editable copy first, so the question names the file that a save writes.
TEST_F(AnimationPanelReconcileTests, ATypedNumberOfAClipIsAnUnsavedChange)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_typed_number")};
    for (const bool isModel : {false, true})
    {
        for (const bool isTime : {true, false})
        {
            const std::string name = std::string(isModel ? "Model" : "AnimationFile") + (isTime ? "Time" : "Value");
            SCOPED_TRACE(name);
            const std::filesystem::path folder = dir.Path() / name;
            std::filesystem::create_directories(folder);
            const std::filesystem::path model = folder / "Walk.glb";
            WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
            std::filesystem::path path = model;
            if (!isModel)
            {
                path = folder / "Walk.anim";
                AnimationClip source(GUID::Generate(), model);
                ASSERT_TRUE(source.Load());
                AnimationClip clip(GUID::Generate(), path);
                clip.CopyFrom(source);
                ASSERT_TRUE(clip.SaveToPath(path));
            }
            Editor::UndoRedoService undo;
            MountedPanel mounted;
            ASSERT_TRUE(mounted.Bind());
            AnimationWindowPanel& panel = *mounted.Panel;
            panel.SetUndoRedoService(&undo);
            ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
            ASSERT_NE(panel.GetCurvesGraphView(), nullptr);
            panel.GetCurvesGraphView()->SelectKeyAtTime(0, 1.0f);
            UIElement* field = panel.FindById(isTime ? "AnimationWindowStatsTime"_sid : "AnimationWindowStatsValue"_sid);
            ASSERT_NE(field, nullptr);
            ASSERT_FALSE(panel.HasUnsavedChanges());

            ASSERT_NO_FATAL_FAILURE(TypeOver(*field, "3"));
            const std::filesystem::path saved = isModel ? folder / "Walk_anim_0.anim" : path;
            EXPECT_EQ(panel.UnsavedDocumentNames(), std::vector<std::string>{saved.filename().string()});
            ASSERT_NO_FATAL_FAILURE(TypeText(*field, "5"));
            ASSERT_TRUE(panel.SaveCurrentClip());

            AnimationClip written(GUID::Generate(), saved);
            ASSERT_TRUE(written.Load());
            const std::vector<AnimKeyframe>& keys = written.GetChannels().at(0).keys;
            ASSERT_EQ(keys.size(), 3u);
            EXPECT_FLOAT_EQ(isTime ? keys[2].time : keys[1].translation[0], 35.0f);
            ASSERT_NO_FATAL_FAILURE(PressEnter(*field));
            EXPECT_FALSE(panel.HasUnsavedChanges()) << "Enter after the save changed nothing, and the clip is marked again";
        }
    }
}

// The number that a person types goes to the selected key at each letter, also when a half-typed time meets another key.
// All letters up to Enter are one undo step, and Escape brings the old number back.
TEST_F(AnimationPanelReconcileTests, ATypedNumberChangesOnlyTheSelectedKeyAsOneStep)
{
    using Key = CurvesGraphView::SelectedKey;
    const StringId time = "AnimationWindowStatsTime"_sid;
    const StringId value = "AnimationWindowStatsValue"_sid;
    const std::string start = "1:10 5:50 8:80 | 5:70 ";
    struct Case
    {
        const char* Name;
        StringId Field;
        std::vector<Key> Selected;
        const char* Typed;
        int EndKey;
        std::string Keys;
    };
    const Case cases[] = {
        {"a key before", time, {{0, 5.0f}}, "12", Input::kKeyCode_Enter, "1:10 8:80 12:50 | 5:70 "},
        {"a key after", time, {{0, 1.0f}}, "82", Input::kKeyCode_Enter, "5:50 8:80 82:10 | 5:70 "},
        {"the time of another key", time, {{0, 5.0f}}, "8", Input::kKeyCode_Enter, "1:10 8:50 8:80 | 5:70 "},
        {"a time before the start", time, {{0, 5.0f}}, "-2", Input::kKeyCode_Enter, "0:50 1:10 8:80 | 5:70 "},
        {"a calculation", time, {{0, 5.0f}}, "5+1", Input::kKeyCode_Enter, "1:10 6:50 8:80 | 5:70 "},
        {"a negative value", value, {{0, 5.0f}}, "-12", Input::kKeyCode_Enter, "1:10 5:-12 8:80 | 5:70 "},
        {"Escape from a time", time, {{0, 5.0f}}, "12", Input::kKeyCode_Escape, start},
        {"Escape from a value", value, {{0, 5.0f}}, "-12", Input::kKeyCode_Escape, start},
        {"two selected keys", time, {{0, 5.0f}, {0, 8.0f}}, "12", Input::kKeyCode_Enter, start},
    };
    for (const Case& typed : cases)
    {
        SCOPED_TRACE(typed.Name);
        const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_typed_key")};
        const std::filesystem::path path = dir.Path() / "Walk.anim";
        ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
        Editor::UndoRedoService undo;
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
        CurvesGraphView& curves = *panel.GetCurvesGraphView();
        curves.SelectKeyAtTime(typed.Selected[0].Channel, typed.Selected[0].KeyTime); // the bar shows its numbers
        if (typed.Selected.size() > 1u)
            curves.RestoreSelection(typed.Selected, 0, 0u);
        const size_t stepsBefore = undo.GetUndoCount();
        UIElement& field = *panel.FindById(typed.Field);

        ASSERT_NO_FATAL_FAILURE(TypeOver(field, typed.Typed));
        ASSERT_NO_FATAL_FAILURE(PressFieldKey(field, typed.EndKey));
        EXPECT_EQ(ShownKeys(panel), typed.Keys);
        const bool isChanged = typed.Keys != start;
        EXPECT_EQ(undo.GetUndoCount(), stepsBefore + (isChanged ? 1u : 0u));
        if (!isChanged)
        {
            EXPECT_FALSE(panel.HasUnsavedChanges()) << "the clip has what its file has";
            EXPECT_FLOAT_EQ(dynamic_cast<FloatField&>(field).GetValue(), typed.Field == time ? 5.0f : 50.0f);
            continue;
        }

        undo.Undo();
        EXPECT_EQ(ShownKeys(panel), start);
        ASSERT_EQ(curves.GetSelectedKeyframes().size(), 1u);
        EXPECT_FLOAT_EQ(curves.GetSelectedKeyframes()[0].KeyTime, typed.Selected[0].KeyTime);
        undo.Redo();
        EXPECT_EQ(ShownKeys(panel), typed.Keys);
    }
}

// The key follows the drag of a label to its last place, in one undo step. Escape and an undo during the drag bring the
// number back, and the pointer over the label moves the key no more.
TEST_F(AnimationPanelReconcileTests, ADragOfALabelIsOneStepOrNothing)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_label_cancel")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    panel.GetCurvesGraphView()->RestoreSelection({{0, 5.0f}}, 0, 0u);
    const std::string start = ShownKeys(panel);
    const size_t stepsBefore = undo.GetUndoCount();
    Label* label = EditorTesting::FindLabel(*panel.FindById("AnimationWindowStatsBar"_sid), "T:");
    ASSERT_NE(label, nullptr);

    for (const bool isEscape : {true, false})
    {
        SCOPED_TRACE(isEscape);
        SendMouse(*label, kEventMouseDown, 10.0f, 5.0f, true);
        mounted.Manager.CaptureMouse(label); // the press asks for it, and only a press that the manager sent gets it
        SendMouse(*label, kEventMouseMove, -90.0f, 5.0f, true);
        ASSERT_NE(ShownKeys(panel), start);
        if (isEscape)
            EXPECT_TRUE(mounted.Manager.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
        else
            undo.Undo();
        SendMouse(*label, kEventMouseMove, 60.0f, 5.0f, !isEscape);
        EXPECT_EQ(ShownKeys(panel), start);
        EXPECT_EQ(undo.GetUndoCount(), stepsBefore);
    }

    SendMouse(*label, kEventMouseDown, 10.0f, 5.0f, true);
    SendMouse(*label, kEventMouseMove, -40.0f, 5.0f, true);
    SendMouse(*label, kEventMouseMove, -90.0f, 5.0f, true);
    SendMouse(*label, kEventMouseUp, -90.0f, 5.0f, false);
    EXPECT_NEAR(panel.GetCurvesGraphView()->GetClip()->GetChannels()[0].keys[1].time, 4.0f, 1e-3f);
    EXPECT_EQ(undo.GetUndoCount(), stepsBefore + 1u);
    undo.Undo();
    EXPECT_EQ(ShownKeys(panel), start);

    // An undo between the press and the first move gives the key another number than the one of the press.
    ASSERT_NO_FATAL_FAILURE(TypeOver(*panel.FindById("AnimationWindowStatsTime"_sid), "3"));
    ASSERT_NO_FATAL_FAILURE(PressEnter(*panel.FindById("AnimationWindowStatsTime"_sid)));
    SendMouse(*label, kEventMouseDown, 10.0f, 5.0f, true);
    undo.Undo();
    SendMouse(*label, kEventMouseMove, 20.0f, 5.0f, true);
    EXPECT_EQ(ShownKeys(panel), start);
}

// The automatic tangents of a curve turn with a typed number, as they do in a drag. Escape turns them back.
TEST_F(AnimationPanelReconcileTests, ATypedKeyNumberTurnsTheAutomaticTangents)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_typed_tangent")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    AnimationClip clip(GUID::Generate(), path);
    const size_t channel = clip.FindOrAddChannel(0u, "Hips", AnimPath::Translation);
    ASSERT_TRUE(clip.SetChannelInterpolation(channel, AnimInterp::CubicSpline));
    for (const float time : {1.0f, 2.0f, 3.0f})
    {
        ASSERT_TRUE(clip.AddKeyframe(channel, time));
        ASSERT_TRUE(clip.SetKeyframeComponentValue(channel, time, 0u, time > 1.0f ? 10.0f : 0.0f));
        for (const bool incoming : {false, true})
            ASSERT_TRUE(clip.SetKeyframeTangentType(channel, time, 0u, incoming, AnimTangentType::Auto));
    }
    ASSERT_TRUE(clip.SaveToPath(path));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    const auto middleTangent = [&]
    { return panel.GetCurvesGraphView()->GetClip()->GetChannels()[channel].keys[1].outTangent[0]; };
    const float before = middleTangent();
    panel.GetCurvesGraphView()->RestoreSelection({{0, 3.0f}}, 0, 0u);
    UIElement& field = *panel.FindById("AnimationWindowStatsValue"_sid);

    ASSERT_NO_FATAL_FAILURE(TypeOver(field, "20"));
    EXPECT_FLOAT_EQ(middleTangent(), 10.0f) << "the slope from 0 at 1 s to 20 at 3 s";
    ASSERT_NO_FATAL_FAILURE(PressFieldKey(field, Input::kKeyCode_Escape));
    EXPECT_FLOAT_EQ(middleTangent(), before);
}

// An undo and a press on another key each end the typing first: the typed number is a step of its own and stays with its
// key. The same number again is no edit, so it makes no copy of a model's clip.
TEST_F(AnimationPanelReconcileTests, TheTypingOfANumberEndsWithItsKey)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_typing_ends")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    CurvesGraphView& curves = *panel.GetCurvesGraphView();
    UIElement& field = *panel.FindById("AnimationWindowStatsTime"_sid);
    curves.RestoreSelection({{0, 5.0f}}, 0, 0u);
    ASSERT_NO_FATAL_FAILURE(TypeOver(field, "3"));
    ASSERT_EQ(ShownKeys(panel), "1:10 3:50 8:80 | 5:70 ");
    undo.Undo();
    EXPECT_EQ(ShownKeys(panel), "1:10 5:50 8:80 | 5:70 ");

    ASSERT_NO_FATAL_FAILURE(TypeOver(field, "3"));
    // 100 px per second from x = 0. The key at 1 s has the value 10 at y = 100.
    UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
    curves.SetTimeRange(0.0f, 10.0f);
    curves.SetValueRange(-10.0f, 30.0f);
    const size_t stepsBefore = undo.GetUndoCount();
    SendMouse(curves, kEventMouseDown, 100.0f, 100.0f, true);
    SendMouse(curves, kEventMouseUp, 100.0f, 100.0f, false);
    EXPECT_EQ(undo.GetUndoCount(), stepsBefore + 2u) << "one step for the number and one for the selected key";
    ASSERT_EQ(curves.GetSelectedKeyframes().size(), 1u);
    EXPECT_FLOAT_EQ(curves.GetSelectedKeyframes()[0].KeyTime, 1.0f);
    ASSERT_NO_FATAL_FAILURE(PressEnter(field));
    EXPECT_EQ(ShownKeys(panel), "1:10 3:50 8:80 | 5:70 ");
    undo.Undo();
    undo.Undo();
    ASSERT_EQ(ShownKeys(panel), "1:10 5:50 8:80 | 5:70 ");
    undo.Redo();
    ASSERT_EQ(curves.GetSelectedKeyframes().size(), 1u);
    EXPECT_FLOAT_EQ(curves.GetSelectedKeyframes()[0].KeyTime, 3.0f) << "the redo of the number selects another key";

    // A selection can name its key by a time that is a little off, and the field shows that time then. When the typing for
    // another key ends after that, it moves no key there.
    ASSERT_NO_FATAL_FAILURE(TypeOver(field, "4"));
    curves.SelectKeyAtTime(0, 1.00005f);
    ASSERT_NO_FATAL_FAILURE(PressEnter(field));
    EXPECT_FLOAT_EQ(curves.GetClip()->GetChannels()[0].keys[0].time, 1.0f) << "the end of the typing moved another key";
    EXPECT_EQ(ShownKeys(panel), "1:10 4:50 8:80 | 5:70 ");

    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    ASSERT_TRUE(panel.SaveCurrentClip());
    ASSERT_TRUE(panel.OpenAnimationAssetPath(model));
    curves.RestoreSelection({{0, 1.0f}}, 0, 0u);
    ASSERT_NO_FATAL_FAILURE(TypeOver(field, "1"));
    ASSERT_NO_FATAL_FAILURE(PressEnter(field));
    EXPECT_FALSE(panel.HasUnsavedChanges());
}

// Expects the keys of the first move of WriteClipOfTwoMoves to have these times and values.
void ExpectFirstMove(AnimationWindowPanel& panel, const std::vector<std::pair<float, float>>& expected)
{
    const std::vector<AnimKeyframe>& keys = panel.GetCurvesGraphView()->GetClip()->GetChannels()[0].keys;
    ASSERT_EQ(keys.size(), expected.size());
    for (size_t index = 0; index < keys.size(); ++index)
    {
        EXPECT_NEAR(keys[index].time, expected[index].first, 1e-3f) << "key " << index;
        EXPECT_NEAR(keys[index].translation[0], expected[index].second, 1e-2f) << "key " << index;
    }
}

// The keys of a drag stay the same keys when they meet another key or each other on the way, and when a command gives them
// another place in the channel before the first move.
TEST_F(AnimationPanelReconcileTests, ADragPastAnotherKeyMovesOnlyItsOwnKeys)
{
    struct Drag
    {
        const char* Name;
        std::function<void(AnimationWindowPanel&)> Run;
        std::vector<std::pair<float, float>> Keys;
    };
    const auto dragAlong = [](UIElement& view, std::initializer_list<float> places, float y)
    {
        SendMouse(view, kEventMouseDown, *places.begin(), y, true);
        for (const float x : places)
            SendMouse(view, kEventMouseMove, x, y, true);
        SendMouse(view, kEventMouseUp, *(places.end() - 1), y, false);
    };
    // 100 px per second from x = 0 in each view. In the curves the value 80 is at y = 40.
    const auto placeCurves = [](AnimationWindowPanel& panel) -> CurvesGraphView&
    {
        CurvesGraphView& curves = *panel.GetCurvesGraphView();
        UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
        curves.SetTimeRange(0.0f, 10.0f);
        curves.SetValueRange(0.0f, 100.0f);
        return curves;
    };
    const Drag drags[] = {
        {"a key in the curves",
         [&](AnimationWindowPanel& panel) { dragAlong(placeCurves(panel), {800.0f, 500.0f, 300.0f}, 40.0f); },
         {{1.0f, 10.0f}, {3.0f, 80.0f}, {5.0f, 50.0f}}},
        {"a key in the Dope Sheet",
         [&](AnimationWindowPanel& panel)
         {
             DopeSheetView& sheet = *panel.GetDopeSheetView();
             UILayoutAccess::SetLastLayoutRect(sheet, 0.0f, 0.0f, 1000.0f, 200.0f);
             sheet.SetTimeRange(0.0f, 10.0f);
             sheet.SetRowTopOffset(0.0f);
             sheet.SetScrollOffset(0.0f);
             sheet.SetRowHeight(24.0f);
             sheet.SetTrackRows({{0, true}});
             dragAlong(sheet, {800.0f, 500.0f, 300.0f}, 8.0f);
         },
         {{1.0f, 10.0f}, {3.0f, 80.0f}, {5.0f, 50.0f}}},
        {"a region that gets shorter, longer and half as long, on whole seconds",
         [&](AnimationWindowPanel& panel)
         {
             CurvesGraphView& curves = placeCurves(panel);
             curves.SetActiveTool(CurvesGraphView::CurveTool::Retime);
             curves.SetRetimeRegion({true, 0.0f, 8.0f});
             curves.SetSnapTime(true);
             curves.SetSnapTimeStep(1.0f);
             dragAlong(curves, {800.0f, 80.0f, 800.0f, 400.0f}, 100.0f);
         },
         {{1.0f, 10.0f}, {3.0f, 50.0f}, {4.0f, 80.0f}}},
        {"a new key before the pressed one, before the first move",
         [&](AnimationWindowPanel& panel)
         {
             CurvesGraphView& curves = placeCurves(panel);
             SendMouse(curves, kEventMouseDown, 500.0f, 100.0f, true);
             UIEvent insert{};
             insert.Id = kEventKeyDown;
             insert.Key = Input::kKeyCode_K;
             panel.OnEvent(insert); // at the playhead, which is at 0
             (void)placeCurves(panel); // the command shows the range of the clip
             SendMouse(curves, kEventMouseMove, 600.0f, 100.0f, true);
             SendMouse(curves, kEventMouseUp, 600.0f, 100.0f, false);
         },
         {{0.0f, 10.0f}, {1.0f, 10.0f}, {6.0f, 50.0f}, {8.0f, 80.0f}}},
        {"a group with keys outside of the view, which stops at 0 and comes back",
         [&](AnimationWindowPanel& panel)
         {
             // 100 px per second from 4 s at x = 0. The value 50 is at y = 100.
             CurvesGraphView& curves = placeCurves(panel);
             curves.SetTimeRange(4.0f, 14.0f);
             curves.RestoreSelection({{0, 1.0f}, {0, 5.0f}, {0, 8.0f}}, 0, 0u);
             dragAlong(curves, {100.0f, 0.0f, 200.0f}, 100.0f);
         },
         {{2.0f, 10.0f}, {6.0f, 50.0f}, {9.0f, 80.0f}}},
    };
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_drag_past_a_key")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    for (const Drag& drag : drags)
    {
        SCOPED_TRACE(drag.Name);
        Editor::UndoRedoService undo;
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
        const size_t stepsBefore = undo.GetUndoCount();
        drag.Run(panel);
        ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, drag.Keys));
        while (undo.GetUndoCount() > stepsBefore)
            undo.Undo();
        ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{1.0f, 10.0f}, {5.0f, 50.0f}, {8.0f, 80.0f}}));
    }
}

// Two selected keys at one time are two keys of a lattice drag. Each one keeps its own value under the change.
TEST_F(AnimationPanelReconcileTests, ALatticeDragKeepsTheDistanceOfTwoKeysAtOneTime)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://LatticePairTest"));
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    for (const auto& [time, value] : {std::pair{1.0f, 0.0f}, {5.0f, 10.0f}, {5.0f, 50.0f}, {9.0f, 0.0f}})
    {
        AnimKeyframe key{};
        key.time = time;
        key.translation[0] = value;
        channel.keys.push_back(key);
    }
    clip.SetChannelsAndDurationForTest({channel}, 9.0f);
    CurvesGraphView curves;
    curves.SetClip(&clip);
    UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
    curves.SetTimeRange(0.0f, 10.0f);
    curves.SetValueRange(0.0f, 100.0f);
    std::vector<Editor::DraggedKey> moved;
    curves.SetOnKeysDragged(
        [&moved](uint32, const std::vector<Editor::DraggedKey>& keys)
        {
            moved = keys;
            return true;
        });
    curves.RestoreSelection({{0, 1.0f}, {0, 5.0f}, {0, 5.0f}, {0, 9.0f}}, 0, 0u);
    curves.SetActiveTool(CurvesGraphView::CurveTool::Lattice);
    SendMouse(curves, kEventMouseMove, 0.0f, 0.0f, false);
    ASSERT_FALSE(curves.GetLatticePointsForTest().empty());
    const CurvesGraphView::LatticeCP point = curves.GetLatticePointsForTest()[2];
    const float y = 200.0f - 2.0f * point.Value;
    SendMouse(curves, kEventMouseDown, 100.0f * point.Time, y, true);
    SendMouse(curves, kEventMouseMove, 100.0f * point.Time, y - 10.0f, true);
    SendMouse(curves, kEventMouseUp, 100.0f * point.Time, y - 10.0f, false);
    ASSERT_EQ(moved.size(), 4u);
    EXPECT_EQ(moved[1].Index, 1u);
    EXPECT_EQ(moved[2].Index, 2u);
    EXPECT_GT(*moved[1].Value, 10.0f);
    EXPECT_NEAR(*moved[2].Value - *moved[1].Value, 40.0f, 1e-3f);
}

// All that the shown clip holds for `channel`: its keys, tangents, interpolation and extrapolation.
std::string ShownChannelText(AnimationWindowPanel& panel, size_t channel)
{
    Vector<uint8> bytes;
    EXPECT_TRUE(panel.GetCurvesGraphView()->GetClip()->SaveToData(bytes));
    return nlohmann::json::parse(bytes.begin(), bytes.end()).at("channels").at(channel).dump(1);
}

// An edit of another channel builds the property rows again. The lock holds after it.
TEST_F(AnimationPanelReconcileTests, ALockHoldsAfterAnEditOfAnotherChannel)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_lock_other_channel")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    mounted.Manager.GetDispatcher()->Drain();
    mounted.ShowPropertyRows();
    UIElement* lock = FindPropertyRowButton(*panel.GetPropertiesTree(), "Hips", "tree-row-action-lock");
    ASSERT_NE(lock, nullptr);
    SendMouse(*lock, kEventMouseDown, 0.0f, 0.0f, true);
    const std::string locked = ShownChannelText(panel, 0u);
    const std::string other = ShownChannelText(panel, 1u);

    for (const int channel : {1, 0})
    {
        panel.GetCurvesGraphView()->SelectKeyAtTime(channel, 5.0f);
        Click(*panel.FindById("AnimationWindowDuplicateKeyframe"_sid));
    }
    EXPECT_NE(ShownChannelText(panel, 1u), other) << "the edit changed nothing, so this test proves nothing";
    EXPECT_EQ(ShownChannelText(panel, 0u), locked) << "the edit of the other channel took the lock away";
}

// No command and no drag changes a locked channel, and the lock holds for the next one. Without the lock each of them changes
// the channel.
TEST_F(AnimationPanelReconcileTests, ALockedChannelNeverChanges)
{
    struct Edit
    {
        const char* Name;
        std::function<void(AnimationWindowPanel&)> Run;
    };
    const auto click = [](StringId button)
    { return [button](AnimationWindowPanel& panel) { Click(*panel.FindById(button)); }; };
    const auto press = [](int key, int mods)
    {
        return [key, mods](AnimationWindowPanel& panel)
        {
            UIEvent event{};
            event.Id = kEventKeyDown;
            event.Key = key;
            event.Mods = mods;
            panel.OnEvent(event);
        };
    };
    const auto type = [](StringId field, const char* text)
    {
        return [field, text](AnimationWindowPanel& panel)
        {
            TypeOver(*panel.FindById(field), text);
            PressEnter(*panel.FindById(field));
        };
    };
    const auto drag = [](UIElement& view, float x, float y, float toX, float toY)
    {
        SendMouse(view, kEventMouseDown, x, y, true);
        SendMouse(view, kEventMouseMove, toX, toY, true);
        SendMouse(view, kEventMouseUp, toX, toY, false);
    };
    // 100 px per second from x = 0 in each view. In the curves the key at 5 s has the value 50 at y = 100.
    const Edit edits[] = {
        {"Delete", press(Input::kKeyCode_Backspace, 0)},
        {"Duplicate", click("AnimationWindowDuplicateKeyframe"_sid)},
        {"Ease", click("AnimationWindowEaseEase"_sid)},
        {"Tangent type",
         [](AnimationWindowPanel& panel)
         {
             UIElement* types = panel.FindById("AnimationWindowDefaultTangentDropdown"_sid);
             dynamic_cast<Dropdown&>(*types).SetSelectedValue("Flat");
         }},
        {"Nudge", press(Input::kKeyCode_Right,
                        Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl)},
        {"Drag of the time", [](AnimationWindowPanel& panel) { DragStatsLabel(panel, "T:"); }},
        {"Drag of the value", [](AnimationWindowPanel& panel) { DragStatsLabel(panel, "V:"); }},
        {"Typed time", type("AnimationWindowStatsTime"_sid, "6")},
        {"Typed value", type("AnimationWindowStatsValue"_sid, "7")},
        {"Drag in the curves",
         [&drag](AnimationWindowPanel& panel) { drag(*panel.GetCurvesGraphView(), 500.0f, 100.0f, 600.0f, 80.0f); }},
        {"Drag in the Dope Sheet",
         [&drag](AnimationWindowPanel& panel)
         {
             DopeSheetView& sheet = *panel.GetDopeSheetView();
             UILayoutAccess::SetLastLayoutRect(sheet, 0.0f, 0.0f, 1000.0f, 200.0f);
             sheet.SetTimeRange(0.0f, 10.0f);
             sheet.SetRowTopOffset(0.0f);
             sheet.SetScrollOffset(0.0f);
             sheet.SetRowHeight(24.0f);
             sheet.SetTrackRows({{0, true}});
             drag(sheet, 500.0f, 8.0f, 600.0f, 8.0f);
         }},
        {"Drag of a region",
         [&drag](AnimationWindowPanel& panel)
         {
             CurvesGraphView& curves = *panel.GetCurvesGraphView();
             curves.SetActiveTool(CurvesGraphView::CurveTool::Retime);
             curves.SetRetimeRegion({true, 0.0f, 8.0f});
             drag(curves, 800.0f, 20.0f, 700.0f, 20.0f);
             curves.SetActiveTool(CurvesGraphView::CurveTool::Select);
         }},
        {"Drag of the lattice",
         [&drag](AnimationWindowPanel& panel)
         {
             CurvesGraphView& curves = *panel.GetCurvesGraphView();
             curves.RestoreSelection({{0, 1.0f}, {0, 5.0f}, {0, 8.0f}}, 0, 0u);
             curves.SetActiveTool(CurvesGraphView::CurveTool::Lattice);
             SendMouse(curves, kEventMouseMove, 0.0f, 0.0f, false);
             ASSERT_FALSE(curves.GetLatticePointsForTest().empty());
             const CurvesGraphView::LatticeCP point = curves.GetLatticePointsForTest()[2];
             const float y = 200.0f - 2.0f * point.Value;
             drag(curves, 100.0f * point.Time, y, 100.0f * point.Time, y - 20.0f);
             curves.SetActiveTool(CurvesGraphView::CurveTool::Select);
         }},
    };
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_locked_channel")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    // A clip can be longer than its last key, as the take of a model often is. An .anim file opens with the time of its last key.
    constexpr float kDuration = 9.0f;
    for (const Edit& edit : edits)
        for (const bool isLocked : {false, true})
        {
            SCOPED_TRACE(std::format("{} {}", edit.Name, isLocked ? "with the lock" : "without the lock"));
            Editor::UndoRedoService undo;
            MountedPanel mounted;
            ASSERT_TRUE(mounted.Bind());
            AnimationWindowPanel& panel = *mounted.Panel;
            panel.SetUndoRedoService(&undo);
            ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
            mounted.Manager.GetDispatcher()->Drain();
            mounted.ShowPropertyRows();
            CurvesGraphView& curves = *panel.GetCurvesGraphView();
            const_cast<AnimationClip*>(curves.GetClip())->SetDuration(kDuration);
            UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
            curves.SetTimeRange(0.0f, 10.0f);
            curves.SetValueRange(0.0f, 100.0f);
            if (isLocked)
            {
                UIElement* lock = FindPropertyRowButton(*panel.GetPropertiesTree(), "Hips", "tree-row-action-lock");
                ASSERT_NE(lock, nullptr);
                SendMouse(*lock, kEventMouseDown, 0.0f, 0.0f, true);
                ASSERT_TRUE(lock->HasClass("active"));
            }
            const std::string start = ShownChannelText(panel, 0u);
            // Twice, because the lock has to hold after the first one too.
            for (int time = 0; time < (isLocked ? 2 : 1); ++time)
            {
                curves.SelectKeyAtTime(0, 5.0f);
                ASSERT_NO_FATAL_FAILURE(edit.Run(panel));
            }
            EXPECT_EQ(ShownChannelText(panel, 0u) == start, isLocked);
            EXPECT_EQ(panel.HasUnsavedChanges(), !isLocked);
            if (!isLocked)
                continue;
            EXPECT_FLOAT_EQ(curves.GetClip()->GetDuration(), kDuration) << "the clip is shorter";
            if (std::string_view(edit.Name) == "Drag in the Dope Sheet")
                EXPECT_FLOAT_EQ(panel.GetDopeSheetView()->GetSelectedKeyframeTime(), 5.0f) << "it is the place of the mouse";
        }
}

// The color that the user gives to one curve belongs to the open clip. Another clip does not show it, and the color window that
// is still open colors no curve of that one.
TEST_F(AnimationPanelReconcileTests, AColorOfACurveGoesWithItsClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_curve_color")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(first));
    std::filesystem::copy_file(first, second);
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    constexpr uint32_t kPicked = 0xFF102030u;
    uint32_t shown = 0u;
    ColorPickerCallbacks window;
    panel.SetOpenColorPickerWindow(
        [&shown, &window](uint32_t color, float, ColorPickerCallbacks callbacks)
        {
            shown = color;
            window = std::move(callbacks);
        });
    const auto openColorOfY = [&mounted, &panel]
    {
        mounted.Manager.GetDispatcher()->Drain();
        mounted.ShowPropertyRows();
        UIElement* row = InspectorLayoutTesting::FindByClass(panel.GetPropertiesTree(), "tree-component-y");
        ASSERT_NE(row, nullptr);
        UIElement* swatch = InspectorLayoutTesting::FindByClass(row, "tree-row-component-swatch");
        ASSERT_NE(swatch, nullptr);
        SendMouse(*swatch, kEventMouseUp, 0.0f, 0.0f, false);
    };

    ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
    ASSERT_NO_FATAL_FAILURE(openColorOfY());
    const uint32_t before = shown;
    window.onApply(kPicked, 1.0f);
    ASSERT_NO_FATAL_FAILURE(openColorOfY());
    ASSERT_EQ(shown, kPicked);

    ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
    window.onApply(kPicked, 1.0f);
    ASSERT_NO_FATAL_FAILURE(openColorOfY());
    EXPECT_EQ(shown, before);
}

// A marker on the bar belongs to the open clip. No file has it, so it is no unsaved change, and it goes with its clip, also for
// an undo in the next one.
TEST_F(AnimationPanelReconcileTests, AMarkerGoesWithItsClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_marker")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(first));
    std::filesystem::copy_file(first, second);
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
    const auto* markers = dynamic_cast<TimelineMarkersElement*>(panel.FindById("AnimationWindowTimelineMarkers"_sid));
    ASSERT_NE(markers, nullptr);
    PressKey(mounted, Input::kKeyCode_M);
    PressKey(mounted, Input::kKeyCode_M);
    ASSERT_EQ(markers->GetMarkerTimesForTest().size(), 2u);
    EXPECT_FALSE(panel.HasUnsavedChanges()) << "a save cannot keep the marker";
    undo.Undo();
    EXPECT_EQ(markers->GetMarkerTimesForTest().size(), 1u);

    ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
    EXPECT_TRUE(markers->GetMarkerTimesForTest().empty()) << "the marker of the first clip is on the second one";
    while (undo.GetUndoCount() > 0u)
        undo.Undo();
    while (undo.CanRedo())
        undo.Redo();
    EXPECT_TRUE(markers->GetMarkerTimesForTest().empty()) << "a redo brought the marker of the first clip back";
    PressKey(mounted, Input::kKeyCode_M);
    EXPECT_EQ(markers->GetMarkerTimesForTest().size(), 1u) << "the marker of the first clip came back beside the new one";
}

// A window that shows a timeline shows no clip. The marker key makes no marker there, which no file would hold, and no unsaved
// mark on the timeline.
TEST_F(AnimationPanelReconcileTests, TheMarkerKeyLeavesATimelineAlone)
{
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    const auto* markers = dynamic_cast<TimelineMarkersElement*>(panel.FindById("AnimationWindowTimelineMarkers"_sid));
    ASSERT_NE(markers, nullptr);
    PressKey(mounted, Input::kKeyCode_M);
    EXPECT_TRUE(markers->GetMarkerTimesForTest().empty());
    EXPECT_FALSE(panel.HasUnsavedChanges());
}

// A clip that holds its last pose ends behind its last key. A key that is moved onto that end takes it along from then on, and
// one undo gives the held pose back.
TEST_F(AnimationPanelReconcileTests, AKeyOnTheEndOfAHeldPoseTakesTheEndAlong)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_held_pose")};
    const std::filesystem::path path = dir.Path() / "Smile.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path)); // its last key is at 8 s
    nlohmann::json document = nlohmann::json::parse(ReadText(path));
    document["duration"] = 10.0f;
    WriteText(path, document.dump());
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    CurvesGraphView& curves = *panel.GetCurvesGraphView();
    UIElement& time = *panel.FindById("AnimationWindowStatsTime"_sid);
    const auto moveLastKey = [&time](const char* seconds)
    {
        TypeOver(time, seconds);
        PressEnter(time);
    };
    ASSERT_FLOAT_EQ(curves.GetClip()->GetDuration(), 10.0f);
    curves.SelectKeyAtTime(0, 8.0f);
    moveLastKey("7");
    EXPECT_FLOAT_EQ(curves.GetClip()->GetDuration(), 10.0f);
    moveLastKey("10");
    EXPECT_FLOAT_EQ(curves.GetClip()->GetDuration(), 10.0f);
    moveLastKey("9");
    EXPECT_FLOAT_EQ(curves.GetClip()->GetDuration(), 9.0f);

    undo.Undo();
    undo.Undo();
    ASSERT_FLOAT_EQ(curves.GetClip()->GetDuration(), 10.0f);
    curves.SelectKeyAtTime(0, 7.0f);
    moveLastKey("6");
    EXPECT_FLOAT_EQ(curves.GetClip()->GetDuration(), 10.0f) << "the undo gave back the key and not the held pose";
}

// The field for the last frame sets the range that plays. It never changes the clip, and Enter without a new number leaves the
// range too, which can end between two frames.
TEST_F(AnimationPanelReconcileTests, TheLastFrameSetsOnlyTheRangeThatPlays)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_last_frame")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const size_t hips = clip.FindOrAddChannel(0u, "Hips", AnimPath::Translation);
    ASSERT_TRUE(clip.AddKeyframe(hips, 0.0f));
    ASSERT_TRUE(clip.AddKeyframe(hips, 2.0049f));
    ASSERT_TRUE(clip.SaveToPath(path));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    UIElement& field = *panel.FindById("AnimationWindowRangeEnd"_sid);
    const float duration = panel.GetCurvesGraphView()->GetClip()->GetDuration();
    ASSERT_FLOAT_EQ(duration, 2.0049f);
    ASSERT_FLOAT_EQ(panel.GetTimelineState().rangeEnd, duration);

    ASSERT_NO_FATAL_FAILURE(TypeText(field, "+0")); // the same number
    ASSERT_NO_FATAL_FAILURE(PressEnter(field));
    EXPECT_FLOAT_EQ(panel.GetTimelineState().rangeEnd, duration);

    ASSERT_NO_FATAL_FAILURE(TypeOver(field, "30"));
    ASSERT_NO_FATAL_FAILURE(PressEnter(field));
    EXPECT_FLOAT_EQ(panel.GetTimelineState().rangeEnd, 30.0f / panel.GetTimelineState().fps);
    EXPECT_FLOAT_EQ(panel.GetCurvesGraphView()->GetClip()->GetDuration(), duration) << "the field cut the clip";
    EXPECT_FALSE(panel.HasUnsavedChanges());

    // An edit that makes the clip longer leaves that end too.
    panel.GetCurvesGraphView()->RestoreSelection({{0, duration}}, 0, 0u);
    UIEvent nudge{};
    nudge.Id = kEventKeyDown;
    nudge.Key = Input::kKeyCode_Right;
    nudge.Mods = Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl;
    panel.OnEvent(nudge);
    EXPECT_GT(panel.GetCurvesGraphView()->GetClip()->GetDuration(), duration);
    EXPECT_FLOAT_EQ(panel.GetTimelineState().rangeEnd, 30.0f / panel.GetTimelineState().fps);
}

// The undo of an edit in a clip that is not open any more marks the open clip as unsaved in no way, and leaves its keys.
TEST_F(AnimationPanelReconcileTests, TheUndoOfAnOlderClipLeavesTheOpenOne)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_older_undo")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(first));
    std::filesystem::copy_file(first, second);
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
    panel.GetCurvesGraphView()->SelectKeyAtTime(0, 5.0f);
    ASSERT_NO_FATAL_FAILURE(DragStatsLabel(panel, "V:"));
    ASSERT_TRUE(panel.SaveCurrentClip());
    ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
    const std::string start = ShownKeys(panel);
    ASSERT_FALSE(panel.HasUnsavedChanges());

    while (undo.GetUndoCount() > 0u)
        undo.Undo();
    EXPECT_FALSE(panel.HasUnsavedChanges());
    EXPECT_EQ(ShownKeys(panel), start);
}

// A step keeps the content from before and from after an edit. The history counts these bytes, so its limit holds for them.
TEST_F(AnimationPanelReconcileTests, TheHistoryCountsTheBytesOfAnEditStep)
{
    Editor::UndoRedoService::Config config;
    config.maxUndoBytes = 1; // the newest step stays also when it is larger
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_step_bytes")};
    const std::filesystem::path file = dir.Path() / "Walk.anim";
    WriteText(file, R"({"version": 1, "channels": [{"keys": [{"time": 0.0}, {"time": 3.0}]}]})");

    Editor::UndoRedoService clipHistory(config);
    MountedPanel clip;
    ASSERT_TRUE(clip.Bind());
    clip.Panel->SetUndoRedoService(&clipHistory);
    ASSERT_TRUE(clip.Panel->OpenAnimationAssetPath(file));
    for (const float time : {3.0f, 0.0f}) // a second copy of the same key takes the place of the first one
    {
        clip.Panel->GetCurvesGraphView()->SelectKeyAtTime(0, time);
        Click(*clip.FindButton("AnimationWindowDuplicateKeyframe"));
    }
    ASSERT_TRUE(clip.Panel->SaveCurrentClip());
    ASSERT_EQ(KeysOfClipFile(file).size(), 4u) << "two edits did not happen, so this test proves nothing";
    EXPECT_EQ(clipHistory.GetUndoCount(), 1u);

    Editor::UndoRedoService timelineHistory(config);
    MountedPanel timeline(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(timeline.Bind());
    timeline.Panel->SetUndoRedoService(&timelineHistory);
    s_AnsweredPath = dir.Path() / "Rows.timeline";
    Click(*timeline.FindButton("AnimationWindowSave"));
    UI::Interaction::DropRequest drop{};
    drop.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{file}, {}, false});
    timeline.Panel->GetTimeCompositeView()->PerformDrop(drop);
    timeline.Panel->GetTimeCompositeView()->PerformDrop(drop);
    ASSERT_TRUE(timeline.Panel->SaveCurrentTimeline());
    const nlohmann::json rows = nlohmann::json::parse(ReadText(dir.Path() / "Rows.timeline"));
    ASSERT_EQ(rows.at("tracks").at(0).at("clips").size(), 2u) << "two edits did not happen, so this test proves nothing";
    EXPECT_EQ(timelineHistory.GetUndoCount(), 1u);
}

// The history outlives the window, also when its package loads again. The steps of the playhead and of a key are passed over.
TEST_F(AnimationPanelReconcileTests, TheStepsOfAClosedWindowArePassedOver)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_closed_window")};
    const std::filesystem::path file = dir.Path() / "Walk.anim";
    WriteText(file, R"({"version": 1, "channels": [{"keys": [{"time": 0.0}, {"time": 3.0}]}]})");
    Editor::UndoRedoService undo;
    auto mounted = std::make_unique<MountedPanel>();
    ASSERT_TRUE(mounted->Bind());
    mounted->Panel->SetUndoRedoService(&undo);
    ASSERT_TRUE(mounted->Panel->OpenAnimationAssetPath(file));
    DopeSheetView& sheet = *mounted->Panel->GetDopeSheetView();
    UILayoutAccess::SetLastLayoutRect(sheet, 0.0f, 0.0f, 1000.0f, 200.0f);
    sheet.SetTimeRange(0.0f, 10.0f); // 100 px per second
    SeekInDopeSheet(sheet, 50.0f);
    Click(*mounted->FindButton("AnimationWindowAddKeyframe"));
    ASSERT_EQ(undo.GetUndoCount(), 2u) << "the playhead and the key are not one step each, so this test proves nothing";
    mounted.reset();

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        while (undo.CanUndo())
            undo.Undo();
        Logger::Log::Flush();
    }
    for (const char* step : {"\"Move Playhead\"", "\"Insert Animation Key\""})
        EXPECT_NE(TestLog::FirstLineContaining(lines, step), "") << step << " went to the closed window";
}

// A command builds the property rows again. A row that the user closed stays closed.
TEST_F(AnimationPanelReconcileTests, ACommandKeepsTheClosedPropertyRows)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_closed_rows")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    TreeView& tree = *panel.GetPropertiesTree();
    TreeId closed = 0;
    tree.ForEachExpanded([&closed](TreeId id) { closed = std::max(closed, id); });
    ASSERT_NE(closed, 0u) << "no row is open";
    tree.SetExpanded(closed, false);
    panel.GetCurvesGraphView()->SelectKeyAtTime(0, 5.0f);
    Click(*panel.FindById("AnimationWindowEaseEase"_sid));
    ASSERT_TRUE(panel.HasUnsavedChanges()) << "the command changed nothing, so this test proves nothing";
    EXPECT_FALSE(tree.IsExpanded(closed));
}

// A nudge moves all selected keys by a frame. They stay selected, so the next nudge moves all of them again.
TEST_F(AnimationPanelReconcileTests, ANudgeKeepsItsKeysSelected)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_nudge")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    CurvesGraphView& curves = *panel.GetCurvesGraphView();
    curves.RestoreSelection({{0, 5.0f}, {0, 8.0f}}, 0, 0u);
    const float frame = 1.0f / curves.GetFps();
    const size_t stepsBefore = undo.GetUndoCount();

    UIEvent press{};
    press.Id = kEventKeyDown;
    press.Key = Input::kKeyCode_Right;
    press.Mods = Platform::PrimaryShortcutModifierIsCommand() ? Input::kModSuper : Input::kModControl;
    panel.OnEvent(press);
    EXPECT_NEAR(panel.GetTimelineState().rangeEnd, 8.0f + frame, 1e-3f) << "the player ends before the last key";
    panel.OnEvent(press);
    EXPECT_EQ(curves.GetSelectedKeyframes().size(), 2u);
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{1.0f, 10.0f}, {5.0f + 2.0f * frame, 50.0f}, {8.0f + 2.0f * frame, 80.0f}}));
    EXPECT_EQ(undo.GetUndoCount(), stepsBefore + 2u);

    undo.Undo();
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{1.0f, 10.0f}, {5.0f + frame, 50.0f}, {8.0f + frame, 80.0f}}));
    ASSERT_EQ(curves.GetSelectedKeyframes().size(), 2u);
    EXPECT_NEAR(curves.GetSelectedKeyframes()[0].KeyTime, 5.0f + frame, 1e-3f);
    undo.Undo();

    // The first key stops at 0, and the second one keeps its distance.
    curves.RestoreSelection({{0, 1.0f}, {0, 5.0f}}, 0, 0u);
    press.Key = Input::kKeyCode_Left;
    for (float time = 1.0f; time > -2.0f * frame; time -= frame)
        panel.OnEvent(press);
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{0.0f, 10.0f}, {4.0f, 50.0f}, {8.0f, 80.0f}}));
    press.Key = Input::kKeyCode_Right;
    panel.OnEvent(press);
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{frame, 10.0f}, {4.0f + frame, 50.0f}, {8.0f, 80.0f}}));

    // A range that the user set does not follow the last key.
    UIElement& rangeStart = *panel.FindById("AnimationWindowRangeStart"_sid);
    ASSERT_NO_FATAL_FAILURE(TypeOver(rangeStart, "30"));
    ASSERT_NO_FATAL_FAILURE(PressEnter(rangeStart));
    curves.RestoreSelection({{0, 8.0f}}, 0, 0u);
    panel.OnEvent(press);
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{frame, 10.0f}, {4.0f + frame, 50.0f}, {8.0f + frame, 80.0f}}));
    EXPECT_FLOAT_EQ(panel.GetTimelineState().rangeStart, 30.0f * frame);
    EXPECT_FLOAT_EQ(panel.GetTimelineState().rangeEnd, 8.0f);
}

// An undo while the mouse holds a key ends the drag: it takes the drag back, the next moves change nothing, and a redo brings
// the drag again. Another clip ends the drag too, so the keys of one clip never go into another one.
TEST_F(AnimationPanelReconcileTests, AnUndoAndAnotherClipEndADrag)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_drag_ends")};
    const std::filesystem::path first = dir.Path() / "Walk.anim";
    const std::filesystem::path second = dir.Path() / "Run.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(first));
    AnimationClip oneKey(GUID::Generate(), std::filesystem::path());
    ASSERT_TRUE(oneKey.AddKeyframe(oneKey.FindOrAddChannel(0u, "Hips", AnimPath::Translation), 2.0f));
    ASSERT_TRUE(oneKey.SaveToPath(second));
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
    // 100 px per second from x = 0. The key at 5 s has the value 50 at y = 100.
    CurvesGraphView& curves = *panel.GetCurvesGraphView();
    UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
    curves.SetTimeRange(0.0f, 10.0f);
    curves.SetValueRange(0.0f, 100.0f);
    const std::string start = ShownKeys(panel);

    SendMouse(curves, kEventMouseDown, 500.0f, 100.0f, true);
    SendMouse(curves, kEventMouseMove, 600.0f, 100.0f, true);
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{1.0f, 10.0f}, {6.0f, 50.0f}, {8.0f, 80.0f}}));
    undo.Undo();
    EXPECT_EQ(ShownKeys(panel), start);
    SendMouse(curves, kEventMouseMove, 700.0f, 100.0f, true);
    SendMouse(curves, kEventMouseUp, 700.0f, 100.0f, false);
    EXPECT_EQ(ShownKeys(panel), start) << "the drag goes on after its undo";
    undo.Redo();
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{1.0f, 10.0f}, {6.0f, 50.0f}, {8.0f, 80.0f}}));

    curves.SetTimeRange(0.0f, 10.0f); // the undo shows the range of the clip
    curves.SetActiveTool(CurvesGraphView::CurveTool::Retime);
    curves.SetRetimeRegion({true, 0.0f, 8.0f});
    SendMouse(curves, kEventMouseDown, 800.0f, 50.0f, true);
    SendMouse(curves, kEventMouseMove, 700.0f, 50.0f, true);
    ASSERT_TRUE(panel.HasUnsavedChanges()) << "the press missed the region, so this test proves nothing";
    ASSERT_TRUE(panel.SaveCurrentClip());
    ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
    const std::string other = ShownKeys(panel);
    SendMouse(curves, kEventMouseMove, 600.0f, 50.0f, true);
    SendMouse(curves, kEventMouseUp, 600.0f, 50.0f, false);
    EXPECT_EQ(ShownKeys(panel), other) << "the drag wrote the keys of the first clip into the second one";

    // The next drag starts anew with the keys of the open clip. Its key at 2 s has the value 0 at y = 100.
    curves.SetActiveTool(CurvesGraphView::CurveTool::Select);
    curves.SetTimeRange(0.0f, 10.0f);
    curves.SetValueRange(-50.0f, 50.0f);
    SendMouse(curves, kEventMouseDown, 200.0f, 100.0f, true);
    SendMouse(curves, kEventMouseMove, 300.0f, 100.0f, true);
    SendMouse(curves, kEventMouseUp, 300.0f, 100.0f, false);
    ASSERT_NO_FATAL_FAILURE(ExpectFirstMove(panel, {{3.0f, 0.0f}}));
}

// A field ends its typing after the press that selects something else. Its number stays with the key and the value that it
// was typed for: a refused text changes no other value, and a drag of the same key keeps its last place.
TEST_F(AnimationPanelReconcileTests, ANumberNeverGoesToWhatIsSelectedAfterItsTyping)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_typing_and_selection")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    TreeView* tree = panel.GetPropertiesTree();
    ASSERT_NE(tree, nullptr);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    mounted.Manager.GetDispatcher()->Drain();
    const std::string start = ShownKeys(panel);
    CurvesGraphView& curves = *panel.GetCurvesGraphView();
    UIElement& time = *panel.FindById("AnimationWindowStatsTime"_sid);
    UIElement& value = *panel.FindById("AnimationWindowStatsValue"_sid);
    const auto selectKeyOfX = [&curves] { curves.SelectKeyAtTime(0, 5.0f); };
    const auto pressRow = [&mounted, tree](const char* component)
    {
        mounted.ShowPropertyRows();
        UIElement* row = InspectorLayoutTesting::FindByClass(tree, component);
        ASSERT_NE(row, nullptr);
        SendMouse(*row, kEventMouseDown, 0.0f, 0.0f, true);
        SendMouse(*row, kEventMouseUp, 0.0f, 0.0f, false);
    };

    selectKeyOfX();
    ASSERT_NO_FATAL_FAILURE(TypeOver(value, "*2"));
    ASSERT_NO_FATAL_FAILURE(pressRow("tree-component-y"));
    ASSERT_NO_FATAL_FAILURE(LeaveField(value));
    EXPECT_FLOAT_EQ(curves.GetClip()->GetChannels()[0].keys[1].translation[1], 0.0f) << "y got the number of x";
    EXPECT_FALSE(panel.HasUnsavedChanges());

    // The row makes its own step after the step of the number.
    ASSERT_NO_FATAL_FAILURE(pressRow("tree-component-x"));
    selectKeyOfX();
    ASSERT_NO_FATAL_FAILURE(TypeOver(time, "7"));
    ASSERT_NO_FATAL_FAILURE(pressRow("tree-component-y"));
    ASSERT_NO_FATAL_FAILURE(LeaveField(time));
    ASSERT_EQ(ShownKeys(panel), "1:10 7:50 8:80 | 5:70 ");
    undo.Undo();
    EXPECT_EQ(ShownKeys(panel), "1:10 7:50 8:80 | 5:70 ") << "the first undo is not the one of the row";
    undo.Undo();
    EXPECT_EQ(ShownKeys(panel), start);
    ASSERT_EQ(curves.GetSelectedKeyframes().size(), 1u);
    EXPECT_FLOAT_EQ(curves.GetSelectedKeyframes()[0].KeyTime, 5.0f);

    // 100 px per second from x = 0. The row of x is selected again, so the key at 6 s has the value 50 at y = 100.
    ASSERT_NO_FATAL_FAILURE(TypeOver(time, "6"));
    UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
    curves.SetTimeRange(0.0f, 10.0f);
    curves.SetValueRange(0.0f, 100.0f);
    SendMouse(curves, kEventMouseDown, 600.0f, 100.0f, true);
    SendMouse(curves, kEventMouseMove, 620.0f, 100.0f, true);
    SendMouse(curves, kEventMouseMove, 650.0f, 100.0f, true);
    SendMouse(curves, kEventMouseUp, 650.0f, 100.0f, false);
    ASSERT_NO_FATAL_FAILURE(LeaveField(time));
    EXPECT_NEAR(curves.GetClip()->GetChannels()[0].keys[1].time, 6.5f, 1e-3f) << "the key went back to an older place";
}

// What the answer Save writes for each kind of open file: only the file that the question names, or the file that the user
// names for a new one. Every other file keeps its bytes, also an older copy of the same clip of a model.
TEST_F(AnimationPanelReconcileTests, TheAnswerSaveWritesNoOtherFile)
{
    using Kind = AnimationWindowPanel::PanelKind;
    const auto insertKey = [](MountedPanel& mounted)
    {
        mounted.Panel->GetTimelineState().currentTime = 0.5f;
        PressInsertKey(mounted);
    };
    const auto addTrackAndLane = [](MountedPanel& mounted) { mounted.Panel->ApplyPanelEditSnapshot(MakeTrackAndLane()); };
    const auto typeLastFrame = [](MountedPanel& mounted)
    {
        UIElement* field = mounted.Panel->FindById("AnimationWindowRangeEnd"_sid);
        ASSERT_NE(field, nullptr);
        TypeOver(*field, "9");
    };
    struct Case
    {
        const char* Name;
        Kind Window;
        const char* Open;  // null: a new file
        bool IsGone;       // another program deletes the open file after the edit
        void (*Edit)(MountedPanel&);
        const char* Named; // null: the edit is in no file, so the window asks nothing
        const char* Written;
    };
    const Case cases[] = {
        {"clip", Kind::Animation, "Walk.anim", false, insertKey, "Walk.anim", "Walk.anim"},
        {"clip, file gone", Kind::Animation, "Walk.anim", true, insertKey, "Walk.anim", "Walk.anim"},
        {"clip of a model", Kind::Animation, "Walk.glb", false, insertKey, "Walk_anim_01.anim", "Walk_anim_01.anim"},
        {"last frame of a model", Kind::Animation, "Walk.glb", false, typeLastFrame, nullptr, nullptr},
        {"new clip", Kind::Animation, nullptr, false, insertKey, "Untitled.anim", "New.anim"},
        {"timeline", Kind::Timeline, "Walk.timeline", false, addTrackAndLane, "Walk.timeline", "Walk.timeline"},
        {"timeline, file gone", Kind::Timeline, "Walk.timeline", true, addTrackAndLane, "Walk.timeline", "Walk.timeline"},
        {"new timeline", Kind::Timeline, nullptr, false, addTrackAndLane, "Untitled.timeline", "New.timeline"},
        {"clip set", Kind::ClipEditor, "Walk.clipset", false, addTrackAndLane, "Walk.clipset", "Walk.clipset"},
        {"clip set, file gone", Kind::ClipEditor, "Walk.clipset", true, addTrackAndLane, "Walk.clipset", "Walk.clipset"},
        {"new clip set", Kind::ClipEditor, nullptr, false, addTrackAndLane, "Untitled.clipset", "New.clipset"},
    };
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.Name);
        const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_answer_save")};
        WriteText(dir.Path() / "Walk.glb", TestFiles::ClipGlb(3u, 1.0f, "{}"));
        AnimationClip modelClip(GUID::Generate(), dir.Path() / "Walk.glb");
        ASSERT_TRUE(modelClip.Load());
        AnimationClip ownClip(GUID::Generate(), dir.Path() / "Walk.anim");
        ownClip.CopyFrom(modelClip);
        ASSERT_TRUE(ownClip.SaveToPath(ownClip.GetPath()));
        WriteText(dir.Path() / "Walk_anim_0.anim", "an older copy");
        WriteText(dir.Path() / "Walk.timeline", Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{}).dump());
        WriteText(dir.Path() / "Walk.clipset", SerializeLaneClipModel(LaneClipModel{}).dump());
        const auto readFiles = [&dir]
        {
            std::map<std::string, std::string> files;
            for (const auto& entry : std::filesystem::directory_iterator(dir.Path()))
                files[entry.path().filename().string()] = ReadText(entry.path());
            return files;
        };
        std::map<std::string, std::string> before = readFiles();

        MountedPanel mounted(test.Window);
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        if (test.Open)
            ASSERT_TRUE(panel.OpenAnimationAssetPath(dir.Path() / test.Open));
        ASSERT_NO_FATAL_FAILURE(test.Edit(mounted));
        EXPECT_EQ(panel.UnsavedDocumentNames(), test.Named ? std::vector<std::string>{test.Named} : std::vector<std::string>{});
        if (test.IsGone)
        {
            ASSERT_TRUE(std::filesystem::remove(dir.Path() / test.Open));
            before.erase(test.Open);
        }
        s_AnsweredPath = test.Open ? std::filesystem::path() : dir.Path() / test.Written;
        bool goesOn = false;
        panel.SaveUnsavedDocuments(&panel, [&goesOn](const std::vector<std::string>& notSaved) { goesOn = notSaved.empty(); });
        EXPECT_TRUE(goesOn);
        EXPECT_TRUE(panel.UnsavedDocumentNames().empty());

        std::map<std::string, std::string> after = readFiles();
        if (test.Written)
        {
            EXPECT_NE(after[test.Written], before[test.Written]) << "the edit is not in the file";
            after.erase(test.Written);
            before.erase(test.Written);
        }
        EXPECT_EQ(after, before);
    }
}

// A clip key belongs to a clip. In a window that shows a timeline or a clip set without a file it changes nothing, and a
// rebuild of the window keeps the tracks and lanes.
TEST_F(AnimationPanelReconcileTests, AClipKeyKeepsATimelineOrAClipSetWithoutAFile)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_clip_key")};
    for (const bool isTimeline : {true, false})
    {
        SCOPED_TRACE(isTimeline ? "timeline" : "clip set");
        MountedPanel mounted(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                        : AnimationWindowPanel::PanelKind::ClipEditor);
        ASSERT_TRUE(mounted.Bind());
        mounted.Panel->ApplyPanelEditSnapshot(MakeTrackAndLane());
        Click(*mounted.FindButton("AnimationWindowRecord"));
        PressInsertKey(mounted);
        EXPECT_EQ(mounted.Panel->UnsavedDocumentNames(),
                  std::vector<std::string>{isTimeline ? "Untitled.timeline" : "Untitled.clipset"});
        mounted.ReplaceElement(isTimeline ? "AnimationWindowTimeCompositePlaceholder" : "AnimationWindowClipEditorPlaceholder");

        const std::filesystem::path path = dir.Path() / (isTimeline ? "New.timeline" : "New.clipset");
        s_AnsweredPath = path;
        Click(*mounted.FindButton("AnimationWindowSave"));
        EXPECT_NE(ReadText(path).find(isTimeline ? "Glow" : "Attack"), std::string::npos) << ReadText(path);
    }
}

// A clip that a key made has no file. Save asks for one, and without an answer the clip stays unsaved.
TEST_F(AnimationPanelReconcileTests, SaveOfANewClipAsksForItsFile)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_save_new_clip")};
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    PressInsertKey(mounted);
    ASSERT_EQ(mounted.Panel->UnsavedDocumentNames(), std::vector<std::string>{"Untitled.anim"});
    Button* save = mounted.FindButton("AnimationWindowSave");
    ASSERT_NE(save, nullptr);

    s_AnsweredPath.clear();
    Click(*save);
    EXPECT_TRUE(mounted.Panel->HasUnsavedChanges()) << "the clip went to a file that nobody named";

    const std::filesystem::path path = dir.Path() / "Jump.anim";
    s_AnsweredPath = path;
    Click(*save);
    EXPECT_TRUE(std::filesystem::is_regular_file(path));
    EXPECT_EQ(mounted.Panel->GetCurrentAnimationPath(), path);
    EXPECT_FALSE(mounted.Panel->HasUnsavedChanges());
}

// A clip can still be loaded from a file that somebody deleted. A new clip with the name of that file takes its place,
// also when a program made an empty file with the name first.
TEST_F(AnimationPanelReconcileTests, ANewClipTakesThePlaceOfADeletedOneThatIsLoaded)
{
    const std::filesystem::path path = s_Root / "Jump.anim";
    for (const bool hasEmptyFile : {false, true})
    {
        SCOPED_TRACE(hasEmptyFile ? "an empty file has the name" : "no file has the name");
        AnimChannel channel;
        channel.keys.resize(2);
        channel.keys[1].time = 7.0f;
        AnimationClip old(GUID::Null(), path);
        old.SetChannelsAndDurationForTest({channel}, 7.0f);
        ASSERT_TRUE(old.SaveToPath(path));
        const GUID guid = Assets().RegisterCreatedFile(path);
        const auto loaded = std::dynamic_pointer_cast<AnimationClip>(Assets().LoadAssetAsync(guid).get());
        ASSERT_NE(loaded, nullptr);
        ASSERT_FLOAT_EQ(loaded->GetDuration(), 7.0f);
        ASSERT_TRUE(std::filesystem::remove(path));
        if (hasEmptyFile)
            WriteText(path, "");

        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        PressInsertKey(mounted);
        s_AnsweredPath = path;
        Click(*mounted.FindButton("AnimationWindowSave"));
        ASSERT_EQ(mounted.Panel->GetCurrentAnimationPath(), path);
        const auto now = std::dynamic_pointer_cast<AnimationClip>(Assets().LoadAssetAsync(guid).get());
        ASSERT_NE(now, nullptr);
        EXPECT_NE(now->GetDuration(), 7.0f) << "the asset has the content of the deleted file";
        ASSERT_TRUE(std::filesystem::remove(path));
        Assets().UnregisterAssetPath(path);
    }
}

// New keeps the open clip and its changes when the new file cannot be written.
TEST_F(AnimationPanelReconcileTests, ANewClipThatCannotBeWrittenKeepsTheOpenClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_new_clip")};
    const std::filesystem::path open = dir.Path() / "Open.anim";
    ASSERT_TRUE(AnimationClip(GUID::Generate(), open).SaveToPath(open));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimation(open));
    PressInsertKey(mounted);
    ASSERT_TRUE(mounted.Panel->HasUnsavedChanges());
    Click(*mounted.FindButton("AnimationWindowNewAnimation"));
    auto* question = EditorTesting::FindFirst<SaveSceneChangesModal>(*mounted.Panel);
    ASSERT_NE(question, nullptr);

    Editor::TestStubs::LastSceneViewNotice().clear();
    s_AnsweredPath = open / "New.anim"; // a file is in the place of the folder
    question->ChooseDontSave();
    EXPECT_EQ(mounted.Panel->GetCurrentAnimationPath(), open);
    EXPECT_TRUE(mounted.Panel->HasUnsavedChanges()) << "the changes are lost";
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("was not created in the folder \"Open.anim\""), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
}

// An undo that brings the content of the file back takes the mark for unsaved changes away, and a redo brings it. After a save
// it is the other way round.
TEST_F(AnimationPanelReconcileTests, OnlyAContentThatTheFileDoesNotHaveIsUnsaved)
{
    struct Case
    {
        AnimationWindowPanel::PanelKind Kind;
        const char* File;
        const char* Text;
        const char* AddButton; // null for a clip
        bool (AnimationWindowPanel::*Save)();
    };
    const Case cases[] = {
        {AnimationWindowPanel::PanelKind::Timeline, "Intro.timeline", R"({"schemaVersion": 1, "tracks": []})", "+ Add Track",
         &AnimationWindowPanel::SaveCurrentTimeline},
        {AnimationWindowPanel::PanelKind::ClipEditor, "Combat.clipset", R"({"schemaVersion": 1, "lanes": []})", "+ Add Lane",
         &AnimationWindowPanel::SaveCurrentClipSet},
        {AnimationWindowPanel::PanelKind::Animation, "Walk.anim",
         R"({"version": 1, "channels": [{"keys": [{"time": 0.0}, {"time": 3.0}]}]})", nullptr,
         &AnimationWindowPanel::SaveCurrentClip},
    };
    for (const Case& kind : cases)
    {
        SCOPED_TRACE(kind.File);
        const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_unsaved_mark")};
        const std::filesystem::path file = dir.Path() / kind.File;
        WriteText(file, kind.Text);
        Editor::UndoRedoService history;
        MountedPanel mounted(kind.Kind);
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&history);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(file));
        const auto edit = [&]
        {
            if (kind.AddButton)
                Click(*FindButtonWithText(panel, kind.AddButton));
            else if (CurvesGraphView* curves = panel.GetCurvesGraphView())
            {
                curves->SelectKeyAtTime(0, 3.0f);
                Click(*mounted.FindButton("AnimationWindowDuplicateKeyframe"));
            }
        };

        edit();
        EXPECT_TRUE(panel.HasUnsavedChanges());
        history.Undo();
        EXPECT_FALSE(panel.HasUnsavedChanges()) << "the window shows what the file has";
        history.Redo();
        EXPECT_TRUE(panel.HasUnsavedChanges());
        ASSERT_TRUE((panel.*kind.Save)());
        EXPECT_FALSE(panel.HasUnsavedChanges());
        history.Undo();
        EXPECT_TRUE(panel.HasUnsavedChanges()) << "the file has an edit that the window does not show";
        history.Redo();
        EXPECT_FALSE(panel.HasUnsavedChanges());
        history.Undo();
        edit();
        EXPECT_TRUE(panel.HasUnsavedChanges()) << "a new edit has the number of the saved content";
    }

    // Before the first save there is no file. An empty timeline has nothing to save then.
    Editor::UndoRedoService history;
    MountedPanel untitled(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(untitled.Bind());
    untitled.Panel->SetUndoRedoService(&history);
    UI::Interaction::DropRequest drop{};
    drop.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{s_Root / "Walk.anim"}, {}, false});
    untitled.Panel->GetTimeCompositeView()->PerformDrop(drop);
    EXPECT_TRUE(untitled.Panel->HasUnsavedChanges());
    history.Undo();
    EXPECT_FALSE(untitled.Panel->HasUnsavedChanges());

    // A drag in the Dope Sheet makes the copy of a clip of a model. An undo of the drag leaves the copy, which has no file.
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_unsaved_copy")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    Editor::UndoRedoService copyHistory;
    MountedPanel copy;
    ASSERT_TRUE(copy.Bind());
    copy.Panel->SetUndoRedoService(&copyHistory);
    ASSERT_TRUE(copy.Panel->OpenAnimationAssetPath(model));
    ASSERT_NO_FATAL_FAILURE(DragTwoKeysInDopeSheet(*copy.Panel->GetDopeSheetView()));
    ASSERT_TRUE(copyHistory.CanUndo());
    copyHistory.Undo();
    EXPECT_TRUE(copy.Panel->HasUnsavedChanges()) << "no file has the copy";
}

// The first edit of a model's clip makes a copy that has no file. It stays unsaved after an undo of that edit.
TEST_F(AnimationPanelReconcileTests, TheCopyOfAModelsClipIsUnsavedUntilItHasAFile)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_copy_unsaved")};
    const std::filesystem::path model = dir.Path() / "Walk.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    Editor::UndoRedoService history;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    mounted.Panel->SetUndoRedoService(&history);
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(model));
    const std::string start = ShownChannelsText(*mounted.Panel);
    DragKeyInCurves(*mounted.Panel->GetCurvesGraphView());
    ASSERT_NE(ShownChannelsText(*mounted.Panel), start);
    history.Undo();
    ASSERT_EQ(ShownChannelsText(*mounted.Panel), start);
    EXPECT_TRUE(mounted.Panel->HasUnsavedChanges());
    ASSERT_TRUE(mounted.Panel->SaveCurrentClip());
    EXPECT_FALSE(mounted.Panel->HasUnsavedChanges());
}

// An undo step of a timeline or a clip set changes only that file. It finds the file again when the file is open again.
TEST_F(AnimationPanelReconcileTests, AnUndoChangesOnlyTheFileOfItsStep)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_undo_other_file")};
    for (const bool isTimeline : {true, false})
    {
        SCOPED_TRACE(isTimeline ? "timeline" : "clip set");
        const std::filesystem::path first = dir.Path() / (isTimeline ? "First.timeline" : "First.clipset");
        const std::filesystem::path second = dir.Path() / (isTimeline ? "Second.timeline" : "Second.clipset");
        const AnimationWindowPanel::PanelEditSnapshot part = MakeTrackAndLane();
        WriteText(first, isTimeline ? Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{}).dump()
                                    : SerializeLaneClipModel(LaneClipModel{}).dump());
        WriteText(second, (isTimeline ? Editor::SaveTimelineDocumentFromCompositeModel(part.CompositeModel)
                                      : SerializeLaneClipModel(part.LaneModel))
                              .dump());
        Editor::UndoRedoService history;
        MountedPanel mounted(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                        : AnimationWindowPanel::PanelKind::ClipEditor);
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&history);
        const auto save = [&panel, isTimeline]()
        { return isTimeline ? panel.SaveCurrentTimeline() : panel.SaveCurrentClipSet(); };
        ASSERT_TRUE(mounted.Bind());
        ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
        ASSERT_TRUE(save());
        const std::string empty = ReadText(first);
        Button* add = FindButtonWithText(panel, isTimeline ? "+ Add Track" : "+ Add Lane");
        ASSERT_NE(add, nullptr);
        Click(*add);
        ASSERT_TRUE(save());
        const std::string edited = ReadText(first);
        ASSERT_NE(edited, empty) << "the button made no edit, so this test proves nothing";

        ASSERT_TRUE(panel.OpenAnimationAssetPath(second));
        history.Undo();
        EXPECT_FALSE(panel.HasUnsavedChanges()) << "the undo of the first file changed the second one";
        ASSERT_TRUE(save());
        EXPECT_NE(ReadText(second).find(isTimeline ? "Glow" : "Attack"), std::string::npos)
            << "the second file has the content of the first one";
        EXPECT_EQ(ReadText(first), edited);

        history.Redo();
        EXPECT_FALSE(panel.HasUnsavedChanges()) << "the redo of the first file changed the second one";
        ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
        history.Undo();
        ASSERT_TRUE(save());
        EXPECT_EQ(ReadText(first), empty) << "the step does not find its file again";
    }
}

// The first save gives a timeline its file. The undo steps from before that save belong to the file too.
TEST_F(AnimationPanelReconcileTests, AnUndoFindsATimelineThatGotItsFileLater)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_undo_first_save")};
    const std::filesystem::path later = dir.Path() / "Later.timeline";
    const std::filesystem::path other = dir.Path() / "Other.timeline";
    WriteText(other, Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{}).dump());
    Editor::UndoRedoService history;
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&history);
    ASSERT_TRUE(mounted.Bind());
    UI::Interaction::DropRequest drop{};
    drop.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{dir.Path() / "Walk.anim"}, {}, false});
    panel.GetTimeCompositeView()->PerformDrop(drop);
    s_AnsweredPath = later;
    Click(*mounted.FindButton("AnimationWindowSave"));
    ASSERT_NE(ReadText(later).find("Walk"), std::string::npos) << "the drop made no track, so this test proves nothing";

    ASSERT_TRUE(panel.OpenAnimationAssetPath(other));
    ASSERT_TRUE(panel.OpenAnimationAssetPath(later));
    history.Undo();
    ASSERT_TRUE(panel.SaveCurrentTimeline());
    EXPECT_EQ(ReadText(later).find("Walk"), std::string::npos) << "the step does not find its file";
}

// The drop of a video makes a clip for the picture and one for the sound. They are still linked after a save and an open. No
// code page of Windows has all letters of its name.
TEST_F(AnimationPanelReconcileTests, TheSoundOfADroppedVideoIsStillLinkedAfterASave)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_dropped_video")};
    const std::filesystem::path path = dir.Path() / "Intro.timeline";
    const std::string name = "\xD0\x91\xD1\x83\xD1\x80\xD1\x8F \xE5\xB5\x90"; // "Storm" in Cyrillic and in Kanji
    const std::filesystem::path video = dir.Path() / PathFromUtf8(name + ".mp4");
    WriteText(path, Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{}).dump());
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(path));
    UI::Interaction::DropRequest drop{};
    drop.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{video}, {}, false});
    mounted.Panel->GetTimeCompositeView()->PerformDrop(drop);
    ASSERT_TRUE(mounted.Panel->SaveCurrentTimeline());

    const nlohmann::json saved = nlohmann::json::parse(ReadText(path));
    TimeCompositeModel read;
    std::string error;
    ASSERT_TRUE(Editor::LoadCompositeModelFromTimelineDocument(saved, read, &error)) << error;
    ASSERT_EQ(read.tracks.size(), 2u) << "a video has a track, and its sound has one";
    EXPECT_EQ(read.tracks[0].type, CompositeTrackType::Video) << "the picture stands above its sound, as after the drop";
    const CompositeClip& sound = read.tracks[1].clips.at(0);
    EXPECT_EQ(read.tracks[0].clips.at(0).name, name);
    EXPECT_EQ(sound.name, name + " Audio");
    EXPECT_FALSE(sound.linkedMediaGroupGuid.IsNull());
    EXPECT_EQ(sound.linkedMediaGroupGuid, read.tracks[0].clips.at(0).linkedMediaGroupGuid);
    EXPECT_EQ(saved["tracks"][0]["clips"][0]["assetType"], "Audio");
}

// A drag that still runs when another timeline opens makes no undo step in that one.
TEST_F(AnimationPanelReconcileTests, ADragThatOutlivesItsTimelineMakesNoUndoStep)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_undo_drag")};
    const std::filesystem::path first = dir.Path() / "First.timeline";
    const std::filesystem::path second = dir.Path() / "Second.timeline";
    TimeCompositeModel withClip;
    CompositeClip& clip = withClip.tracks.emplace_back().clips.emplace_back();
    clip.name = "Walk";
    clip.offsetOnTimeline = 1.0f;
    clip.outTime = 2.0f;
    WriteText(first, Editor::SaveTimelineDocumentFromCompositeModel(withClip).dump());
    WriteText(second, Editor::SaveTimelineDocumentFromCompositeModel(MakeTrackAndLane().CompositeModel).dump());
    Editor::UndoRedoService history;
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&history);
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(panel.OpenAnimationAssetPath(first));

    // 100 px per second from x = 0, one 24 px row from y = 0: the clip is from x = 100 to x = 300.
    TimeCompositeView& view = *panel.GetTimeCompositeView();
    UILayoutAccess::SetLastLayoutRect(view, 0.0f, 0.0f, 1000.0f, 200.0f);
    view.SetTimeRange(0.0f, 10.0f);
    view.SetHeaderOffset(0.0f);
    view.SetRowHeight(24.0f);
    SendMouse(view, kEventMouseDown, 200.0f, 12.0f, false);
    SendMouse(view, kEventMouseMove, 260.0f, 12.0f, true);
    ASSERT_TRUE(panel.HasUnsavedChanges()) << "the drag moved nothing, so this test proves nothing";
    ASSERT_FALSE(panel.OpenAnimationAssetPath(second));
    auto* question = EditorTesting::FindFirst<SaveSceneChangesModal>(panel);
    ASSERT_NE(question, nullptr);
    question->ChooseDontSave();
    SendMouse(view, kEventMouseUp, 260.0f, 12.0f, false);
    ASSERT_FALSE(panel.HasUnsavedChanges());

    history.Undo();
    EXPECT_FALSE(panel.HasUnsavedChanges()) << "the undo changed the second timeline";
    ASSERT_TRUE(panel.SaveCurrentTimeline());
    EXPECT_NE(ReadText(second).find("Glow"), std::string::npos) << "the second file has the content of the first one";
}

// The key that is selected in one timeline is not selected in the next one.
TEST_F(AnimationPanelReconcileTests, AnotherTimelineStartsWithoutASelectedKey)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_selected_key")};
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    const std::filesystem::path first = dir.Path() / "First.timeline";
    const std::filesystem::path second = dir.Path() / "Second.timeline";
    ASSERT_NO_FATAL_FAILURE(ShowTimelineWithASelectedKey(mounted, first, second));

    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(second));
    PressKey(mounted, Input::kKeyCode_Backspace);
    EXPECT_FALSE(mounted.Panel->HasUnsavedChanges()) << "the press removed a key that nobody selected in this timeline";
}

// The Inspector of the editor, as the Timeline window sees it.
struct InspectorStandIn
{
    UIElement Rows;
    bool Locked = false;
    int Closed = 0;

    explicit InspectorStandIn(AnimationWindowPanel& panel)
    {
        panel.SetOnTimelineInspectorRequested(
            [this](const std::string&, std::function<void(UIElement*)> build)
            {
                if (Locked)
                    return;
                Rows.RemoveAllChildren();
                build(&Rows);
            });
        panel.SetOnTimelineInspectorClosed(
            [this]()
            {
                Rows.RemoveAllChildren();
                ++Closed;
            });
    }

    Toggle* EnabledSwitch() { return Switch("Enabled"); }

    Toggle* Switch(const char* label)
    {
        UIElement* row = EditorTesting::FindLabelRow(Rows, label);
        return row ? EditorTesting::FindFirst<Toggle>(*row) : nullptr;
    }
};

// The rows of a track go when the window shows another timeline, also in a locked Inspector.
TEST_F(AnimationPanelReconcileTests, AnotherTimelineClosesTheInspectorRowsOfTheOneBefore)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_inspector_gone")};
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    InspectorStandIn inspector(*mounted.Panel);
    const std::filesystem::path first = dir.Path() / "First.timeline";
    const std::filesystem::path second = dir.Path() / "Second.timeline";
    ASSERT_NO_FATAL_FAILURE(ShowTimelineWithASelectedKey(mounted, first, second));
    ASSERT_NE(inspector.EnabledSwitch(), nullptr) << "the Inspector shows no track";
    EXPECT_EQ(inspector.Closed, 0);

    inspector.Locked = true;
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(second));
    EXPECT_EQ(inspector.Closed, 1) << "the rows of the first timeline can edit the second one";
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(first));
    EXPECT_EQ(inspector.Closed, 1) << "the Inspector shows something else, which has to stay";
}

// The user drags the selected track to another row. The rows of the Inspector go on editing it, also in a locked one.
TEST_F(AnimationPanelReconcileTests, TheInspectorRowsNeverEditAnotherTrackAfterADrag)
{
    for (const bool locked : {false, true})
    {
        SCOPED_TRACE(locked);
        MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
        ASSERT_TRUE(mounted.Bind());
        InspectorStandIn inspector(*mounted.Panel);
        AnimationWindowPanel::PanelEditSnapshot edit;
        edit.CompositeModel.tracks.resize(2u);
        edit.CompositeModel.tracks[0].name = "Walk";
        edit.CompositeModel.tracks[0].clips.emplace_back().outTime = 1.0f;
        edit.CompositeModel.tracks[1].name = "Wave";
        edit.SelectedCompositeTrack = 0u;
        edit.SelectedCompositeClip = 0u;
        mounted.Panel->ApplyPanelEditSnapshot(edit);
        ASSERT_NE(inspector.EnabledSwitch(), nullptr) << "the Inspector shows no track";
        inspector.Locked = locked;

        // Rows of 24 px from y = 0. The clip ends at x = 100, so the press is on the empty part of the first row.
        TimeCompositeView& view = *mounted.Panel->GetTimeCompositeView();
        UILayoutAccess::SetLastLayoutRect(view, 0.0f, 0.0f, 1000.0f, 200.0f);
        view.SetTimeRange(0.0f, 10.0f);
        view.SetHeaderOffset(0.0f);
        view.SetRowHeight(24.0f);
        SendMouse(view, kEventMouseDown, 500.0f, 12.0f, false);
        SendMouse(view, kEventMouseMove, 500.0f, 36.0f, true);
        SendMouse(view, kEventMouseUp, 500.0f, 36.0f, false);

        Toggle* enabled = inspector.EnabledSwitch();
        ASSERT_NE(enabled, nullptr);
        inspector.Locked = true; // the edit builds no new rows below its own switch
        enabled->SetValue(false);
        const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_moved_track")};
        const std::filesystem::path path = dir.Path() / "Moved.timeline";
        s_AnsweredPath = path;
        Click(*mounted.FindButton("AnimationWindowSave"));
        TimeCompositeModel saved;
        ASSERT_TRUE(Editor::LoadCompositeModelFromTimelineDocument(nlohmann::json::parse(ReadText(path)), saved));
        const std::vector<CompositeTrack>& tracks = saved.tracks;
        ASSERT_EQ(tracks.size(), 2u);
        ASSERT_EQ(tracks[0].name, "Wave") << "the drag moved no track, so this test proves nothing";
        EXPECT_TRUE(tracks[0].enabled) << "the row of one track changed another one";
        EXPECT_FALSE(tracks[1].enabled);
    }
}

// The delete of the selected clip selects the next one, and the Inspector shows that one.
TEST_F(AnimationPanelReconcileTests, AfterTheDeleteOfAClipTheInspectorShowsTheNextOne)
{
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    InspectorStandIn inspector(*mounted.Panel);
    AnimationWindowPanel::PanelEditSnapshot edit;
    CompositeTrack& track = edit.CompositeModel.tracks.emplace_back();
    track.type = CompositeTrackType::Audio;
    track.clips.resize(2u);
    track.clips[1].muted = true;
    edit.SelectedCompositeTrack = 0u;
    edit.SelectedCompositeClip = 0u;
    mounted.Panel->ApplyPanelEditSnapshot(edit);
    ASSERT_NE(inspector.Switch("Muted"), nullptr);
    ASSERT_FALSE(inspector.Switch("Muted")->GetValue());

    PressKey(mounted, Input::kKeyCode_Backspace);
    ASSERT_NE(inspector.Switch("Muted"), nullptr);
    EXPECT_TRUE(inspector.Switch("Muted")->GetValue()) << "the rows of the deleted clip edit the next one";
}

// A number that is typed in a row of the timeline Inspector is one undo step, also without Enter: a press on another clip and
// an undo each end it first. The field ends its typing after that and brings the number to no clip again.
TEST_F(AnimationPanelReconcileTests, ATypedNumberOfATimelineRowIsAStepOfItsOwn)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_number_step")};
    const std::filesystem::path path = dir.Path() / "Boss.timeline";
    AnimationWindowPanel::PanelEditSnapshot shown;
    CompositeTrack& track = shown.CompositeModel.tracks.emplace_back();
    track.type = CompositeTrackType::Audio;
    track.clips.resize(2u);
    track.clips[0].offsetOnTimeline = 1.0f;
    track.clips[1].offsetOnTimeline = 5.0f;
    for (CompositeClip& clip : track.clips)
        clip.outTime = 2.0f;
    shown.SelectedCompositeTrack = 0u;
    shown.SelectedCompositeClip = 0u;
    WriteText(path, Editor::SaveTimelineDocumentFromCompositeModel(shown.CompositeModel).dump());
    Editor::UndoRedoService undo;
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    InspectorStandIn inspector(panel);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    panel.ApplyPanelEditSnapshot(shown);
    // 100 px per second from x = 0, one 24 px row from y = 0.
    TimeCompositeView& view = *panel.GetTimeCompositeView();
    UILayoutAccess::SetLastLayoutRect(view, 0.0f, 0.0f, 1000.0f, 200.0f);
    view.SetTimeRange(0.0f, 10.0f);
    view.SetHeaderOffset(0.0f);
    view.SetRowHeight(24.0f);
    const auto offsetField = [&inspector]() -> FloatField*
    {
        UIElement* row = EditorTesting::FindLabelRow(inspector.Rows, "Offset");
        return row ? EditorTesting::FindFirst<FloatField>(*row) : nullptr;
    };
    const auto savedOffsets = [&panel, &path]
    {
        EXPECT_TRUE(panel.SaveCurrentTimeline());
        TimeCompositeModel saved;
        EXPECT_TRUE(Editor::LoadCompositeModelFromTimelineDocument(nlohmann::json::parse(ReadText(path)), saved, nullptr));
        std::vector<float> offsets;
        for (const CompositeClip& clip : saved.tracks.at(0).clips)
            offsets.push_back(clip.offsetOnTimeline);
        return offsets;
    };
    const size_t stepsBefore = undo.GetUndoCount();

    ASSERT_NE(offsetField(), nullptr);
    ASSERT_NO_FATAL_FAILURE(TypeOver(*offsetField(), "2"));
    SendMouse(view, kEventMouseDown, 600.0f, 12.0f, false);
    SendMouse(view, kEventMouseUp, 600.0f, 12.0f, false);
    ASSERT_NE(offsetField(), nullptr);
    ASSERT_FLOAT_EQ(offsetField()->GetValue(), 5.0f) << "the press selected no other clip, so this test proves nothing";
    FloatField& second = *offsetField();
    inspector.Locked = true; // the edit builds no new rows below its own field
    ASSERT_NO_FATAL_FAILURE(TypeOver(second, "8"));
    ASSERT_NO_FATAL_FAILURE(PressEnter(second));
    ASSERT_EQ(savedOffsets(), (std::vector<float>{2.0f, 8.0f}));
    undo.Undo();
    EXPECT_EQ(savedOffsets(), (std::vector<float>{2.0f, 5.0f})) << "one undo took two numbers back";
    const auto undoAll = [&undo, stepsBefore]
    {
        while (undo.GetUndoCount() > stepsBefore)
            undo.Undo();
    };
    undoAll();
    EXPECT_EQ(savedOffsets(), (std::vector<float>{1.0f, 5.0f})) << "the number without Enter has no step";
    undo.Redo();
    EXPECT_EQ(view.GetSelectedClips(), (std::vector<std::pair<size_t, size_t>>{{0u, 0u}})) << "the step has the next clip";
    undoAll();

    // The numbers before and after a save are two steps.
    ASSERT_NO_FATAL_FAILURE(TypeOver(second, "6"));
    ASSERT_EQ(savedOffsets(), (std::vector<float>{1.0f, 6.0f}));
    ASSERT_NO_FATAL_FAILURE(TypeText(second, "1"));
    undo.Undo();
    EXPECT_EQ(savedOffsets(), (std::vector<float>{1.0f, 6.0f})) << "one undo took the saved number back too";
    undoAll();

    // A drag of the label of another row can come while the typing in this one goes on.
    UIElement* inRow = EditorTesting::FindLabelRow(inspector.Rows, "In");
    ASSERT_NE(inRow, nullptr);
    ASSERT_NO_FATAL_FAILURE(TypeOver(second, "6"));
    ASSERT_NO_FATAL_FAILURE(TypeOver(*inRow, "1"));
    undo.Undo();
    EXPECT_EQ(savedOffsets(), (std::vector<float>{1.0f, 6.0f})) << "one undo took the numbers of two rows back";
    undoAll();
    ASSERT_EQ(savedOffsets(), (std::vector<float>{1.0f, 5.0f}));

    ASSERT_NO_FATAL_FAILURE(TypeOver(second, "9"));
    undo.Undo();
    EXPECT_EQ(savedOffsets(), (std::vector<float>{1.0f, 5.0f})) << "the undo did not take the typed number back";
    ASSERT_NO_FATAL_FAILURE(LeaveField(second));
    EXPECT_EQ(savedOffsets(), (std::vector<float>{1.0f, 5.0f})) << "the number came back with no step";

    // Enter after a save ends a typing that is in its step already. The reset by a double-click after that is a new number.
    ASSERT_NO_FATAL_FAILURE(TypeOver(second, "7"));
    ASSERT_EQ(savedOffsets(), (std::vector<float>{1.0f, 7.0f}));
    ASSERT_NO_FATAL_FAILURE(PressEnter(second));
    const size_t stepsBeforeReset = undo.GetUndoCount();
    Label* label = EditorTesting::FindLabel(inspector.Rows, "Offset");
    ASSERT_NE(label, nullptr);
    SendMouse(*label, kEventMouseDown, 0.0f, 0.0f, true);
    SendMouse(*label, kEventMouseDown, 0.0f, 0.0f, true);
    SendMouse(*label, kEventMouseUp, 0.0f, 0.0f, false);
    ASSERT_FLOAT_EQ(second.GetValue(), 0.0f) << "the double-click reset nothing, so this test proves nothing";
    EXPECT_EQ(undo.GetUndoCount(), stepsBeforeReset + 1u);
    EXPECT_EQ(savedOffsets(), (std::vector<float>{1.0f, 0.0f}));
}

// The list on the left counts the clips of a track and of a lane, also after the copy and the delete of a clip.
TEST_F(AnimationPanelReconcileTests, TheListCountsTheClipsAfterACopyAndADelete)
{
    using PanelKind = AnimationWindowPanel::PanelKind;
    AnimationWindowPanel::PanelEditSnapshot edit = MakeTrackAndLane();
    edit.CompositeModel.tracks[0].type = CompositeTrackType::Audio;
    edit.CompositeModel.tracks[0].clips.resize(1u);
    edit.LaneModel.lanes[0].clips.resize(1u);
    edit.SelectedCompositeTrack = edit.SelectedCompositeClip = 0u;
    edit.SelectedLane = edit.SelectedLaneClip = 0u;
    for (const PanelKind kind : {PanelKind::Timeline, PanelKind::ClipEditor})
    {
        SCOPED_TRACE(kind == PanelKind::Timeline ? "a track" : "a lane");
        MountedPanel mounted(kind);
        ASSERT_TRUE(mounted.Bind());
        mounted.Panel->ApplyPanelEditSnapshot(edit);
        ASSERT_NE(EditorTesting::FindLabel(*mounted.Panel, "1 clip"), nullptr);
        PressKey(mounted, Input::kKeyCode_D);
        EXPECT_NE(EditorTesting::FindLabel(*mounted.Panel, "2 clips"), nullptr);
        PressKey(mounted, Input::kKeyCode_Backspace);
        EXPECT_NE(EditorTesting::FindLabel(*mounted.Panel, "1 clip"), nullptr);
    }
}

// A field that the editor does not know belongs to its clip. "sped" is one.
TEST_F(AnimationPanelReconcileTests, ACopyOfAClipAndTheUndoOfADeleteKeepItsUnknownField)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clipset_unknown_field")};
    const std::filesystem::path path = dir.Path() / "Combat.clipset";
    const std::string text = R"({"lanes": [{"clips": [{"name": "Slash", "sped": 2.0}]}]})";
    WriteText(path, text);
    Editor::UndoRedoService history;
    MountedPanel mounted(AnimationWindowPanel::PanelKind::ClipEditor);
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&history);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    AnimationWindowPanel::PanelEditSnapshot selected;
    std::string error;
    ASSERT_TRUE(DeserializeLaneClipModel(nlohmann::json::parse(text), selected.LaneModel, error)) << error;
    selected.SelectedLane = selected.SelectedLaneClip = 0u;
    panel.ApplyPanelEditSnapshot(selected);

    const auto savedClips = [&]
    {
        EXPECT_TRUE(panel.SaveCurrentClipSet());
        const nlohmann::json file = nlohmann::json::parse(ReadText(path)); // it must outlive the loop
        std::string clips;
        for (const nlohmann::json& clip : file["lanes"][0]["clips"])
            clips += clip.value("sped", 0.0) == 2.0 ? "kept " : "lost ";
        return clips;
    };
    PressKey(mounted, Input::kKeyCode_D);
    EXPECT_EQ(savedClips(), "kept kept ");
    PressKey(mounted, Input::kKeyCode_Backspace);
    PressKey(mounted, Input::kKeyCode_Backspace);
    ASSERT_EQ(savedClips(), "") << "a clip is left, so the undo below proves nothing";
    history.Undo();
    EXPECT_EQ(savedClips(), "kept ");
    history.Undo();
    EXPECT_EQ(savedClips(), "kept kept ");
}

// The undo of a clip edit builds the property rows again, and only one of two selected rows stays selected. That is no step, so
// a click that selects nothing else keeps the redo.
TEST_F(AnimationPanelReconcileTests, AClickAfterAnUndoKeepsTheRedoWithTwoSelectedRows)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_two_rows")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    for (const bool isCommand : {false, true})
    {
        SCOPED_TRACE(isCommand ? "the Delete command" : "a drag");
        Editor::UndoRedoService undo;
        MountedPanel mounted;
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
        mounted.Manager.GetDispatcher()->Drain();
        CurvesGraphView& curves = *panel.GetCurvesGraphView();
        for (const char* component : {"tree-component-y", "tree-component-x"})
        {
            mounted.ShowPropertyRows();
            UIElement* row = InspectorLayoutTesting::FindByClass(panel.GetPropertiesTree(), component);
            ASSERT_NE(row, nullptr);
            UIEvent press{};
            press.Id = kEventMouseDown;
            press.Target = press.CurrentTarget = row;
            press.ButtonDown = true;
            press.Mods = Input::kModShift;
            row->DispatchEvent(press);
            SendMouse(*row, kEventMouseUp, 0.0f, 0.0f, false);
        }
        curves.SelectKeyAtTime(0, 5.0f);
        const std::string start = ShownKeys(panel);
        if (isCommand)
            PressKey(mounted, Input::kKeyCode_Backspace);
        else
            ASSERT_NO_FATAL_FAILURE(DragStatsLabel(panel, "V:"));
        ASSERT_NE(ShownKeys(panel), start);
        undo.Undo();
        ASSERT_EQ(ShownKeys(panel), start);
        ASSERT_TRUE(undo.CanRedo());

        // 100 px per second from x = 0: the key at 5 s with the value 50, or a place without a key when none is selected.
        UILayoutAccess::SetLastLayoutRect(curves, 0.0f, 0.0f, 1000.0f, 200.0f);
        curves.SetTimeRange(0.0f, 10.0f);
        curves.SetValueRange(0.0f, 100.0f);
        const std::size_t selected = curves.GetSelectedKeyframes().size();
        const float x = selected == 0u ? 300.0f : 500.0f;
        SendMouse(curves, kEventMouseDown, x, 100.0f, true);
        SendMouse(curves, kEventMouseUp, x, 100.0f, false);
        ASSERT_EQ(curves.GetSelectedKeyframes().size(), selected);
        EXPECT_TRUE(undo.CanRedo()) << "the click made a step";
    }
}

// Remove closes the file, and an undo brings back what the file had. The question says that the unsaved edit is lost.
TEST_F(AnimationPanelReconcileTests, ARemovedFileComesBackWithAnUndoAndWithoutItsUnsavedEdit)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_remove")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    ASSERT_NO_FATAL_FAILURE(WriteClipOfTwoMoves(path));
    const std::string saved = ReadText(path);
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    const auto question = [&mounted]() { return OpenQuestion(mounted); };
    const auto namesALoss = [](ConfirmActionModal& modal)
    {
        std::vector<Label*> labels;
        EditorTesting::CollectAll<Label>(modal, labels);
        return std::ranges::any_of(labels, [](const Label* label)
                                   { return label->GetText().find("unsaved changes") != std::string::npos; });
    };
    panel.RemoveCurrentAnimationAsset();
    ASSERT_NE(question(), nullptr);
    EXPECT_FALSE(namesALoss(*question())) << "nothing is unsaved";
    Click(*FindButtonWithText(*question(), "Cancel"));
    EXPECT_TRUE(std::filesystem::exists(path));

    panel.GetCurvesGraphView()->SelectKeyAtTime(0, 5.0f);
    ASSERT_NO_FATAL_FAILURE(DragStatsLabel(panel, "V:"));
    ASSERT_TRUE(panel.HasUnsavedChanges());
    panel.RemoveCurrentAnimationAsset();
    ASSERT_NE(question(), nullptr);
    EXPECT_TRUE(namesALoss(*question()));
    Click(*FindButtonWithText(*question(), "Remove"));
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_TRUE(panel.GetCurrentAnimationPath().empty());
    EXPECT_FALSE(panel.HasUnsavedChanges());

    undo.Undo();
    EXPECT_EQ(ReadText(path), saved);
    EXPECT_EQ(panel.GetCurrentAnimationPath(), path);
    EXPECT_FALSE(panel.HasUnsavedChanges());

    // The clip of a model has no file of its own, so Remove would take the whole model.
    const std::filesystem::path model = dir.Path() / "Hero.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    ASSERT_TRUE(panel.OpenAnimationAssetPath(model));
    panel.RemoveCurrentAnimationAsset();
    EXPECT_EQ(question(), nullptr);
    EXPECT_TRUE(std::filesystem::exists(model));
}

// A Save after a Remove would write tracks that are still on the screen into the removed file.
TEST_F(AnimationPanelReconcileTests, ARemovedTimelineOrClipSetLeavesNoTracksOrLanes)
{
    for (const bool isTimeline : {true, false})
    {
        SCOPED_TRACE(isTimeline ? "timeline" : "clip set");
        const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_remove")};
        const std::filesystem::path path = dir.Path() / (isTimeline ? "Open.timeline" : "Open.clipset");
        const std::string saved = (isTimeline ? Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{})
                                              : SerializeLaneClipModel(LaneClipModel{})).dump();
        WriteText(path, saved);
        const char* emptyText = isTimeline ? "Create a new timeline or open an existing one to get started."
                                           : "Create a new clip set or open an existing one to get started.";
        Editor::UndoRedoService undo;
        MountedPanel mounted(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                        : AnimationWindowPanel::PanelKind::ClipEditor);
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
        panel.ApplyPanelEditSnapshot(MakeTrackAndLane());
        ASSERT_EQ(EditorTesting::FindLabel(panel, emptyText), nullptr);

        panel.RemoveCurrentAnimationAsset();
        std::vector<ConfirmActionModal*> questions;
        EditorTesting::CollectAll<ConfirmActionModal>(*mounted.Manager.GetRootElement(), questions);
        std::erase_if(questions, [](const ConfirmActionModal* question) { return !question->IsVisible(); });
        ASSERT_EQ(questions.size(), 1u);
        questions[0]->ChooseConfirm();
        EXPECT_FALSE(std::filesystem::exists(path));
        EXPECT_FALSE(panel.HasUnsavedChanges()) << "a quit names a file that is gone";
        EXPECT_NE(EditorTesting::FindLabel(panel, emptyText), nullptr) << "the window shows what the removed file had";

        undo.Undo();
        EXPECT_EQ(ReadText(path), saved);
        EXPECT_EQ(EditorTesting::FindLabel(panel, emptyText), nullptr) << "the undo opened no file";
        EXPECT_FALSE(panel.HasUnsavedChanges());
    }
}

// A file behind a link that leads out of the Assets folder is no asset of the project, so Remove takes it as little as
// the Assets panel does, and its row says why.
TEST_F(AnimationPanelReconcileTests, RemoveLeavesAFileBehindALinkOutOfTheAssetsFolder)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    const std::filesystem::path assets = timeline.Folder.Path() / "Assets";
    std::filesystem::create_directories(assets);
    ASSERT_TRUE(TestUtils::MakeFolderLink(assets / "Escape", timeline.Folder.Path()));
    timeline.Context.AssetsRoot = assets;
    AnimationWindowPanel& panel = *timeline.Mounted->Panel;
    ASSERT_TRUE(panel.OpenAnimationAssetPath(assets / "Escape" / timeline.File.filename()));

    UIElement rows;
    panel.SetOnTimelineInspectorRequested(
        [&rows](const std::string&, const std::function<void(UIElement*)>& build) { build(&rows); });
    panel.ShowAnimationManagerInspector();
    const Button* remove = FindButtonWithText(rows, "Remove");
    ASSERT_NE(remove, nullptr);
    EXPECT_FALSE(remove->IsEnabled());
    EXPECT_NE(remove->GetTooltip().find("behind the link \"Escape\""), std::string::npos) << remove->GetTooltip();
    EXPECT_TRUE(FindButtonWithText(rows, "Rename...")->IsEnabled());
    panel.RemoveCurrentAnimationAsset();
    EXPECT_EQ(OpenQuestion(*timeline.Mounted), nullptr) << "the window asks to remove the file";
}

// Duplicate opens a copy beside the file. The user edits the copy, then undoes. The undo asks, and the window stays
// with the copy. When the user agrees, the window goes back to the file. The redo brings the copy back as the user left
// it and opens it.
TEST_F(AnimationPanelReconcileTests, AnUndoOfADuplicateKeepsTheEditsOfTheCopy)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    ASSERT_NO_FATAL_FAILURE(timeline.RunMenuRow("Duplicate..."));
    const std::filesystem::path copy = timeline.Folder.Path() / "Rows Copy.timeline";
    ASSERT_EQ(ReadText(copy), OpenedTimelineFile::kText);
    EXPECT_EQ(timeline.Shown, copy);

    WriteText(copy, OpenedTimelineFile::kOtherText);
    EXPECT_FALSE(timeline.History.Undo());
    EXPECT_EQ(ReadText(copy), OpenedTimelineFile::kOtherText);
    EXPECT_EQ(timeline.Shown, copy);
    ASSERT_TRUE(timeline.History.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *timeline.History.GetRefusal();
    EXPECT_TRUE(timeline.History.ReplayAnyway(refusal)) << timeline.History.GetLastError();
    EXPECT_FALSE(std::filesystem::exists(copy));
    EXPECT_EQ(timeline.Shown, timeline.File);
    timeline.History.Redo();
    EXPECT_EQ(ReadText(copy), OpenedTimelineFile::kOtherText);
    EXPECT_EQ(timeline.Shown, copy);
}

// The user opens the first file again after the duplicate. The undo deletes the copy, and the window leaves the file
// and the Inspector alone. The redo brings the copy back, and the window stays with the first file.
TEST_F(AnimationPanelReconcileTests, AnUndoOfADuplicateThatIsNotOpenLeavesTheInspector)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    ASSERT_NO_FATAL_FAILURE(timeline.RunMenuRow("Duplicate..."));
    ASSERT_TRUE(timeline.Mounted->Panel->OpenAnimationAssetPath(timeline.File));
    timeline.Shown.clear();
    int pages = 0;
    timeline.Mounted->Panel->SetOnTimelineInspectorRequested(
        [&pages](const std::string&, const std::function<void(UIElement*)>&) { ++pages; });

    timeline.History.Undo();
    EXPECT_FALSE(std::filesystem::exists(timeline.Folder.Path() / "Rows Copy.timeline"));
    EXPECT_TRUE(timeline.Shown.empty());
    EXPECT_EQ(pages, 0) << "the undo put a page of the window into the Inspector";

    timeline.History.Redo();
    EXPECT_TRUE(std::filesystem::exists(timeline.Folder.Path() / "Rows Copy.timeline"));
    EXPECT_TRUE(timeline.Shown.empty()) << "the redo opened the copy";
}

// Another timeline takes the name of the removed one: the undo does not write over it, and the window does not open it.
// When the name is free again, the next undo brings the removed file back and opens it.
TEST_F(AnimationPanelReconcileTests, AnUndoOfARemoveKeepsAnotherFileAtThePath)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    ASSERT_NO_FATAL_FAILURE(timeline.Remove());
    WriteText(timeline.File, OpenedTimelineFile::kOtherText);
    timeline.Shown.clear();
    timeline.History.Undo();
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kOtherText);
    EXPECT_EQ(timeline.History.GetUndoCount(), 1u) << "the history shows the remove as undone";
    EXPECT_TRUE(timeline.Shown.empty()) << "the refused undo opened the other file";

    ASSERT_TRUE(std::filesystem::remove(timeline.File));
    timeline.History.Undo();
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kText);
    EXPECT_EQ(timeline.Shown, timeline.File);
}

// The user opens another timeline after the remove: the undo brings the removed file back and leaves the other one in
// the window.
TEST_F(AnimationPanelReconcileTests, AnUndoOfARemoveLeavesAnotherOpenFile)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    ASSERT_NO_FATAL_FAILURE(timeline.Remove());
    const std::filesystem::path other = timeline.Folder.Path() / "Other.timeline";
    WriteText(other, OpenedTimelineFile::kOtherText);
    ASSERT_TRUE(timeline.Mounted->Panel->OpenAnimationAssetPath(other));

    timeline.History.Undo();
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kText);
    EXPECT_EQ(timeline.Shown, other);
}

// The user closes the panel, then undoes the remove: the file comes back.
TEST_F(AnimationPanelReconcileTests, AnUndoOfARemoveNeedsNoOpenPanel)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    ASSERT_NO_FATAL_FAILURE(timeline.Remove());
    timeline.Mounted.reset();
    timeline.History.Undo();
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kText);
}

// Another timeline takes the old name of the renamed one: the undo does not write over it, and the window stays with
// the renamed file. When the name is free again, the next undo gives the file its old name and opens it.
TEST_F(AnimationPanelReconcileTests, AnUndoOfARenameKeepsAnotherFileAtThePath)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    ASSERT_NO_FATAL_FAILURE(timeline.Rename("Lines"));
    const std::filesystem::path renamed = timeline.Folder.Path() / "Lines.timeline";
    ASSERT_EQ(ReadText(renamed), OpenedTimelineFile::kText);
    EXPECT_EQ(timeline.Shown, renamed);

    WriteText(timeline.File, OpenedTimelineFile::kOtherText);
    timeline.History.Undo();
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kOtherText);
    EXPECT_EQ(ReadText(renamed), OpenedTimelineFile::kText);
    EXPECT_EQ(timeline.History.GetUndoCount(), 1u) << "the history shows the rename as undone";
    EXPECT_EQ(timeline.Shown, renamed);

    ASSERT_TRUE(std::filesystem::remove(timeline.File));
    timeline.History.Undo();
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kText);
    EXPECT_EQ(timeline.Shown, timeline.File);
}

// The user opens another timeline, or a clip, after the rename: the undo leaves it in the window.
TEST_F(AnimationPanelReconcileTests, AnUndoOfARenameLeavesAnotherOpenFile)
{
    for (const char* name : {"Other.timeline", "Other.anim"})
    {
        SCOPED_TRACE(name);
        OpenedTimelineFile timeline;
        ASSERT_NO_FATAL_FAILURE(timeline.Open());
        ASSERT_NO_FATAL_FAILURE(timeline.Rename("Lines"));
        const std::filesystem::path other = timeline.Folder.Path() / name;
        WriteText(other, other.extension() == ".anim" ? OpenedTimelineFile::kClipText : OpenedTimelineFile::kOtherText);
        ASSERT_TRUE(timeline.Mounted->Panel->OpenAnimationAssetPath(other));

        timeline.History.Undo();
        EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kText);
        EXPECT_EQ(timeline.Shown, other);
    }
}

// The user adds a key to a clip, renames the clip and adds one more. The rename reads no file, so each undo and each
// redo on both sides of it finds its clip, and a save after it goes to the name that the file has.
TEST_F(AnimationPanelReconcileTests, ARenameKeepsTheStepsOfAClip)
{
    OpenedTimelineFile clip("Walk.anim");
    ASSERT_NO_FATAL_FAILURE(clip.Open(OpenedTimelineFile::kClipText));
    const std::filesystem::path renamed = clip.Folder.Path() / "Run.anim";
    Button* addKey = clip.Mounted->FindButton("AnimationWindowAddKeyframe");
    DopeSheetView* sheet = clip.Mounted->Panel->GetDopeSheetView();
    ASSERT_TRUE(addKey && sheet);
    UILayoutAccess::SetLastLayoutRect(*sheet, 0.0f, 0.0f, 1000.0f, 200.0f);
    // The move of the playhead and the key are one undo step each.
    const auto addKeyAt = [&](float x)
    {
        sheet->SetTimeRange(0.0f, 10.0f); // 100 px per second
        SeekInDopeSheet(*sheet, x);
        Click(*addKey);
    };
    const auto undoKey = [&]()
    {
        clip.History.Undo();
        clip.History.Undo();
    };
    const auto redoKey = [&]()
    {
        clip.History.Redo();
        clip.History.Redo();
    };
    const auto savedKeys = [&](const std::filesystem::path& path)
    {
        EXPECT_TRUE(clip.Mounted->Panel->SaveCurrentClip());
        const nlohmann::json saved = nlohmann::json::parse(ReadText(path), nullptr, false);
        return saved.is_object() ? saved["channels"][0]["keys"].size() : size_t{0};
    };

    addKeyAt(50.0f);
    ASSERT_EQ(savedKeys(clip.File), 3u);
    ASSERT_NO_FATAL_FAILURE(clip.Rename("Run"));
    ASSERT_TRUE(std::filesystem::exists(renamed));
    addKeyAt(150.0f);
    EXPECT_EQ(savedKeys(renamed), 4u);

    undoKey();
    clip.History.Undo(); // the rename
    ASSERT_TRUE(std::filesystem::exists(clip.File));
    EXPECT_TRUE(clip.Mounted->Panel->HasUnsavedChanges()) << "the undo of the second key was lost";
    undoKey();
    EXPECT_EQ(savedKeys(clip.File), 2u) << "the step before the rename does not work";
    redoKey();
    clip.History.Redo(); // the rename
    redoKey();
    EXPECT_EQ(savedKeys(renamed), 4u) << "the step after the rename does not work";
    EXPECT_FALSE(std::filesystem::exists(clip.File)) << "a save wrote the clip under its old name";
}

// The user closes the panel, then undoes the rename: the file has its old name again.
TEST_F(AnimationPanelReconcileTests, AnUndoOfARenameNeedsNoOpenPanel)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    ASSERT_NO_FATAL_FAILURE(timeline.Rename("Lines"));
    timeline.Mounted.reset();
    timeline.History.Undo();
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kText);
}

// A name that another file has is refused with the reason, and no step comes.
TEST_F(AnimationPanelReconcileTests, ARenameToATakenNameSaysSo)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    WriteText(timeline.Folder.Path() / "Lines.timeline", OpenedTimelineFile::kOtherText);
    Editor::TestStubs::LastSceneViewNotice().clear();

    ASSERT_NO_FATAL_FAILURE(timeline.Rename("Lines"));
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "\"Rows.timeline\" was not renamed: 'Lines.timeline' already exists here. Choose another name.");
    EXPECT_EQ(ReadText(timeline.File), OpenedTimelineFile::kText);
    EXPECT_EQ(timeline.History.GetUndoCount(), 0u);
}

// A rename keeps the timeline open. The steps from before it and from after it still find the timeline.
TEST_F(AnimationPanelReconcileTests, ARenameKeepsTheStepsOfATimeline)
{
    OpenedTimelineFile timeline;
    ASSERT_NO_FATAL_FAILURE(timeline.Open());
    AnimationWindowPanel& panel = *timeline.Mounted->Panel;
    const auto drop = [&](const char* name, uint32 place)
    {
        UI::Interaction::DropRequest request{};
        request.hit.TargetId = place;
        request.payload = UI::Interaction::DragPayload::Create(
            Editor::AssetPathsDragPayload{{timeline.Folder.Path() / name}, {}, false});
        panel.GetTimeCompositeView()->PerformDrop(request);
    };
    const auto savedTracks = [&]
    {
        EXPECT_TRUE(panel.SaveCurrentTimeline());
        const bool renamed = std::filesystem::exists(timeline.Folder.Path() / "Lines.timeline");
        const nlohmann::json saved = nlohmann::json::parse(
            ReadText(renamed ? timeline.Folder.Path() / "Lines.timeline" : timeline.File), nullptr, false);
        return saved.is_object() ? saved["tracks"].size() : size_t{0};
    };
    drop("Walk.anim", 0u);
    ASSERT_EQ(savedTracks(), 2u) << "the drop made no track, so this test proves nothing";
    ASSERT_NO_FATAL_FAILURE(timeline.Rename("Lines"));
    drop("Run.anim", 1u); // place 0 is the track of the first clip, which would take this one too
    ASSERT_EQ(savedTracks(), 3u);

    timeline.History.Undo();
    EXPECT_EQ(savedTracks(), 2u) << "the step after the rename";
    timeline.History.Undo();
    EXPECT_TRUE(std::filesystem::exists(timeline.File)) << "the undo of the rename";
    timeline.History.Undo();
    EXPECT_EQ(savedTracks(), 1u) << "the step from before the rename was passed over";
    for (int step = 0; step < 3; ++step)
        timeline.History.Redo();
    EXPECT_EQ(savedTracks(), 3u);
    EXPECT_FALSE(std::filesystem::exists(timeline.File)) << "the save made a second file at the old name";
}

// After a lost graphics device nobody can answer a dialog. A timeline without a file gets one of its own then.
TEST_F(AnimationPanelReconcileTests, WithoutAScreenANewTimelineGetsAFileOfItsOwn)
{
    MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(mounted.Bind());
    mounted.Panel->ApplyPanelEditSnapshot(MakeTrackAndLane());
    const std::filesystem::path expected = FreeRecoveredPath(Assets().GetAssetRoot() / "NewTimeline.timeline");
    std::vector<std::string> texts;
    mounted.Panel->SaveUnsavedDocuments(nullptr, [&texts](std::vector<std::string> notSaved) { texts = std::move(notSaved); });
    const std::string saved = ReadText(expected);
    std::error_code ec;
    std::filesystem::remove(expected, ec);

    EXPECT_NE(saved.find("Glow"), std::string::npos) << "no file at " << PathToUtf8(expected);
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_NE(texts[0].find(PathToUtf8(expected)), std::string::npos) << texts[0];
    EXPECT_FALSE(mounted.Panel->HasUnsavedChanges());
}

// Expects the rows that Manage Animations shows for the file of the open clip. With an empty `reason` each row is on;
// else each is gray, and its tooltip starts with the reason.
void ExpectFileCommandRows(AnimationWindowPanel& panel, const std::string& reason)
{
    UIElement rows;
    panel.SetOnTimelineInspectorRequested(
        [&rows](const std::string&, const std::function<void(UIElement*)>& build) { build(&rows); });
    panel.ShowAnimationManagerInspector();
    panel.SetOnTimelineInspectorRequested({});
    for (const char* text : {"Duplicate...", "Rename...", "Remove"})
    {
        const Button* row = FindButtonWithText(rows, text);
        ASSERT_NE(row, nullptr) << text;
        EXPECT_EQ(row->IsEnabled(), reason.empty()) << text;
        const std::string& tooltip = row->GetTooltip();
        EXPECT_TRUE(reason.empty() ? tooltip.empty() : tooltip.starts_with(reason)) << text << ": " << tooltip;
    }
}

// The clip of a model has the path of the model's file, so a copy of that file would be a copy of the whole model. An
// edit gives the clip a path of its own, and a save gives it the file that the commands need.
TEST_F(AnimationPanelReconcileTests, DuplicateMakesNoCopyOfTheModelOfAClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_model_duplicate")};
    const std::filesystem::path model = dir.Path() / "Hero.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    const std::string modelBytes = ReadText(model);
    Editor::UndoRedoService undo;
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    AnimationWindowPanel& panel = *mounted.Panel;
    panel.SetUndoRedoService(&undo);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(model));
    ExpectFileCommandRows(panel, "This clip belongs to \"Hero.glb\".");
    panel.DuplicateCurrentAnimationAsset();
    EXPECT_FALSE(std::filesystem::exists(dir.Path() / "Hero Copy.glb"));
    EXPECT_FALSE(undo.CanUndo());
    EXPECT_EQ(panel.GetCurrentAnimationPath(), model);

    panel.GetTimelineState().currentTime = 0.5f;
    PressInsertKey(mounted);
    ExpectFileCommandRows(panel, "There is no file \"Hero_anim_0.anim\" on the disk. Save it first.");
    ASSERT_TRUE(panel.SaveCurrentClip());
    ExpectFileCommandRows(panel, "");
    panel.DuplicateCurrentAnimationAsset();
    EXPECT_TRUE(std::filesystem::exists(dir.Path() / "Hero_anim_0 Copy.anim"));
    EXPECT_FALSE(std::filesystem::exists(dir.Path() / "Hero Copy.glb"));
    EXPECT_EQ(ReadText(model), modelBytes);
}

TEST_F(AnimationPanelReconcileTests, RenameAsksForNoNewNameOfTheModelOfAClip)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_model_rename")};
    const std::filesystem::path model = dir.Path() / "Hero.glb";
    WriteText(model, TestFiles::ClipGlb(3u, 1.0f, "{}"));
    MountedPanel mounted;
    ASSERT_TRUE(mounted.Bind());
    ASSERT_TRUE(mounted.Panel->OpenAnimationAssetPath(model));
    mounted.Panel->RenameCurrentAnimationAsset();
    std::vector<RenameLayoutModal*> dialogs;
    EditorTesting::CollectAll<RenameLayoutModal>(*mounted.Manager.GetRootElement(), dialogs);
    EXPECT_TRUE(std::ranges::none_of(dialogs, [](const RenameLayoutModal* dialog) { return dialog->IsVisible(); }));
}

// What a color window or the rows of a locked Inspector edit while the timeline or the clip set changes below them.
enum class EditedItem
{
    LaneColor,
    TrackColor,
    TrackRow,
    ClipRow,
    ValueKeyRow,
    MethodKeyRow,
    AudioKeyRow,
    AnimationKeyRow,
};

constexpr uint32_t kPickedColor = 0xFF102030u;

template <typename TUse>
void UseItems(AnimationWindowPanel::PanelEditSnapshot& edit, EditedItem edited, TUse use)
{
    std::vector<CompositeTrack>& tracks = edit.CompositeModel.tracks;
    switch (edited)
    {
    case EditedItem::LaneColor: use(edit.LaneModel.lanes); return;
    case EditedItem::TrackColor: use(tracks); return;
    case EditedItem::TrackRow: use(tracks); return;
    case EditedItem::ClipRow: use(tracks[0].clips); return;
    case EditedItem::ValueKeyRow: use(tracks[0].valueKeys); return;
    case EditedItem::MethodKeyRow: use(tracks[0].methodKeys); return;
    case EditedItem::AudioKeyRow: use(tracks[0].audioKeys); return;
    case EditedItem::AnimationKeyRow: use(tracks[0].animationKeys); return;
    }
}

// Two lanes, or two tracks with two clips or two keys. The first item is selected.
AnimationWindowPanel::PanelEditSnapshot TwoItems(EditedItem edited)
{
    AnimationWindowPanel::PanelEditSnapshot edit;
    edit.CompositeModel.tracks.resize(2u);
    CompositeTrack& track = edit.CompositeModel.tracks[0];
    track.type = edited == EditedItem::ValueKeyRow       ? CompositeTrackType::Property
                 : edited == EditedItem::MethodKeyRow    ? CompositeTrackType::Method
                 : edited == EditedItem::AnimationKeyRow ? CompositeTrackType::Animation
                                                         : CompositeTrackType::Audio;
    track.clips.resize(1u);
    UseItems(edit, edited,
             [](auto& items)
             {
                 items.resize(2u);
                 if constexpr (requires { items[0].time; })
                     items[1].time = 1.0f;
                 else
                     items[1].name = "Second";
             });
    edit.SelectedCompositeTrack = 0u;
    edit.SelectedCompositeClip = 0u;
    if (edited >= EditedItem::ValueKeyRow)
    {
        edit.SelectedTimelineKeyTrack = 0u;
        edit.SelectedTimelineKeyType = track.type;
        edit.SelectedTimelineKey = 0u;
    }
    return edit;
}

// The same edit as the color window or the row makes.
template <typename TItem>
void EditItem(TItem& item, EditedItem edited)
{
    if constexpr (requires { item.muted; })
        item.muted = true;
    else if constexpr (requires { item.time; })
        item.time = 7.0f;
    else if constexpr (requires { item.enabled; })
    {
        if (edited == EditedItem::TrackRow)
            item.enabled = false;
        else
            item.color = kPickedColor;
    }
    else
        item.color = kPickedColor;
}

// A color window and the rows of a locked Inspector stay open while the timeline or the clip set changes. They edit the item
// that they were opened for at its new place, and nothing when it is gone.
TEST_F(AnimationPanelReconcileTests, AnOpenWindowOrRowEditsOnlyItsOwnItem)
{
    enum class Change { Delete, Move, OtherFile };
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_open_rows")};
    for (const EditedItem edited : {EditedItem::LaneColor, EditedItem::TrackColor, EditedItem::TrackRow, EditedItem::ClipRow,
                                    EditedItem::ValueKeyRow, EditedItem::MethodKeyRow, EditedItem::AudioKeyRow,
                                    EditedItem::AnimationKeyRow})
        for (const Change change : {Change::Delete, Change::Move, Change::OtherFile})
        {
            SCOPED_TRACE(std::format("item {} change {}", static_cast<int>(edited), static_cast<int>(change)));
            const bool isLane = edited == EditedItem::LaneColor;
            using PanelKind = AnimationWindowPanel::PanelKind;
            MountedPanel mounted(isLane ? PanelKind::ClipEditor : PanelKind::Timeline);
            ASSERT_TRUE(mounted.Bind());
            AnimationWindowPanel& panel = *mounted.Panel;
            InspectorStandIn inspector(panel);
            ColorPickerCallbacks colorWindow;
            panel.SetOpenColorPickerWindow(
                [&colorWindow](uint32_t, float, ColorPickerCallbacks callbacks) { colorWindow = std::move(callbacks); });
            const std::string stem = std::format("{}_{}", static_cast<int>(edited), static_cast<int>(change));
            const std::filesystem::path path = dir.Path() / (stem + (isLane ? ".clipset" : ".timeline"));
            s_AnsweredPath = path;
            const auto savedText = [&mounted, &path]
            {
                Click(*mounted.FindButton("AnimationWindowSave"));
                return ReadText(path);
            };

            AnimationWindowPanel::PanelEditSnapshot content = TwoItems(edited);
            panel.ApplyPanelEditSnapshot(content);
            if (edited == EditedItem::LaneColor || edited == EditedItem::TrackColor)
            {
                UIElement* swatch = InspectorLayoutTesting::FindByClass(&panel, "animationwindow-sequencer-color-swatch");
                ASSERT_NE(swatch, nullptr);
                SendMouse(*swatch, kEventMouseDown, 0.0f, 0.0f, true);
                ASSERT_TRUE(colorWindow.onApply);
            }
            inspector.Locked = true;

            if (change == Change::OtherFile)
                content = TwoItems(edited);
            else
                UseItems(content, edited,
                         [change](auto& items)
                         {
                             if (change == Change::Delete)
                                 items.erase(items.begin());
                             else
                                 std::swap(items[0], items[1]);
                         });
            panel.ApplyPanelEditSnapshot(content);
            const std::string changed = savedText();
            ASSERT_FALSE(changed.empty());

            if (colorWindow.onApply)
                colorWindow.onApply(kPickedColor, 1.0f);
            else if (Toggle* toggle = inspector.Switch(edited == EditedItem::TrackRow ? "Enabled" : "Muted"))
                toggle->SetValue(!toggle->GetValue());
            if (UIElement* time = EditorTesting::FindLabelRow(inspector.Rows, "Time"))
            {
                auto* field = EditorTesting::FindFirst<FloatField>(*time);
                ASSERT_NE(field, nullptr);
                ASSERT_NO_FATAL_FAILURE(TypeOver(*field, "7"));
                ASSERT_NO_FATAL_FAILURE(PressEnter(*field));
            }
            const std::string after = savedText();

            if (change == Change::Move)
                UseItems(content, edited, [edited](auto& items) { EditItem(items[1], edited); });
            panel.ApplyPanelEditSnapshot(content);
            const std::string wanted = savedText();
            EXPECT_EQ(after, wanted);
            EXPECT_EQ(wanted != changed, change == Change::Move) << "the file shows no edit, so this test proves nothing";
        }
}

// The copy of a clip is another clip, by the shortcut and by Alt and a drag. The rows of the first one close when it is deleted.
TEST_F(AnimationPanelReconcileTests, TheRowsOfADeletedClipNeverEditItsCopy)
{
    AnimationWindowPanel::PanelEditSnapshot edit = TwoItems(EditedItem::ClipRow);
    std::vector<CompositeClip>& clips = edit.CompositeModel.tracks[0].clips;
    clips[0].outTime = clips[1].outTime = 2.0f;
    clips[1].offsetOnTimeline = 6.0f;
    for (const bool isDrag : {false, true})
    {
        SCOPED_TRACE(isDrag ? "Alt and a drag" : "the shortcut");
        Editor::UndoRedoService undo;
        MountedPanel mounted(AnimationWindowPanel::PanelKind::Timeline);
        ASSERT_TRUE(mounted.Bind());
        AnimationWindowPanel& panel = *mounted.Panel;
        panel.SetUndoRedoService(&undo);
        InspectorStandIn inspector(panel);
        panel.ApplyPanelEditSnapshot(edit);
        ASSERT_NE(inspector.Switch("Muted"), nullptr);
        inspector.Locked = true;
        // 100 px per second from x = 0, one 24 px row from y = 0.
        TimeCompositeView& view = *panel.GetTimeCompositeView();
        UILayoutAccess::SetLastLayoutRect(view, 0.0f, 0.0f, 1000.0f, 200.0f);
        view.SetTimeRange(0.0f, 10.0f);
        view.SetHeaderOffset(0.0f);
        view.SetRowHeight(24.0f);

        if (isDrag)
        {
            UIEvent press{};
            press.Id = kEventMouseDown;
            press.Target = press.CurrentTarget = &view;
            press.ButtonDown = true;
            press.X = 100.0f;
            press.Y = 12.0f;
            press.Mods = Input::kModAlt;
            view.DispatchEvent(press);
            SendMouse(view, kEventMouseUp, 100.0f, 12.0f, false);
        }
        else
            PressKey(mounted, Input::kKeyCode_D);
        ASSERT_EQ(view.GetSelectedClips(), (std::vector<std::pair<size_t, size_t>>{{0u, 1u}})) << "nothing was copied";
        ASSERT_NE(inspector.Switch("Muted"), nullptr) << "the rows of a clip that is still there went away";

        Button* row = FindButtonWithText(panel, "Track 1");
        ASSERT_NE(row, nullptr);
        Click(*row); // selects the first clip of the track
        PressKey(mounted, Input::kKeyCode_Backspace);
        EXPECT_EQ(inspector.Switch("Muted"), nullptr) << "the rows of the deleted clip edit its copy";
    }
}
