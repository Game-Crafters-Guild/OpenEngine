// The Scribe panel: a state-tree program file opens in it through the asset opener, the folder menu's
// Create > AI Program item writes a program that opens and compiles, its states show as an outline in file
// order, a state is added and removed in the outline, an edit writes the file back through the writer, a refusal
// shows on the row it names, and undo restores the edited field.
#include <gtest/gtest.h>

#include "AIECS/AiRegistry.h"
#include "AIECS/AiSignal.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "ECS/ModuleRegistration.h"
#include "Editor/Registries/AssetOpenerRegistry.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "Editor/Registries/EditorPanelRegistry.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "InspectorLayoutFixture.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Panels/Scribe/ScribeDocument.h"
#include "Panels/Scribe/ScribePanel.h"
#include "Panels/Scribe/ScribeWorkspace.h"
#include "Types/FormatNumber.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/FloatRangeField.h"
#include "UI/Controls/InspectorActionButton.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIEvents.h"
#include "UI/UiDispatcher.h"
#include "UI/UIManager.h"
#include "UndoRedo/UndoRedoService.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"
#include "ScopedNewFilesDenied.h"
#include "ScopedReadOnlyFile.h"
#include "SettingsPanelStub.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UIElementSearch.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
using Row = ScribeOutlineRow;

constexpr const char* kGuardProgram = R"({ "root": { "id": 1, "name": "Guard", "children": [
  { "id": 2, "name": "Patrol", "tasks": ["Walk"], "transitions": [ { "to": 3, "on": "event", "event": "Alarm" } ] },
  { "id": 3, "name": "Chase", "tasks": ["Walk"], "enterIf": "SeesEnemy",
    "transitions": [ { "to": 2, "on": "timeout", "ticks": 100 } ] } ] } })";

constexpr const char* kCommanderProgram = R"({ "root": { "id": 1, "name": "Commander", "policy": "utility",
  "utility": { "commitmentMargin": 0.1, "minimumTicks": 20 }, "children": [
  { "id": 2, "name": "Attack", "tasks": ["Walk"], "option": { "weight": 2, "considerations": [
    { "input": "ReadySoldiers", "min": 0, "max": 6, "curve": { "preset": "linear" } },
    { "input": "Morale", "curve": { "preset": "logistic", "shape": 8 } } ] } },
  { "id": 3, "name": "Wait", "tasks": ["Walk"], "option": { "considerations": [
    { "input": "Threat", "curve": { "preset": "linear" } } ] } } ] } })";

AIECS::AiTaskStatus TickWalk(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

void TestNothing(const ECS::World&, const AIECS::AiArguments&, std::span<const ECS::EntityHandle>, std::span<uint8> out)
{
    for (uint8& value : out)
        value = 0;
}

void ReadNothing(const ECS::World&, std::span<const ECS::EntityHandle>, std::span<float32> out)
{
    for (float32& value : out)
        value = 0.0f;
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A fixture program in the writer's own form, so that a save of an unedited program writes the same text.
std::string CanonicalProgram(const char* program)
{
    AIECS::AiStateTreeSource source;
    std::string error;
    std::string text;
    EXPECT_TRUE(AIECS::ParseAiStateTreeSource(program, source, error)) << error;
    EXPECT_TRUE(AIECS::WriteAiStateTree(source, text, error)) << error;
    return text;
}

// The Guard program of another person, in which the state Patrol has another name.
std::string PulledProgram(const std::string& patrol)
{
    std::string program = kGuardProgram;
    return CanonicalProgram(program.replace(program.find("Patrol"), 6, patrol).c_str());
}

std::vector<const Row*> RowsOfKind(const std::vector<Row>& rows, Row::Kind kind)
{
    std::vector<const Row*> out;
    for (const Row& row : rows)
        if (row.RowKind == kind)
            out.push_back(&row);
    return out;
}

class ScribePanelTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        Directory = TestUtils::MakeUniqueTempDirectory("ScribePanelTests");
        std::filesystem::create_directories(Directory);
        File = Directory / "Guard.scribe";
        std::ofstream(File, std::ios::binary) << CanonicalProgram(kGuardProgram);
        Names.RegisterTask({nullptr, &TickWalk, nullptr, "Walk"});
        Names.RegisterEventType("Alarm");
        Names.RegisterEventType("Retreat");
    }

    // Writes the Commander program, a Utility state with two options, over the fixture file.
    void WriteCommander()
    {
        std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
        for (const char* input : {"ReadySoldiers", "Morale", "Threat"})
            Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, input);
    }

    void TearDown() override
    {
        std::error_code ignored;
        std::filesystem::remove_all(Directory, ignored);
    }

    std::shared_ptr<ScribeDocument> Open()
    {
        std::string error;
        std::shared_ptr<ScribeDocument> document = ScribeDocument::Open(File, &Undo, &Names, error);
        EXPECT_NE(document, nullptr) << error;
        return document;
    }

    std::filesystem::path Directory;
    std::filesystem::path File;
    AIECS::AiRegistry Names;
    UndoRedoService Undo;
};

const std::filesystem::path kLayoutRelative = std::filesystem::path("UI") / "panels" / "Scribe" / "ScribePanel.uxml";

bool WaitUntil(const std::function<bool()>& condition)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

const UIElement* FindByClass(const UIElement& element, const char* className)
{
    if (element.HasClass(className))
        return &element;
    for (const std::unique_ptr<UIElement>& child : element.GetChildren())
        if (const UIElement* found = FindByClass(*child, className))
            return found;
    return nullptr;
}

// The heading over the fields as one line: the texts of its shown words, with a space between them; empty while the
// heading is hidden.
std::string HeadingText(const UIElement& panel)
{
    const UIElement* heading = FindByClass(panel, "scribe-details-heading");
    if (!heading || heading->HasClass("hidden"))
        return {};
    std::string text;
    for (const std::unique_ptr<UIElement>& child : heading->GetChildren())
        if (const Label* word = dynamic_cast<const Label*>(child.get()); word && !word->HasClass("hidden"))
            text += (text.empty() ? "" : " ") + word->GetText();
    return text;
}

// The number of row badges under `element` whose tooltip is `refusal`.
size_t CountBadgesFor(const UIElement& element, const std::string& refusal)
{
    size_t count = element.HasClass("scribe-row-badge") && element.GetTooltip() == refusal ? 1 : 0;
    for (const std::unique_ptr<UIElement>& child : element.GetChildren())
        count += CountBadgesFor(*child, refusal);
    return count;
}

// The first child of `root` that is a T; null when there is none.
template <typename T>
T* FindChildOfType(UIElement& root)
{
    for (const std::unique_ptr<UIElement>& child : root.GetChildren())
        if (T* found = dynamic_cast<T*>(child.get()))
            return found;
    return nullptr;
}

using EditorTesting::FindFirst;

// The outline row whose text label reads `text`; null when there is none.
UIElement* FindRowWithText(UIElement& element, const std::string& text)
{
    if (element.HasClass("scribe-row"))
    {
        const Label* label = dynamic_cast<const Label*>(FindByClass(element, "scribe-row-text"));
        return label && label->GetText() == text ? &element : nullptr;
    }
    for (const std::unique_ptr<UIElement>& child : element.GetChildren())
        if (UIElement* found = FindRowWithText(*child, text))
            return found;
    return nullptr;
}

// Runs the posted actions and one interactive update with its layout.
void LayOut(UIManager& manager)
{
    manager.GetDispatcher()->Drain();
    manager.Update(1.0f / 60.0f, /*interactive=*/true);
}

// True when the point (`x`, `y`), in layout coordinates, is inside the layout box of `element`.
bool ContainsPoint(const UIElement& element, float x, float y)
{
    return x >= element.GetLayoutX() && x < element.GetLayoutX() + element.GetLayoutWidth() &&
           y >= element.GetLayoutY() && y < element.GetLayoutY() + element.GetLayoutHeight();
}

// The last outline row whose text label reads `text`; null when there is none.
UIElement* FindLastRowWithText(UIElement& element, const std::string& text)
{
    if (element.HasClass("scribe-row"))
        return FindRowWithText(element, text);
    const std::vector<std::unique_ptr<UIElement>>& children = element.GetChildren();
    for (auto child = children.rbegin(); child != children.rend(); ++child)
        if (UIElement* found = FindLastRowWithText(**child, text))
            return found;
    return nullptr;
}

// The action button under `root` whose text is `text`; null when there is none.
EditorUI::InspectorActionButton* FindAction(UIElement& root, const std::string& text)
{
    if (auto* button = dynamic_cast<EditorUI::InspectorActionButton*>(&root); button && button->GetText() == text)
        return button;
    for (const std::unique_ptr<UIElement>& child : root.GetChildren())
        if (EditorUI::InspectorActionButton* found = FindAction(*child, text))
            return found;
    return nullptr;
}

void SendPointer(UIElement& element, EventId id, float x)
{
    UIEvent event{};
    event.Id = id;
    event.X = x;
    event.ButtonDown = id == kEventMouseDown || id == kEventMouseMove;
    event.Target = &element;
    event.CurrentTarget = &element;
    element.DispatchEvent(event);
}

// Adds each outline row under `element` to `rows`, in the outline's order.
void CollectRows(const UIElement& element, std::vector<const UIElement*>& rows)
{
    if (element.HasClass("scribe-row"))
        rows.push_back(&element);
    for (const std::unique_ptr<UIElement>& child : element.GetChildren())
        CollectRows(*child, rows);
}

// The command id of the folder menu's Create > AI Program item; 0 when no module registers it.
uint32_t CreateAiProgramCommand()
{
    for (const EditorDirectoryMenuItemSnapshot& item : EditorMenuRegistry::Get().DirectoryMenuSnapshot())
        if (item.Path == "Create/AI Program")
            return item.CommandId;
    return 0;
}

// The Scribe panel of `workspace` as the root of `manager`, 600 by 400 pixels.
ScribePanel* ShowPanel(UIManager& manager, const std::shared_ptr<ScribeWorkspace>& workspace)
{
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    manager.SetRoot(std::move(owned));
    UILayoutAccess::SetLastLayoutRect(*panel, 0.0f, 0.0f, 600.0f, 400.0f);
    panel->OnPostLayout();
    return panel;
}

// Selects the option Attack and returns the text editor of its Weight field; null when either is missing.
TextInput* SelectAttackWeight(UIManager& manager, ScribePanel& panel)
{
    UIElement* attack = nullptr;
    if (!WaitUntil(
            [&manager, &attack, &panel]
            {
                manager.GetDispatcher()->Drain();
                attack = FindRowWithText(panel, "Attack");
                return attack != nullptr;
            }))
        return nullptr;
    SendPointer(*attack, kEventMouseDown, 0.0f);
    FloatField* weight = nullptr;
    if (!WaitUntil(
            [&manager, &weight, &panel]
            {
                manager.GetDispatcher()->Drain();
                weight = FindFirst<FloatField>(panel);
                return weight != nullptr;
            }))
        return nullptr;
    return FindChildOfType<TextInput>(*weight);
}

// Lays the panel out at `width` and returns the notice text when it starts with `expected`, or the last text
// after the wait.
std::string NoticeTextAtWidth(UIManager& manager, ScribePanel& panel, float width, const std::string& expected)
{
    UILayoutAccess::SetLastLayoutRect(panel, 0.0f, 0.0f, width, 291.0f);
    panel.OnPostLayout();
    std::string text;
    WaitUntil(
        [&manager, &panel, &text, &expected]
        {
            manager.GetDispatcher()->Drain();
            const Label* notice = dynamic_cast<const Label*>(FindByClass(panel, "scribe-notice"));
            text = notice ? notice->GetText() : std::string();
            return text.starts_with(expected);
        });
    return text;
}

// The panel binds its shipped layout through the editor source. The headless engine mounts none, so the
// suite mounts a copy of the staged layout and removes it at the end.
class ScribePanelLayoutTests : public ScribePanelTests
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
        s_Root = TestUtils::MakeUniqueTempDirectory("ScribePanelLayoutTests");
        std::filesystem::create_directories((s_Root / kLayoutRelative).parent_path());
        std::filesystem::copy_file(TestPaths::ExecutableDirectory() / "Assets" / kLayoutRelative,
                                   s_Root / kLayoutRelative);

        AssetSourceDesc source{};
        source.Alias = std::string(kAssetSourceAliasEditor);
        source.Root = s_Root;
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(Assets().RegisterSource(source)) << "the editor source alias was already mounted";
        Assets().WaitForStartupScan(kAssetSourceAliasEditor);
    }

    static void TearDownTestSuite()
    {
        bool removed = false;
        if (Assets().BeginUnregisterSource(kAssetSourceAliasEditor, [&removed](bool) { removed = true; }))
        {
            EXPECT_TRUE(WaitUntil(
                [&removed]
                {
                    Assets().Update();
                    return removed;
                }));
        }
        std::error_code ignored;
        std::filesystem::remove_all(s_Root, ignored);
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    static inline std::filesystem::path s_Root;
};
} // namespace

// An open of a .scribe file goes to the Scribe opener, which opens the panel and shows the file in it.
TEST_F(ScribePanelTests, AnOpenOfAProgramFileShowsItInTheScribePanel)
{
    // The registries are the process's; the undo service they keep outlives every test.
    static UndoRedoService registeredUndo;
    ScribePanel::Register(&registeredUndo);
    std::vector<std::string> openedPanels;
    EditorPanelRegistry::Get().SetPanelOpener([&openedPanels](const std::string& id) { openedPanels.push_back(id); });

    EXPECT_TRUE(AssetOpenerRegistry::Get().Open(File));
    EditorPanelRegistry::Get().SetPanelOpener({});

    EXPECT_EQ(openedPanels, std::vector<std::string>{kScribePanelId});
    EditorPanelDescriptor descriptor;
    ASSERT_TRUE(EditorPanelRegistry::Get().TryGetPanel(kScribePanelId, descriptor));
    std::unique_ptr<UIElement> panel = descriptor.Factory();
    auto* scribe = dynamic_cast<ScribePanel*>(panel.get());
    ASSERT_NE(scribe, nullptr);
    ASSERT_NE(scribe->GetDocument(), nullptr) << "the panel shows no program after the open";
    EXPECT_EQ(scribe->GetDocument()->GetPath(), File);
}

// The folder menu's Create > AI Program item writes a program as one undo step and asks the reveal for the file.
// The program opens and compiles: one root state, no refusal. An undo of the create removes the file. The test's
// reveal records the file and does not select it.
TEST_F(ScribePanelTests, CreateAiProgramWritesAProgramThatOpensAndAnUndoOfTheCreateRemovesIt)
{
    // The registries are the process's; the undo service they keep outlives every test.
    static UndoRedoService registeredUndo;
    ScribePanel::Register(&registeredUndo);
    const uint32_t command = CreateAiProgramCommand();
    ASSERT_NE(command, 0u) << "the Scribe panel registers no Create > AI Program item";

    const size_t undoSteps = registeredUndo.GetUndoCount();
    std::filesystem::path created;
    ASSERT_TRUE(EditorMenuRegistry::Get().TryInvokeDirectoryItem(
        command, Directory, [&created](const std::filesystem::path& file) { created = file; }, {}));
    ASSERT_EQ(created, Directory / "NewAIProgram.scribe") << "the reveal got no file";
    EXPECT_EQ(registeredUndo.GetUndoCount(), undoSteps + 1);
    ASSERT_TRUE(std::filesystem::exists(created));

    std::string error;
    const std::shared_ptr<ScribeDocument> document = ScribeDocument::Open(created, &Undo, &Names, error);
    ASSERT_NE(document, nullptr) << error;
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;
    EXPECT_FALSE(document->IsDirty());
    const AIECS::AiStateTreeSource& source = document->GetSource();
    ASSERT_EQ(source.Definition.States.size(), 1u);
    EXPECT_EQ(source.Definition.States[0].ParentId, AI::StateTreeDefinition::kNoParent);
    EXPECT_EQ(AIECS::StateTitle(source, 0), "Root");

    registeredUndo.Undo();
    EXPECT_FALSE(std::filesystem::exists(created)) << "an undo of the create left the file";
}

// A create in a folder that the user cannot write records no undo step and does not call the reveal; the folder menu
// gets the item and the folder as a failed create, so that it tells the user.
TEST_F(ScribePanelTests, CreateAiProgramInAFolderThatCannotBeWrittenReportsTheFailureAndAddsNoUndoStep)
{
    static UndoRedoService registeredUndo;
    ScribePanel::Register(&registeredUndo);
    const uint32_t command = CreateAiProgramCommand();
    ASSERT_NE(command, 0u) << "the Scribe panel registers no Create > AI Program item";
    const std::filesystem::path locked = Directory / "Locked";
    std::filesystem::create_directories(locked);
    const ScopedNewFilesDenied denied(locked);
    ASSERT_TRUE(denied.IsDenied()) << "the test cannot deny new files in " << locked.string();
    if (std::ofstream(locked / "Probe.txt").is_open())
        GTEST_SKIP() << "the user that runs the test can still write " << locked.string();

    const size_t undoSteps = registeredUndo.GetUndoCount();
    std::filesystem::path created;
    std::filesystem::path failedIn;
    std::string failedItem;
    ASSERT_TRUE(EditorMenuRegistry::Get().TryInvokeDirectoryItem(
        command, locked, [&created](const std::filesystem::path& file) { created = file; },
        [&failedIn, &failedItem](std::string_view item, const std::filesystem::path& folder) {
            failedItem = item;
            failedIn = folder;
        }));
    EXPECT_TRUE(created.empty()) << "the reveal got " << created.string() << ", which was not written";
    EXPECT_EQ(failedIn, locked) << "the failed create was not reported";
    EXPECT_EQ(failedItem, "Create/AI Program");
    EXPECT_EQ(registeredUndo.GetUndoCount(), undoSteps) << "a create that wrote nothing recorded an undo step";
    EXPECT_TRUE(std::filesystem::is_empty(locked));
}

TEST_F(ScribePanelTests, TheOutlineListsTheStatesInFileOrderWithTheirItems)
{
    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    const std::vector<Row> rows = document->BuildOutline();

    const std::vector<const Row*> states = RowsOfKind(rows, Row::Kind::State);
    ASSERT_EQ(states.size(), 3u);
    EXPECT_EQ(states[0]->Text, "Guard");
    EXPECT_EQ(states[1]->Text, "Patrol");
    EXPECT_EQ(states[2]->Text, "Chase");
    EXPECT_EQ(states[0]->Depth, 0);
    EXPECT_EQ(states[2]->Depth, 1);
    EXPECT_EQ(states[0]->Detail, "picks the first child") << "a state with children shows its policy in words";
    EXPECT_EQ(states[1]->Detail, "") << "a state without children has no policy to show";

    const std::vector<const Row*> conditions = RowsOfKind(rows, Row::Kind::EnterCondition);
    ASSERT_EQ(conditions.size(), 1u);
    EXPECT_EQ(conditions[0]->Text, "SeesEnemy");
    EXPECT_EQ(conditions[0]->State, states[2]->State);
    const std::vector<const Row*> transitions = RowsOfKind(rows, Row::Kind::Transition);
    ASSERT_EQ(transitions.size(), 2u);
    EXPECT_EQ(transitions[0]->Text, "Chase");
    EXPECT_EQ(transitions[0]->Detail, "on event Alarm");
    EXPECT_EQ(transitions[1]->Detail, "after 100 ticks");

    const std::vector<const Row*> groups = RowsOfKind(rows, Row::Kind::Group);
    ASSERT_EQ(groups.size(), 2u);
    EXPECT_EQ(groups[0]->Text, "Events");
    EXPECT_EQ(groups[1]->Text, "Inputs");
    EXPECT_EQ(RowsOfKind(rows, Row::Kind::Name).front()->Text, "Alarm");
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;
}

TEST_F(ScribePanelTests, ASavedRenameChangesOnlyTheNameInTheFile)
{
    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    const std::string before = ReadText(File);
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->RenameState(1, "Wander");
    EXPECT_TRUE(document->IsDirty());
    std::string error;
    ASSERT_EQ(document->Save(error), DocumentSave::Saved) << error;

    std::string expected = before;
    const size_t at = expected.find("\"Patrol\"");
    ASSERT_NE(at, std::string::npos) << before;
    expected.replace(at, 8, "\"Wander\"");
    EXPECT_EQ(ReadText(File), expected);
    EXPECT_FALSE(document->IsDirty());
}

// The question before a quit names the unsaved program. A save that fails gives the reason and keeps the edits. Another
// project without a save closes the program.
TEST_F(ScribePanelTests, TheQuestionBeforeAQuitIsForTheProgramToo)
{
    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    ScribeWorkspace workspace(&Undo, &Names);
    workspace.Open(File);
    ASSERT_NE(workspace.GetDocument(), nullptr) << workspace.GetOpenError();
    EXPECT_TRUE(NamesOfAllUnsavedDocuments().empty());
    workspace.GetDocument()->RenameState(1, "Wander");
    EXPECT_EQ(NamesOfAllUnsavedDocuments(), std::vector<std::string>{"Guard.scribe"});

    UIElement root;
    std::vector<std::string> notSaved;
    const auto save = [&]
    { SaveAllUnsavedDocuments(&root, [&](std::vector<std::string> texts) { notSaved = std::move(texts); }); };
    {
        const TestUtils::ScopedReadOnlyFile readOnly(File);
        save();
    }
    ASSERT_EQ(notSaved.size(), 1u);
    EXPECT_NE(notSaved.front().find("'Guard.scribe' was not saved"), std::string::npos) << notSaved.front();
    EXPECT_TRUE(workspace.GetDocument()->IsDirty());

    save();
    EXPECT_TRUE(notSaved.empty());
    EXPECT_NE(ReadText(File).find("\"Wander\""), std::string::npos);
    EXPECT_TRUE(NamesOfAllUnsavedDocuments().empty());

    workspace.GetDocument()->RenameState(1, "Lost");
    DiscardAllUnsavedDocuments();
    EXPECT_EQ(workspace.GetDocument(), nullptr);
    EXPECT_EQ(ReadText(File).find("\"Lost\""), std::string::npos);
}

// A save puts a new file in place of the program's file and never writes into the old one, so a save that fails keeps
// the old program whole. A hard link to the old file keeps its bytes.
TEST_F(ScribePanelTests, ASaveReplacesTheProgramFileAndDoesNotWriteIntoIt)
{
    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    const std::string before = ReadText(File);
    const std::filesystem::path link = Directory / "Guard.link";
    std::filesystem::create_hard_link(File, link);
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->RenameState(1, "Wander");
    std::string error;
    ASSERT_EQ(document->Save(error), DocumentSave::Saved) << error;

    EXPECT_EQ(ReadText(link), before);
    EXPECT_NE(ReadText(File), before);
}

TEST_F(ScribePanelTests, ARefusalShowsOnTheRowItNamesAndClearsWhenTheEditFixesIt)
{
    Names.RegisterCondition(&TestNothing, "Alerted");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    ASSERT_EQ(document->GetRefusals().size(), 1u);
    EXPECT_EQ(document->GetRefusals()[0].StateId, 3u);
    EXPECT_EQ(document->GetRefusals()[0].Item, AI::StateTreeCompileItem::EnterCondition);

    const std::vector<Row> rows = document->BuildOutline();
    std::vector<const Row*> refused;
    for (const Row& row : rows)
        if (!row.Refusal.empty())
            refused.push_back(&row);
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_EQ(refused[0]->RowKind, Row::Kind::EnterCondition);
    EXPECT_EQ(refused[0]->Text, "SeesEnemy");
    EXPECT_EQ(refused[0]->Refusal, "Chase > Enter if SeesEnemy: the game does not register the condition 'SeesEnemy'. "
                                   "Choose another condition in Enter if, or register it in the game's code with "
                                   "GE_REGISTER_AI_CONDITION; the row is accepted when the code reloads.")
        << "the refusal names its row, then gives the fix in its field first";

    document->SetEnterCondition(2, "Alerted");
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;
    for (const Row& row : document->BuildOutline())
        EXPECT_TRUE(row.Refusal.empty()) << row.Text << ": " << row.Refusal;
}

// A program that does not compile still gets its name check, so each row that needs a fix shows at once.
TEST_F(ScribePanelTests, ACompileRefusalAndAnUnknownNameShowOnTheirRowsAtOnce)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << R"({ "root": { "id": 1, "name": "Guard", "children": [
  { "id": 2, "name": "Patrol", "tasks": ["Walk"], "transitions": [ { "to": 9, "on": "event", "event": "Alarm" } ] },
  { "id": 3, "name": "Chase", "tasks": ["Walk"], "enterIf": "SeesEnemy" } ] } })";
    Names.RegisterCondition(&TestNothing, "Alerted");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    ASSERT_EQ(document->GetRefusals().size(), 2u);
    EXPECT_EQ(document->GetRefusals()[0].Item, AI::StateTreeCompileItem::Transition) << "the compile refusal is first";
    EXPECT_EQ(document->GetRefusals()[1].Item, AI::StateTreeCompileItem::EnterCondition);

    std::vector<const Row*> refused;
    const std::vector<Row> rows = document->BuildOutline();
    for (const Row& row : rows)
        if (!row.Refusal.empty())
            refused.push_back(&row);
    ASSERT_EQ(refused.size(), 2u);
    EXPECT_EQ(refused[0]->RowKind, Row::Kind::Transition);
    EXPECT_NE(refused[0]->Refusal.find("this transition goes to a state that is not in the program"),
              std::string::npos)
        << refused[0]->Refusal;
    EXPECT_EQ(refused[1]->RowKind, Row::Kind::EnterCondition);
    EXPECT_EQ(refused[1]->Refusal.rfind("Chase > Enter if SeesEnemy: the game does not register the "
                                        "condition 'SeesEnemy'.",
                                        0),
              0u)
        << refused[1]->Refusal;

    document->SetEnterCondition(2, "Alerted");
    ASSERT_EQ(document->GetRefusals().size(), 1u);
    EXPECT_EQ(document->GetRefusals()[0].Item, AI::StateTreeCompileItem::Transition);
    for (const Row& row : document->BuildOutline())
    {
        if (row.RowKind == Row::Kind::EnterCondition)
        {
            EXPECT_TRUE(row.Refusal.empty()) << row.Text << ": " << row.Refusal;
        }
    }
}

// The arguments of a condition are not arguments of another condition, so a new Enter if condition drops them.
TEST_F(ScribePanelTests, AnotherEnterIfConditionDropsTheArgumentsOfTheOldOne)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << R"({ "root": { "id": 1, "name": "Guard", "children": [
  { "id": 2, "name": "Chase", "tasks": ["Walk"],
    "enterIf": { "name": "SeesEnemy", "arguments": { "range": 12 } } } ] } })";
    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    Names.RegisterCondition(&TestNothing, "Alerted");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    ASSERT_EQ(document->GetSource().States.size(), 2u);
    ASSERT_EQ(document->GetSource().States[1].EnterIfArguments.Size(), 1u);

    document->SetEnterCondition(1, "SeesEnemy");
    EXPECT_EQ(document->GetSource().States[1].EnterIfArguments.Size(), 1u) << "the same condition keeps its arguments";
    document->SetEnterCondition(1, "Alerted");
    EXPECT_TRUE(document->GetSource().States[1].EnterIfArguments.Empty());
}

// A signal row of a program file shows as a signal row with its id, an event edit does not turn it into an event row,
// and a save writes the row back as the file holds it.
TEST_F(ScribePanelTests, ASignalRowShowsItsIdAndTheDocumentWritesItBackUnchanged)
{
    const std::string program = CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard", "children": [
  { "id": 2, "name": "Idle", "tasks": ["Walk"], "transitions": [
    { "to": 3, "on": "signal", "signal": "6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f" } ] },
  { "id": 3, "name": "Alert", "tasks": ["Walk"] } ] } })");
    std::ofstream(File, std::ios::binary | std::ios::trunc) << program;
    const AIECS::AiSignal signals[] = {{GUID("6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f"), "Gate entered"}};
    ASSERT_TRUE(Names.SetSignals(signals));
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    const std::vector<Row> rows = document->BuildOutline();
    const std::vector<const Row*> transitions = RowsOfKind(rows, Row::Kind::Transition);
    ASSERT_EQ(transitions.size(), 1u);
    EXPECT_EQ(transitions[0]->Detail, "on signal 6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f");
    for (const Row& row : rows)
        EXPECT_TRUE(row.Refusal.empty()) << row.Text << ": " << row.Refusal;
    const std::vector<const Row*> names = RowsOfKind(rows, Row::Kind::Name);
    ASSERT_EQ(names.size(), 1u);
    EXPECT_EQ(names[0]->Text, "signal 6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f");

    document->SetTransitionEvent(1, 0, "Alarm");
    EXPECT_FALSE(document->IsDirty()) << "an event edit leaves a signal row as it is";
    document->RenameState(1, "Wait");
    std::string error;
    ASSERT_EQ(document->Save(error), DocumentSave::Saved) << error;
    std::string expected = program;
    const size_t at = expected.find("\"Idle\"");
    ASSERT_NE(at, std::string::npos) << program;
    expected.replace(at, 6, "\"Wait\"");
    EXPECT_EQ(ReadText(File), expected);
}

TEST_F(ScribePanelTests, UndoRestoresTheEditedFieldAndRedoAppliesItAgain)
{
    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->SetTransitionEvent(1, 0, "Retreat");
    document->RenameState(2, "Hunt");
    ASSERT_EQ(Undo.GetUndoCount(), 2u);
    EXPECT_EQ(document->GetSource().States[2].Name, "Hunt");
    EXPECT_EQ(document->GetSource().EventNames, std::vector<std::string>{"Retreat"});

    Undo.Undo();
    EXPECT_EQ(document->GetSource().States[2].Name, "Chase");
    Undo.Undo();
    EXPECT_EQ(document->GetSource().EventNames, std::vector<std::string>{"Alarm"});
    EXPECT_FALSE(document->IsDirty()) << "the program is back to the file's text";

    Undo.Redo();
    EXPECT_EQ(document->GetSource().EventNames, std::vector<std::string>{"Retreat"});
    EXPECT_TRUE(document->IsDirty());
}

// A pull changed the file of a program with an unsaved edit. The save writes nothing until the user gives up the text that
// the question is about; a newer text asks again.
TEST_F(ScribePanelTests, ASaveAsksBeforeItReplacesAProgramThatChangedOnDisk)
{
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    document->RenameState(2, "Hunt");
    std::string error;
    for (const char* name : {"Stand", "Sleep"})
    {
        const std::string pulled = PulledProgram(name);
        std::ofstream(File, std::ios::binary | std::ios::trunc) << pulled;
        EXPECT_EQ(document->Save(error), DocumentSave::ChangedOnDisk) << name;
        EXPECT_EQ(ReadText(File), pulled);
        EXPECT_TRUE(document->IsDirty());
        document->AcceptDiskChange();
    }
    EXPECT_EQ(document->Save(error), DocumentSave::Saved) << error;
    EXPECT_NE(ReadText(File).find("Hunt"), std::string::npos) << ReadText(File);
}

TEST_F(ScribePanelTests, TheQuestionAboutAChangedProgramCanTakeTheTextOfTheFile)
{
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    document->RenameState(2, "Hunt");
    const std::string pulled = PulledProgram("Stand");
    std::ofstream(File, std::ios::binary | std::ios::trunc) << pulled;
    UIElement window;
    int saves = 0;
    int cancels = 0;
    const auto save = [&]
    {
        SaveProgramOrAsk(document, window, [&](const std::string& error) { ++saves; EXPECT_EQ(error, ""); },
                         [&] { ++cancels; });
        return dynamic_cast<SaveSceneChangesModal*>(window.FindById(HashStringId("ChangedFileQuestion")));
    };

    SaveSceneChangesModal* question = save();
    ASSERT_NE(question, nullptr);
    question->ChooseCancel();
    EXPECT_EQ(cancels, 1);
    EXPECT_EQ(document->GetSource().States[2].Name, "Hunt");
    ASSERT_EQ(save(), question);
    question->ChooseSave();
    EXPECT_EQ(saves, 1);
    EXPECT_EQ(document->GetSource().States[1].Name, "Stand");
    EXPECT_FALSE(document->IsDirty());
    EXPECT_EQ(ReadText(File), pulled);
}

// The program is saved, and a pull brings another one, which the document takes. An undo of the edit from before does not
// put the old program back, so a save changes no byte.
TEST_F(ScribePanelTests, AnUndoKeepsTheProgramThatCameFromOutsideUntilTheUserGivesItUp)
{
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    document->RenameState(2, "Hunt");
    std::string error;
    ASSERT_EQ(document->Save(error), DocumentSave::Saved) << error;
    const std::string pulled = PulledProgram("Stand");
    std::ofstream(File, std::ios::binary | std::ios::trunc) << pulled;
    ASSERT_TRUE(document->Reload(error)) << error;

    EXPECT_FALSE(Undo.Undo());
    EXPECT_EQ(document->GetSource().States[1].Name, "Stand");
    EXPECT_EQ(document->Save(error), DocumentSave::Saved) << error;
    EXPECT_EQ(ReadText(File), pulled);
    ASSERT_TRUE(Undo.GetRefusal().has_value());
    EXPECT_NE(Undo.GetLastError().find("Guard.scribe"), std::string::npos) << Undo.GetLastError();

    EXPECT_TRUE(Undo.ReplayAnyway(*Undo.GetRefusal()));
    EXPECT_EQ(document->GetSource().States[1].Name, "Patrol");
    EXPECT_TRUE(Undo.Redo());
    EXPECT_EQ(document->GetSource().States[1].Name, "Stand");
}

// Add Child State adds the last child of the root as one undo step. Its id is one that no state has and no transition
// goes to: the transition to 4, which no state has, stays refused and does not go to the new state. Save writes the
// writer's text of the program with the new state.
TEST_F(ScribePanelTests, AddChildStateTakesAnIdThatNoStateOrTransitionUsesAsOneUndoStep)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard",
  "children": [ { "id": 2, "name": "Patrol", "tasks": ["Walk"], "transitions": [ { "to": 4, "on": "timeout", "ticks": 5 } ] },
  { "id": 3, "name": "Chase", "tasks": ["Walk"] } ] } })");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    const uint16 added = document->AddChildState(0);
    ASSERT_EQ(added, 3u) << "the new state is not the last child of the root";
    EXPECT_EQ(document->GetSource().Definition.States[added].Id, 5u) << "the new state takes the id of a transition";
    EXPECT_EQ(document->GetSource().Definition.States[added].ParentId, 1u);
    EXPECT_EQ(document->GetSource().States[added].Name, "New State");
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    const std::vector<Row> rows = document->BuildOutline();
    const std::vector<const Row*> transitions = RowsOfKind(rows, Row::Kind::Transition);
    ASSERT_EQ(transitions.size(), 1u);
    EXPECT_FALSE(transitions[0]->Refusal.empty()) << "the transition to 4 goes to a state";

    std::string error;
    ASSERT_EQ(document->Save(error), DocumentSave::Saved) << error;
    EXPECT_EQ(ReadText(File), CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard",
  "children": [ { "id": 2, "name": "Patrol", "tasks": ["Walk"], "transitions": [ { "to": 4, "on": "timeout", "ticks": 5 } ] },
  { "id": 3, "name": "Chase", "tasks": ["Walk"] }, { "id": 5, "name": "New State" } ] } })"));

    Undo.Undo();
    EXPECT_EQ(document->GetSource().Definition.States.size(), 3u);
    Undo.Redo();
    ASSERT_EQ(document->GetSource().Definition.States.size(), 4u);
    EXPECT_EQ(document->GetSource().Definition.States[3].Id, 5u);
}

// A child of a child goes after the states under its parent, and a second new state gets a name of its own, because a
// repeated name is refused.
TEST_F(ScribePanelTests, AddChildStateGoesAfterTheStatesUnderItsParentWithANameOfItsOwn)
{
    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    EXPECT_EQ(document->AddChildState(1), 2u);
    EXPECT_EQ(document->AddChildState(1), 3u) << "the second child of Patrol is not after the first";
    const AIECS::AiStateTreeSource& source = document->GetSource();
    ASSERT_EQ(source.States.size(), 5u);
    EXPECT_EQ(source.States[2].Name, "New State");
    EXPECT_EQ(source.States[3].Name, "New State 2");
    EXPECT_EQ(source.Definition.States[3].ParentId, 2u);
    EXPECT_EQ(source.States[4].Name, "Chase");
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;

    EXPECT_EQ(document->AddChildState(0), 5u) << "the new child of Guard is not its last child, after Chase";
    EXPECT_EQ(source.States[5].Name, "New State 3");
}

// Remove State removes the state and the states under it as one undo step. Each transition to a removed state keeps
// its row and shows a refusal with the fix, not only the first one that the compile names. The root stays. Undo puts
// the states back.
TEST_F(ScribePanelTests, RemoveStateRemovesTheStatesUnderItAndEachTransitionToThemIsRefused)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard",
  "children": [ { "id": 2, "name": "Patrol", "children": [ { "id": 5, "name": "Look", "tasks": ["Walk"] } ] },
  { "id": 3, "name": "Chase", "tasks": ["Walk"], "transitions": [ { "to": 2, "on": "timeout", "ticks": 100 },
    { "to": 5, "on": "timeout", "ticks": 50 } ] } ] } })");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    ASSERT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;

    ASSERT_EQ(document->RemoveState(1), 2u) << "Patrol and the state under it are not the two removed states";
    ASSERT_EQ(document->GetSource().States.size(), 2u) << "the state under Patrol stays";
    EXPECT_EQ(document->GetSource().States[1].Name, "Chase");
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    const std::vector<Row> rows = document->BuildOutline();
    const std::vector<const Row*> transitions = RowsOfKind(rows, Row::Kind::Transition);
    ASSERT_EQ(transitions.size(), 2u) << "a transition to a removed state lost its row";
    const std::string reason = "This transition goes to a state that is not in the program. If you removed the "
                               "state, undo the removal. If not, set the transition's target to a state of this "
                               "program in the program file (.scribe).";
    for (const Row* transition : transitions)
    {
        EXPECT_EQ(transition->Text, "a missing state") << "the row names the removed state by its id";
        EXPECT_TRUE(transition->MissingTarget);
        EXPECT_EQ(transition->Reason, reason) << "a transition to a removed state has no refusal";
    }
    EXPECT_EQ(transitions[0]->Refusal,
              "Chase > To a missing state: this transition goes to a state that is not in the program. If you "
              "removed the state, undo the removal. If not, set the transition's target to a state of this program "
              "in the program file (.scribe).");

    EXPECT_EQ(document->RemoveState(0), 0u) << "the root was removed";
    EXPECT_EQ(Undo.GetUndoCount(), 1u);

    Undo.Undo();
    ASSERT_EQ(document->GetSource().States.size(), 4u);
    EXPECT_EQ(document->GetSource().States[2].Name, "Look");
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;
    EXPECT_FALSE(document->IsDirty());
}

// The option of a child of a Utility state goes with its state: Add Child State adds an option of weight 1, and Remove
// State removes the option with its considerations, so the next option keeps its own.
TEST_F(ScribePanelTests, AddAndRemoveStateKeepEachOptionWithItsState)
{
    WriteCommander();
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    const uint16 added = document->AddChildState(0);
    ASSERT_EQ(added, 3u);
    uint16 utility = Row::kNoState;
    const AI::OptionSet::Option* option = document->FindOption(added, utility);
    ASSERT_NE(option, nullptr) << "the new child of the Utility state has no option";
    EXPECT_EQ(option->Weight, 1.0f);
    EXPECT_EQ(option->ConsiderationCount, 0u);

    ASSERT_EQ(document->RemoveState(1), 1u);
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;
    const AIECS::AiStateTreeSource& source = document->GetSource();
    ASSERT_EQ(source.States[1].Name, "Wait");
    option = document->FindOption(1, utility);
    ASSERT_NE(option, nullptr);
    ASSERT_EQ(option->ConsiderationCount, 1u) << "Wait took the considerations of Attack";
    const AI::OptionSet::Consideration& kept = source.Definition.States[0].Utility.Considerations[option->FirstConsideration];
    EXPECT_EQ(source.InputNames[kept.Column], "Threat");
    EXPECT_EQ(document->FindOption(2, utility)->ConsiderationCount, 0u);

    Undo.Undo();
    Undo.Undo();
    EXPECT_FALSE(document->IsDirty()) << "the undo does not give back the file's program";
}

// A state at the deepest level that the file holds cannot take a child: the file would refuse it.
TEST_F(ScribePanelTests, AStateAtTheDeepestLevelCannotTakeAChild)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "children": [
  { "id": 2, "children": [ { "id": 3, "children": [ { "id": 4, "children": [ { "id": 5, "children": [
  { "id": 6, "children": [ { "id": 7, "children": [ { "id": 8 } ] } ] } ] } ] } ] } ] } ] } })");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    ASSERT_EQ(document->GetSource().States.size(), 8u);

    EXPECT_TRUE(document->CanAddChildState(6));
    EXPECT_FALSE(document->CanAddChildState(7));
    EXPECT_EQ(document->AddChildState(7), Row::kNoState);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

// A state that runs a program has that program's root as its one child, so it takes no child of its own.
TEST_F(ScribePanelTests, AStateThatRunsAProgramCannotTakeAChild)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "children": [
  { "id": 2, "program": { "asset": "5b1c2d3e-4f50-4a61-9b72-c3d4e5f60718" } } ] } })");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    ASSERT_EQ(document->GetSource().States.size(), 2u);

    EXPECT_TRUE(document->CanAddChildState(0));
    EXPECT_FALSE(document->CanAddChildState(1));
    EXPECT_EQ(document->AddChildState(1), Row::kNoState);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

// The refused row carries the inspector's badge classes, so that the badge draws as the red error pill.
TEST_F(ScribePanelLayoutTests, ARefusedRowShowsTheInspectorErrorBadge)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    manager.SetRoot(std::move(owned));
    UILayoutAccess::SetLastLayoutRect(*panel, 0.0f, 0.0f, 600.0f, 400.0f);
    panel->OnPostLayout();

    const UIElement* badge = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &badge, panel]
        {
            manager.GetDispatcher()->Drain();
            badge = FindByClass(*panel, "scribe-row-badge");
            return badge != nullptr;
        }))
        << "no badge on the row of the unknown condition SeesEnemy";
    EXPECT_TRUE(badge->HasClass("inspector-section-header-badge"));
    EXPECT_TRUE(badge->HasClass("inspector-section-header-badge-error"));
}

// A panel narrower than 480 px gives the count of refused rows alone in the notice, with the causes in its tooltip.
// A wider panel gives the causes in the notice.
TEST_F(ScribePanelLayoutTests, ANarrowPanelGivesTheCountOfRefusedRowsAloneInTheNotice)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    manager.SetRoot(std::move(owned));

    const std::string wideText = "1 condition is not registered: SeesEnemy. Select a row marked Refused to see its fix.";
    const std::string narrowText = "Refused: 1 row needs a fix. Select a row marked Refused to see its fix.";
    EXPECT_EQ(NoticeTextAtWidth(manager, *panel, 360.0f, narrowText), narrowText);
    EXPECT_EQ(FindByClass(*panel, "scribe-notice")->GetTooltip(), wideText);
    EXPECT_EQ(NoticeTextAtWidth(manager, *panel, 600.0f, wideText), wideText);
}

// A selected row that is refused shows its refusal over its fields in an error notice, at every width. The heading
// names the row, so the notice does not name it again.
TEST_F(ScribePanelLayoutTests, ASelectedRefusedRowShowsItsRefusalOverItsFields)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    manager.SetRoot(std::move(owned));
    UILayoutAccess::SetLastLayoutRect(*panel, 0.0f, 0.0f, 600.0f, 400.0f);
    panel->OnPostLayout();

    UIElement* row = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &row, panel]
        {
            manager.GetDispatcher()->Drain();
            row = FindRowWithText(*panel, "SeesEnemy");
            return row != nullptr;
        }));
    SendPointer(*row, kEventMouseDown, 0.0f);
    const EditorUI::InspectorNotice* notice = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &notice, panel]
        {
            manager.GetDispatcher()->Drain();
            UIElement* details = panel->FindById(HashStringId("ScribeDetailsFields"));
            notice = details ? FindFirst<EditorUI::InspectorNotice>(*details) : nullptr;
            return notice != nullptr;
        }))
        << "no refusal over the fields of the selected row";
    EXPECT_TRUE(notice->HasClass("inspector-notice-error"));
    const Label* text = dynamic_cast<const Label*>(FindByClass(*notice, "inspector-notice-text"));
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetText().rfind("The game does not register the condition 'SeesEnemy'.", 0), 0u)
        << text->GetText();
    EXPECT_EQ(HeadingText(*panel), "Chase > Enter if SeesEnemy");
}

// The registry refuses a repeated state name once; the badge shows on every state row with that name.
TEST_F(ScribePanelLayoutTests, EachStateWithARepeatedNameShowsTheBadge)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    for (uint16 state = 0; state < 3; ++state)
        workspace->GetDocument()->RenameState(state, "Lookout");
    UIManager manager{nullptr, &Assets()};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    manager.SetRoot(std::move(owned));
    UILayoutAccess::SetLastLayoutRect(*panel, 0.0f, 0.0f, 600.0f, 400.0f);
    panel->OnPostLayout();

    const std::string refusal = "3 states are named Lookout. Give each state its own name.";
    size_t badges = 0;
    WaitUntil(
        [&manager, &badges, &refusal, panel]
        {
            manager.GetDispatcher()->Drain();
            badges = CountBadgesFor(*panel, refusal);
            return badges == 3;
        });
    EXPECT_EQ(badges, 3u) << "one badge for each state named Lookout";
    // The three Lookout rows and the Enter if SeesEnemy row.
    const std::string narrowText = "Refused: 4 rows need a fix. Select a row marked Refused to see its fix.";
    EXPECT_EQ(NoticeTextAtWidth(manager, *panel, 360.0f, narrowText), narrowText);
}

// The open prompt goes on the window's root, so its backdrop covers the whole window and not the panel only.
TEST_F(ScribePanelLayoutTests, TheOpenPromptOverUnsavedEditsCoversTheWindow)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    workspace->GetDocument()->RenameState(2, "Hunt");
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement* root = manager.GetRootElement();
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    root->AddChild(std::move(owned));

    panel->Refresh();
    EXPECT_EQ(FindByClass(*panel, "modal-overlay"), nullptr) << "the prompt covers the panel only";
    EXPECT_NE(FindByClass(*root, "modal-overlay"), nullptr) << "no prompt for the open over unsaved edits";
}

// The Save of the open prompt asks to confirm a refused program, as the Save button does. A cancel of the
// confirm cancels the open and keeps the shown program with its edits.
TEST_F(ScribePanelLayoutTests, TheSaveOfTheOpenPromptAsksToConfirmARefusedProgram)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    const std::shared_ptr<ScribeDocument> shown = workspace->GetDocument();
    ASSERT_NE(shown, nullptr);
    ASSERT_FALSE(shown->GetRefusals().empty()) << "the program must be refused for this test";
    shown->RenameState(2, "Hunt");
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement* root = manager.GetRootElement();
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    root->AddChild(std::move(owned));

    panel->Refresh();
    SaveSceneChangesModal* openPrompt = FindChildOfType<SaveSceneChangesModal>(*root);
    ASSERT_NE(openPrompt, nullptr) << "no prompt for the open over unsaved edits";
    openPrompt->ChooseSave();
    ConfirmActionModal* saveConfirm = FindChildOfType<ConfirmActionModal>(*root);
    ASSERT_NE(saveConfirm, nullptr) << "the Save wrote a refused program without asking";
    EXPECT_TRUE(saveConfirm->IsVisible());
    EXPECT_TRUE(shown->IsDirty());
    panel->Refresh();
    EXPECT_FALSE(openPrompt->IsVisible()) << "the open prompt showed again over the confirm";

    saveConfirm->ChooseCancel();
    EXPECT_TRUE(workspace->GetPendingOpen().empty()) << "the cancel kept the open waiting";
    EXPECT_EQ(workspace->GetDocument(), shown);
    EXPECT_TRUE(shown->IsDirty());
}

// The file of the shown program changes while an open waits for the save of its edits. The save asks about the file, the
// open prompt stays away from that question, and its Cancel ends the open.
TEST_F(ScribePanelLayoutTests, AnOpenWaitsWhileItsSaveAsksAboutAChangedFile)
{
    const std::filesystem::path other = Directory / "Other.scribe";
    std::filesystem::copy_file(File, other);
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    const std::shared_ptr<ScribeDocument> shown = workspace->GetDocument();
    ASSERT_NE(shown, nullptr);
    ASSERT_FALSE(shown->GetRefusals().empty()) << "the program must be refused for this test";
    shown->RenameState(2, "Hunt");
    workspace->Open(other);
    UIManager manager{nullptr, &Assets()};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement* root = manager.GetRootElement();
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    root->AddChild(std::move(owned));

    panel->Refresh();
    SaveSceneChangesModal* openPrompt = FindChildOfType<SaveSceneChangesModal>(*root);
    ASSERT_NE(openPrompt, nullptr) << "no prompt for the open over unsaved edits";
    const std::string pulled = PulledProgram("Stand");
    std::ofstream(File, std::ios::binary | std::ios::trunc) << pulled;
    openPrompt->ChooseSave();
    ConfirmActionModal* saveConfirm = FindChildOfType<ConfirmActionModal>(*root);
    ASSERT_NE(saveConfirm, nullptr);
    saveConfirm->ChooseConfirm();
    auto* question = dynamic_cast<SaveSceneChangesModal*>(root->FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_TRUE(question && question->IsVisible());
    panel->Refresh();
    EXPECT_FALSE(openPrompt->IsVisible()) << "the open prompt showed again over the question";
    EXPECT_EQ(workspace->GetPendingOpen(), other);

    question->ChooseCancel();
    panel->Refresh();
    EXPECT_FALSE(openPrompt->IsVisible());
    EXPECT_TRUE(workspace->GetPendingOpen().empty()) << "the cancel kept the open waiting";
    EXPECT_EQ(workspace->GetDocument(), shown);
    EXPECT_TRUE(shown->IsDirty());
    EXPECT_EQ(ReadText(File), pulled);
}

TEST_F(ScribePanelLayoutTests, TheRefusedSaveConfirmationIgnoresEnterAndNumPadEnter)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    const std::shared_ptr<ScribeDocument> shown = workspace->GetDocument();
    ASSERT_NE(shown, nullptr);
    ASSERT_FALSE(shown->GetRefusals().empty()) << "the program must be refused for this test";
    shown->RenameState(2, "Hunt");
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement* root = manager.GetRootElement();
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    root->AddChild(std::move(owned));

    panel->Refresh();
    SaveSceneChangesModal* openPrompt = FindChildOfType<SaveSceneChangesModal>(*root);
    ASSERT_NE(openPrompt, nullptr);
    openPrompt->ChooseSave();
    ConfirmActionModal* saveConfirm = FindChildOfType<ConfirmActionModal>(*root);
    ASSERT_NE(saveConfirm, nullptr);
    ASSERT_TRUE(saveConfirm->IsVisible());
    manager.DrainDeferredActionsOnce();

    EXPECT_TRUE(manager.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(saveConfirm->IsVisible());
    EXPECT_TRUE(shown->IsDirty());

    EXPECT_TRUE(manager.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(saveConfirm->IsVisible());
    EXPECT_TRUE(shown->IsDirty());

    EXPECT_TRUE(manager.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    EXPECT_FALSE(saveConfirm->IsVisible());
    EXPECT_TRUE(workspace->GetPendingOpen().empty());
    EXPECT_TRUE(shown->IsDirty());
}

// The open prompt's buttons have ids of their own: a lookup by id finds the button of the shown prompt, not the
// button of the scene editor's hidden prompt earlier in the window.
TEST_F(ScribePanelLayoutTests, TheOpenPromptButtonsHaveIdsOfTheirOwn)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    ASSERT_NE(workspace->GetDocument(), nullptr);
    workspace->GetDocument()->RenameState(2, "Hunt");
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement* root = manager.GetRootElement();
    root->AddChild(std::make_unique<SaveSceneChangesModal>("scene"));
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    root->AddChild(std::move(owned));

    panel->Refresh();
    SaveSceneChangesModal* openPrompt = nullptr;
    for (const auto& child : root->GetChildren())
        if (auto* prompt = dynamic_cast<SaveSceneChangesModal*>(child.get()); prompt && prompt->IsVisible())
            openPrompt = prompt;
    ASSERT_NE(openPrompt, nullptr) << "no prompt for the open over unsaved edits";
    for (const char* id : {"scribe-save-changes-dont-save", "scribe-save-changes-cancel", "scribe-save-changes-save"})
    {
        const UIElement* button = root->FindById(HashStringId(id));
        while (button && button != openPrompt)
            button = button->GetParent();
        EXPECT_EQ(button, openPrompt) << id << " is not a button of the shown prompt";
    }
}

// The open prompt takes the focus at the next drain, so Enter and Escape reach it.
TEST_F(ScribePanelLayoutTests, TheOpenPromptTakesTheFocusAtTheNextDrain)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    ASSERT_NE(workspace->GetDocument(), nullptr);
    workspace->GetDocument()->RenameState(2, "Hunt");
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement* root = manager.GetRootElement();
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    root->AddChild(std::move(owned));

    panel->Refresh();
    SaveSceneChangesModal* openPrompt = FindChildOfType<SaveSceneChangesModal>(*root);
    ASSERT_NE(openPrompt, nullptr) << "no prompt for the open over unsaved edits";
    manager.GetDispatcher()->Drain();
    const UIElement* focused = root->FindById(HashStringId(manager.GetFocusedElementId()));
    while (focused && focused != openPrompt)
        focused = focused->GetParent();
    EXPECT_EQ(focused, openPrompt) << "the focus is not on the open prompt";
}

// An open over unsaved edits waits for the user's choice, and a file that does not read keeps the shown program.
TEST_F(ScribePanelTests, AnOpenOverUnsavedEditsKeepsTheShownProgram)
{
    ScribeWorkspace workspace(&Undo, &Names);
    workspace.Open(File);
    const std::shared_ptr<ScribeDocument> shown = workspace.GetDocument();
    ASSERT_NE(shown, nullptr);
    shown->RenameState(2, "Hunt");
    ASSERT_TRUE(shown->IsDirty());

    workspace.Open(File);
    EXPECT_EQ(workspace.GetDocument(), shown) << "the open dropped the unsaved edits without asking";
    EXPECT_EQ(workspace.GetPendingOpen(), File);
    workspace.CancelPendingOpen();
    EXPECT_TRUE(workspace.GetPendingOpen().empty());
    EXPECT_EQ(workspace.GetDocument(), shown);

    workspace.Open(File);
    workspace.ConfirmPendingOpen();
    ASSERT_NE(workspace.GetDocument(), shown) << "the confirmed open kept the edited program";
    EXPECT_FALSE(workspace.GetDocument()->IsDirty());

    const std::shared_ptr<ScribeDocument> clean = workspace.GetDocument();
    workspace.Open(Directory / "Missing.scribe");
    EXPECT_EQ(workspace.GetDocument(), clean) << "a file that does not read replaced the shown program";
    EXPECT_FALSE(workspace.GetOpenError().empty());
}

// Each unregistered name holds a badge on its own row, and a repeated state name on the row of each state with it.
TEST_F(ScribePanelTests, EachUnregisteredNameAndEachRepeatedStateNameIsRefused)
{
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    document->RenameState(2, "Patrol");

    ASSERT_EQ(document->GetRefusals().size(), 2u) << "the registry gives the repeated name once";
    std::vector<const Row*> refused;
    const std::vector<Row> rows = document->BuildOutline();
    for (const Row& row : rows)
        if (!row.Refusal.empty())
            refused.push_back(&row);
    ASSERT_EQ(refused.size(), 3u);
    const std::string repeated = "2 states are named Patrol. Give each state its own name.";
    EXPECT_EQ(refused[0]->RowKind, Row::Kind::State) << "the first state named Patrol";
    EXPECT_EQ(refused[0]->State, 1);
    EXPECT_EQ(refused[0]->Refusal, repeated);
    EXPECT_EQ(refused[1]->RowKind, Row::Kind::State) << "the second state named Patrol";
    EXPECT_EQ(refused[1]->State, 2);
    EXPECT_EQ(refused[1]->Refusal, repeated);
    EXPECT_EQ(refused[2]->RowKind, Row::Kind::EnterCondition);
    EXPECT_EQ(refused[2]->Text, "SeesEnemy");
}

// The panel checks the names again when the registry changes, so a name that the game registers later clears.
TEST_F(ScribePanelTests, ANameThatTheGameRegistersLaterClearsTheRefusal)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    ScribePanel panel(workspace);
    panel.Refresh();
    ASSERT_NE(panel.GetDocument(), nullptr);
    ASSERT_EQ(panel.GetDocument()->GetRefusals().size(), 1u);

    Names.RegisterCondition(&TestNothing, "SeesEnemy");
    panel.Refresh();
    EXPECT_TRUE(panel.GetDocument()->GetRefusals().empty()) << panel.GetDocument()->GetRefusals().front().Message;
}

// An undo step whose program is gone changes nothing and does not touch the freed program.
TEST_F(ScribePanelTests, AnUndoAfterTheProgramClosesChangesNothing)
{
    std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    document->RenameState(2, "Hunt");
    ASSERT_EQ(Undo.GetUndoCount(), 1u);
    document.reset();
    Undo.Undo();
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

// Each consideration of an option is a row under the option's state, after its enter condition.
TEST_F(ScribePanelTests, TheOutlineListsEachConsiderationUnderItsOption)
{
    WriteCommander();
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    const std::vector<Row> rows = document->BuildOutline();

    std::vector<std::string> lines;
    for (const Row& row : rows)
        if (row.RowKind == Row::Kind::State || row.RowKind == Row::Kind::Consideration)
            lines.push_back(std::to_string(row.Depth) + " " + row.Text + ": " + row.Detail);
    EXPECT_EQ(lines, (std::vector<std::string>{"0 Commander: picks the child with the best score",
                                               "1 Attack: rank 0, weight 2", "2 ReadySoldiers: 0 to 6, linear",
                                               "2 Morale: 0 to 1, logistic", "1 Wait: rank 0, weight 1",
                                               "2 Threat: 0 to 1, linear"}));
    const std::vector<const Row*> considerations = RowsOfKind(rows, Row::Kind::Consideration);
    ASSERT_EQ(considerations.size(), 3u);
    EXPECT_EQ(considerations[1]->State, 1);
    EXPECT_EQ(considerations[1]->Item, 1);
    EXPECT_EQ(considerations[2]->State, 2);
    EXPECT_EQ(considerations[2]->Item, 0);
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;
}

TEST_F(ScribePanelTests, ASavedRangeEditChangesOnlyThatFieldInTheFile)
{
    WriteCommander();
    const std::string before = ReadText(File);
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->SetConsiderationRange(1, 0, 0.0f, 8.0f, ScribeDocument::Phase::Commit);
    std::string error;
    ASSERT_EQ(document->Save(error), DocumentSave::Saved) << error;

    std::string expected = before;
    const std::string key = "\"max\": ";
    const size_t at = expected.find(key);
    ASSERT_NE(at, std::string::npos) << before;
    ASSERT_EQ(expected[at + key.size()], '6') << before;
    expected[at + key.size()] = '8';
    EXPECT_EQ(ReadText(File), expected);
}

// The previews of a drag take no undo step; the commit at its end takes one, and its undo restores the start.
TEST_F(ScribePanelTests, ADragIsOneUndoStepAndUndoRestoresTheStartValue)
{
    WriteCommander();
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);
    const auto weight = [&document]
    { return document->GetSource().Definition.States[0].Utility.Options[0].Weight; };

    document->SetOptionWeight(1, 2.5f, ScribeDocument::Phase::Preview);
    document->SetOptionWeight(1, 3.0f, ScribeDocument::Phase::Preview);
    EXPECT_EQ(weight(), 3.0f) << "a preview shows the value";
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
    document->SetOptionWeight(1, 3.5f, ScribeDocument::Phase::Commit);
    EXPECT_EQ(weight(), 3.5f);
    ASSERT_EQ(Undo.GetUndoCount(), 1u);

    Undo.Undo();
    EXPECT_EQ(weight(), 2.0f);
    EXPECT_FALSE(document->IsDirty()) << "the program is back to the file's text";
}

TEST_F(ScribePanelTests, AnUnregisteredInputShowsItsRefusalOnItsConsiderationRow)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "ReadySoldiers");
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Threat");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    std::vector<const Row*> refused;
    const std::vector<Row> rows = document->BuildOutline();
    for (const Row& row : rows)
        if (!row.Refusal.empty() && row.RowKind != Row::Kind::Name)
            refused.push_back(&row);
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_EQ(refused[0]->RowKind, Row::Kind::Consideration);
    EXPECT_EQ(refused[0]->Text, "Morale");
    EXPECT_NE(refused[0]->Refusal.find("'Morale'"), std::string::npos) << refused[0]->Refusal;
}

// The name check reads the name of an input, not its caption: only the consideration and the Inputs row of the input
// that no code registers are refused.
TEST_F(ScribePanelTests, TheNameCheckReadsTheNameOfAnInputThatHasACaption)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "ReadySoldiers", "Soldiers ready",
                        "count");
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Threat", "Threat level", "");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    std::vector<std::string> refused;
    for (const Row& row : document->BuildOutline())
        if (!row.Refusal.empty())
            refused.push_back(row.Text + " | " + row.Identifier);
    EXPECT_EQ(refused, (std::vector<std::string>{"Morale | Morale", "Morale | Morale"}));
}

// A drag step shows its preview in the outline and keeps the field that the user drags; the drag end is one undo step.
TEST_F(ScribePanelLayoutTests, ADragStepUpdatesTheOutlineAndKeepsTheDraggedField)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    manager.SetRoot(std::move(owned));
    UILayoutAccess::SetLastLayoutRect(*panel, 0.0f, 0.0f, 600.0f, 400.0f);
    panel->OnPostLayout();

    UIElement* attack = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &attack, panel]
        {
            manager.GetDispatcher()->Drain();
            attack = FindRowWithText(*panel, "Attack");
            return attack != nullptr;
        }));
    SendPointer(*attack, kEventMouseDown, 0.0f);
    FloatField* weight = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &weight, panel]
        {
            manager.GetDispatcher()->Drain();
            weight = FindFirst<FloatField>(*panel);
            return weight != nullptr;
        }))
        << "no Weight field for the selected option";
    const UIElement::WeakRef<FloatField> dragged = UIElement::MakeWeakRef(weight);
    TextInput* editor = FindChildOfType<TextInput>(*weight);
    ASSERT_NE(editor, nullptr);

    SendPointer(*editor, kEventMouseDown, 100.0f);
    SendPointer(*editor, kEventMouseMove, 140.0f);
    for (int drain = 0; drain < 4; ++drain)
        manager.GetDispatcher()->Drain();
    ASSERT_NE(dragged.Get(), nullptr) << "the preview built the dragged field again";
    const float32 previewed = workspace->GetDocument()->GetSource().Definition.States[0].Utility.Options[0].Weight;
    EXPECT_NE(previewed, 2.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
    const UIElement* row = FindRowWithText(*panel, "Attack");
    ASSERT_NE(row, nullptr);
    const Label* detail = dynamic_cast<const Label*>(FindByClass(*row, "scribe-row-detail"));
    ASSERT_NE(detail, nullptr);
    EXPECT_EQ(detail->GetText(), "rank 0, weight " + FormatFloat(previewed));

    SendPointer(*editor, kEventMouseUp, 140.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
}

// An input that its module removed is refused like an input that no module registered, each on its own row.
TEST_F(ScribePanelTests, EachRefusedInputShowsItsRefusalOnTheRowThatNamesIt)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    ECS::SetActiveRegistrationModule("RemovedModule", 1);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "ReadySoldiers");
    ECS::ClearActiveRegistrationModule();
    Names.PurgeModuleRegistrations("RemovedModule", 1);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Threat");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    std::vector<std::string> refused;
    for (const Row& row : document->BuildOutline())
        if (row.RowKind == Row::Kind::Consideration && !row.Refusal.empty())
        {
            refused.push_back(row.Text);
            EXPECT_NE(row.Refusal.find("'" + row.Text + "'"), std::string::npos) << row.Refusal;
        }
    EXPECT_EQ(refused, (std::vector<std::string>{"ReadySoldiers", "Morale"}));
}

// A refused consideration names its option and its input, and gives the fix in the Input field first. The Inputs
// group marks the inputs that no module registers, and the notice names each cause once.
TEST_F(ScribePanelTests, ARefusedConsiderationNamesItsOptionAndTheInputsGroupMarksTheInput)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Threat");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    std::string morale;
    std::vector<std::string> markedInputs;
    bool inInputs = false;
    for (const Row& row : document->BuildOutline())
    {
        if (row.RowKind == Row::Kind::Consideration && row.Text == "Morale")
            morale = row.Refusal;
        if (row.RowKind == Row::Kind::Group)
            inInputs = row.Text == "Inputs";
        if (row.RowKind == Row::Kind::State && row.Text == "Attack")
        {
            EXPECT_STREQ(ScribeDocument::KindWord(row), "Option");
        }
        if (inInputs && row.RowKind == Row::Kind::Name && !row.Refusal.empty())
            markedInputs.push_back(row.Text);
    }
    EXPECT_EQ(morale, "Attack > Consider Morale: the game does not register the input 'Morale'. Choose another input "
                      "in Input, or register it in the game's code with GE_REGISTER_AI_INPUT; the row is accepted when "
                      "the code reloads.");
    EXPECT_EQ(markedInputs, (std::vector<std::string>{"ReadySoldiers", "Morale"}));
}

// A remove and an add keep the considerations of the later option, and two undos restore the file text.
TEST_F(ScribePanelTests, RemoveAndAddConsiderationKeepTheLaterOptionAndUndoRestoresTheText)
{
    WriteCommander();
    const std::string before = ReadText(File);
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->RemoveConsideration(1, 0);
    const AI::OptionSet& removed = document->GetSource().Definition.States[0].Utility;
    ASSERT_EQ(removed.Options[1].FirstConsideration, 1u);
    ASSERT_EQ(removed.Considerations.size(), 2u);
    document->AddConsideration(1, "Threat");
    const AI::OptionSet& added = document->GetSource().Definition.States[0].Utility;
    ASSERT_EQ(added.Options[1].FirstConsideration, 2u);
    std::vector<std::string> lines;
    for (const Row& row : document->BuildOutline())
        if (row.RowKind == Row::Kind::State || row.RowKind == Row::Kind::Consideration)
            lines.push_back(std::to_string(row.Depth) + " " + row.Text);
    EXPECT_EQ(lines, (std::vector<std::string>{"0 Commander", "1 Attack", "2 Morale", "2 Threat", "1 Wait", "2 Threat"}));
    EXPECT_EQ(Undo.GetUndoCount(), 2u);

    Undo.Undo();
    Undo.Undo();
    std::string error;
    ASSERT_EQ(document->Save(error), DocumentSave::Saved) << error;
    EXPECT_EQ(ReadText(File), before);
}

// A drag far to the left stops the weight at 0, where the program takes it.
TEST_F(ScribePanelLayoutTests, ADragOfTheWeightStopsAtZero)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    TextInput* editor = SelectAttackWeight(manager, *panel);
    ASSERT_NE(editor, nullptr);

    SendPointer(*editor, kEventMouseDown, 300.0f);
    SendPointer(*editor, kEventMouseMove, 100.0f);
    SendPointer(*editor, kEventMouseMove, 0.0f);
    EXPECT_EQ(workspace->GetDocument()->GetSource().Definition.States[0].Utility.Options[0].Weight, 0.0f);
    SendPointer(*editor, kEventMouseUp, 0.0f);
    EXPECT_EQ(workspace->GetDocument()->GetSource().Definition.States[0].Utility.Options[0].Weight, 0.0f);
}

// A change of the registered names during a drag keeps the dragged field, and the drag end is one undo step.
TEST_F(ScribePanelLayoutTests, ANameChangeDuringADragKeepsTheDraggedField)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    TextInput* editor = SelectAttackWeight(manager, *panel);
    ASSERT_NE(editor, nullptr);
    const UIElement::WeakRef<TextInput> dragged = UIElement::MakeWeakRef(editor);

    SendPointer(*editor, kEventMouseDown, 100.0f);
    SendPointer(*editor, kEventMouseMove, 140.0f);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Threat");
    panel->Refresh();
    ASSERT_NE(dragged.Get(), nullptr) << "the change of the names built the dragged field again";
    SendPointer(*editor, kEventMouseUp, 140.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_FALSE(workspace->GetDocument()->IsPreviewing());
}

// A press on the Weight field, a move past the drag threshold and a release, sent to the UI manager as a mouse
// sends them (hit test, capture, one frame between events), drag the weight and leave the field out of text edit.
TEST_F(ScribePanelLayoutTests, APressAndAMoveOnTheWeightFieldDragTheWeight)
{
    constexpr float kFrameSeconds = 1.0f / 60.0f;
    constexpr float kMovePx = 40.0f;
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.Assets = &Assets();
    fixture.ExtraSheets = {"Assets/UI/panels/Scribe/ScribePanel.css"};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    if (!fixture.Build(std::move(owned)))
        GTEST_SKIP() << fixture.Diagnostic;
    UIManager& manager = *fixture.Ui;
    TextInput* editor = SelectAttackWeight(manager, *panel);
    ASSERT_NE(editor, nullptr);
    ASSERT_TRUE(WaitUntil(
        [&manager, editor]
        {
            manager.Update(kFrameSeconds, /*interactive=*/true);
            return editor->GetLayoutWidth() > 0.0f;
        }));
    const float x = editor->GetLayoutX() + editor->GetLayoutWidth() * 0.5f;
    const float y = editor->GetLayoutY() + editor->GetLayoutHeight() * 0.5f;

    manager.OnMouseMove(x, y);
    manager.Update(kFrameSeconds, /*interactive=*/true);
    manager.OnMouseButton(0, true);
    manager.Update(kFrameSeconds, /*interactive=*/true);
    ASSERT_TRUE(manager.IsMouseCaptured()) << "the press did not reach the field";
    manager.OnMouseMove(x + kMovePx, y);
    manager.Update(kFrameSeconds, /*interactive=*/true);
    manager.OnMouseButton(0, false);
    manager.Update(kFrameSeconds, /*interactive=*/true);

    const float startWeight = 2.0f;
    const float sensitivity = 0.03f;
    EXPECT_NEAR(workspace->GetDocument()->GetSource().Definition.States[0].Utility.Options[0].Weight,
                startWeight + kMovePx * sensitivity, 1e-4f);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_NE(manager.GetFocusedElementId(), editor->GetId()) << "the release put the field in text edit";
}

// A commit of the value that a field holds, as after a typed text that is not a number or a value that the field
// clamps back, adds no undo step and leaves the program as saved.
TEST_F(ScribePanelTests, ACommitThatChangesNothingAddsNoUndoStep)
{
    WriteCommander();
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->SetOptionWeight(1, 2.0f, ScribeDocument::Phase::Commit);
    document->SetOptionRank(1, 0);
    document->SetCommitmentMargin(0, 0.1f, ScribeDocument::Phase::Commit);
    document->SetMinimumTicks(0, 20);
    document->SetNoiseMargin(0, 0.0f, ScribeDocument::Phase::Commit);
    document->SetConsiderationRange(1, 0, 0.0f, 6.0f, ScribeDocument::Phase::Commit);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
    EXPECT_FALSE(document->IsDirty());

    document->SetOptionWeight(1, 3.0f, ScribeDocument::Phase::Commit);
    document->SetOptionWeight(1, 3.0f, ScribeDocument::Phase::Commit);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_TRUE(document->IsDirty());
}

// A drag that ends at its start value shows the start value again and adds no undo step.
TEST_F(ScribePanelTests, ADragThatEndsAtItsStartAddsNoUndoStep)
{
    WriteCommander();
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->SetOptionWeight(1, 2.5f, ScribeDocument::Phase::Preview);
    document->SetOptionWeight(1, 2.0f, ScribeDocument::Phase::Commit);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
    EXPECT_FALSE(document->IsPreviewing());
    EXPECT_FALSE(document->IsDirty());
}

// A Minimum above the Maximum is a valid range that the runtime maps downward; the row says so.
TEST_F(ScribePanelTests, ARangeWithItsMinimumAboveItsMaximumReadsDownward)
{
    WriteCommander();
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    document->SetConsiderationRange(1, 0, 9.0f, 6.0f, ScribeDocument::Phase::Commit);
    const std::vector<Row> rows = document->BuildOutline();
    std::vector<std::string> details;
    for (const Row* row : RowsOfKind(rows, Row::Kind::Consideration))
        details.push_back(row->Text + " " + row->Detail);
    EXPECT_EQ(details, (std::vector<std::string>{"ReadySoldiers 9 down to 6, linear", "Morale 0 to 1, logistic",
                                                 "Threat 0 to 1, linear"}));
}

// The Events group marks an event that no module registers, as the Inputs group marks an input.
TEST_F(ScribePanelTests, TheEventsGroupMarksAnEventThatNoModuleRegisters)
{
    AIECS::AiRegistry names;
    names.RegisterTask({nullptr, &TickWalk, nullptr, "Walk"});
    names.RegisterEventType("Retreat");
    std::string error;
    const std::shared_ptr<ScribeDocument> document = ScribeDocument::Open(File, &Undo, &names, error);
    ASSERT_NE(document, nullptr) << error;

    std::vector<std::string> marked;
    bool inEvents = false;
    for (const Row& row : document->BuildOutline())
    {
        if (row.RowKind == Row::Kind::Group)
            inEvents = row.Text == "Events";
        if (inEvents && row.RowKind == Row::Kind::Name && !row.Refusal.empty())
            marked.push_back(row.Refusal);
    }
    EXPECT_EQ(marked, (std::vector<std::string>{"The game does not register the event 'Alarm'. Choose another event on "
                                                "each transition that fires on it, or register it in the game's code "
                                                "with GE_REGISTER_AI_EVENT; the row is accepted when the code "
                                                "reloads."}));
}

// A reload that removed the module's only event leaves a transition that holds the name. Its refusal and the mark
// of the Events group name the macro and offer no other event to choose.
TEST_F(ScribePanelTests, ANameThatAReloadRemovedNamesTheMacroThatRegistersIt)
{
    AIECS::AiRegistry names;
    names.RegisterTask({nullptr, &TickWalk, nullptr, "Walk"});
    ECS::SetActiveRegistrationModule("GuardModule", 1);
    names.RegisterEventType("Alarm");
    ECS::ClearActiveRegistrationModule();
    names.RetireSupersededModuleRegistrations("GuardModule", 2);
    std::string error;
    const std::shared_ptr<ScribeDocument> document = ScribeDocument::Open(File, &Undo, &names, error);
    ASSERT_NE(document, nullptr) << error;

    std::vector<std::string> refusals;
    bool inEvents = false;
    for (const Row& row : document->BuildOutline())
    {
        if (row.RowKind == Row::Kind::Group)
            inEvents = row.Text == "Events";
        if ((row.RowKind == Row::Kind::Transition || (inEvents && row.RowKind == Row::Kind::Name)) &&
            !row.Refusal.empty())
            refusals.push_back(row.Refusal);
    }
    EXPECT_EQ(refusals,
              (std::vector<std::string>{
                  "Patrol > To Chase: the game does not register the event 'Alarm'. Register it in the game's code "
                  "with GE_REGISTER_AI_EVENT; the row is accepted when the code reloads.",
                  "The game does not register the event 'Alarm'. Register it in the game's code with "
                  "GE_REGISTER_AI_EVENT; the row is accepted when the code reloads."}));
}

// A task has no field that chooses it, so the refusal of an unregistered task offers to remove it or register it.
TEST_F(ScribePanelTests, ATaskThatNoLoadedCodeRegistersOffersToRemoveOrRegisterIt)
{
    AIECS::AiRegistry names;
    names.RegisterCondition(&TestNothing, "SeesEnemy");
    names.RegisterEventType("Alarm");
    std::string error;
    const std::shared_ptr<ScribeDocument> document = ScribeDocument::Open(File, &Undo, &names, error);
    ASSERT_NE(document, nullptr) << error;

    std::vector<std::string> refusals;
    for (const Row& row : document->BuildOutline())
        if (row.RowKind == Row::Kind::Task && !row.Refusal.empty())
            refusals.push_back(row.Refusal);
    ASSERT_FALSE(refusals.empty());
    EXPECT_EQ(refusals[0], "Patrol > Task Walk: the game does not register the task 'Walk'. Remove the task from the "
                           "program file, or register it in the game's code with GE_REGISTER_AI_TASK; the row is "
                           "accepted when the code reloads.");
}

// A task that a reload removed is refused on each task row that names it, like a task that no code registered.
TEST_F(ScribePanelTests, ATaskThatAReloadRemovedShowsItsRefusalOnEachRowThatNamesIt)
{
    AIECS::AiRegistry names;
    names.RegisterCondition(&TestNothing, "SeesEnemy");
    names.RegisterEventType("Alarm");
    ECS::SetActiveRegistrationModule("GuardModule", 1);
    names.RegisterTask({nullptr, &TickWalk, nullptr, "Walk"});
    ECS::ClearActiveRegistrationModule();
    names.RetireSupersededModuleRegistrations("GuardModule", 2);
    std::string error;
    const std::shared_ptr<ScribeDocument> document = ScribeDocument::Open(File, &Undo, &names, error);
    ASSERT_NE(document, nullptr) << error;

    std::vector<std::string> refusals;
    for (const Row& row : document->BuildOutline())
        if (row.RowKind == Row::Kind::Task && !row.Refusal.empty())
            refusals.push_back(row.Refusal);
    ASSERT_EQ(refusals.size(), 2u);
    EXPECT_EQ(refusals[0], "Patrol > Task Walk: the game does not register the task 'Walk'. Remove the task from the "
                           "program file, or register it in the game's code with GE_REGISTER_AI_TASK; the row is "
                           "accepted when the code reloads.");
    EXPECT_EQ(refusals[1].rfind("Chase > Task Walk: the game does not register the task 'Walk'.", 0), 0u)
        << refusals[1];
}

// A notice with names of several kinds lists the kinds, then the names in the same order. The narrow notice counts
// each row with a badge: the rows of the program and the name in the Events group.
TEST_F(ScribePanelLayoutTests, TheNoticeListsEachKindOfCauseThenItsNames)
{
    AIECS::AiRegistry names;
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    manager.SetRoot(std::move(owned));

    const std::string text = "1 condition, 1 event and 1 task are not registered: SeesEnemy, Alarm, Walk. "
                             "Select a row marked Refused to see its fix.";
    EXPECT_EQ(NoticeTextAtWidth(manager, *panel, 600.0f, text), text);
    const std::string narrowText = "Refused: 5 rows need a fix. Select a row marked Refused to see its fix.";
    EXPECT_EQ(NoticeTextAtWidth(manager, *panel, 360.0f, narrowText), narrowText);
}

// In a 360 px panel, each row is one line with its badge inside it. The range cuts at a word, or hides when the name
// does not fit beside its first word; the tooltip gives the whole row and the refusal, and a row that shows all has
// none. The Input field's chevron stays in its field.
TEST_F(ScribePanelLayoutTests, ALongNameInANarrowPanelKeepsEachRowOnOneLine)
{
    constexpr const char* kLongName = "EnemyReinforcementsWithinRange";
    constexpr float kTolerance = 0.5f;
    std::string program = CanonicalProgram(kCommanderProgram);
    program.replace(program.find("Morale"), std::string_view("Morale").size(), kLongName);
    std::ofstream(File, std::ios::binary | std::ios::trunc) << program;
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ViewportW = 360;
    fixture.ViewportH = 300;
    fixture.Assets = &Assets();
    fixture.ExtraSheets = {"Assets/UI/theme/widgets.css", "Assets/UI/panels/Scribe/ScribePanel.css"};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    if (!fixture.Build(std::move(owned)))
        GTEST_SKIP() << fixture.Diagnostic;
    UIManager& manager = *fixture.Ui;

    UIElement* longRow = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &longRow, panel]
        {
            manager.GetDispatcher()->Drain();
            manager.Update(1.0f / 60.0f, /*interactive=*/true);
            longRow = FindRowWithText(*panel, kLongName);
            return longRow != nullptr && longRow->GetLayoutWidth() > 0.0f;
        }));
    // The layout after the first fits the rows' texts again.
    manager.Update(1.0f / 60.0f, /*interactive=*/true);
    EXPECT_EQ(longRow->GetTooltip().rfind(std::string("Consider ") + kLongName +
                                              " 0 to 1, logistic\nThe game does not register the input '" + kLongName +
                                              "'.",
                                          0),
              0u)
        << longRow->GetTooltip();

    // ReadySoldiers is about 90 px wide; the row has room for it beside the start of the range and the badge.
    const UIElement* readySoldiers = FindRowWithText(*panel, "ReadySoldiers");
    ASSERT_NE(readySoldiers, nullptr);
    const UIElement* name = FindByClass(*readySoldiers, "scribe-row-text");
    ASSERT_NE(name, nullptr);
    EXPECT_GE(name->GetLayoutWidth() + kTolerance, manager.MeasureTextWidth(*name, "ReadySoldiers"))
        << "the name is cut while the range has room to give";
    const UIElement* attack = FindRowWithText(*panel, "Attack");
    ASSERT_NE(attack, nullptr);
    EXPECT_EQ(attack->GetTooltip(), "") << "the row shows all its text and holds no refusal";

    const UIElement* longDetail = FindByClass(*longRow, "scribe-row-detail");
    ASSERT_NE(longDetail, nullptr);
    EXPECT_TRUE(longDetail->HasClass("hidden")) << "the range shows beside a name that is cut";

    std::vector<const UIElement*> rows;
    CollectRows(*panel, rows);
    const std::vector<Row> outline = workspace->GetDocument()->BuildOutline();
    ASSERT_EQ(rows.size(), outline.size());
    ASSERT_GT(rows.size(), 10u);
    for (size_t index = 0; index < rows.size(); ++index)
    {
        // A detail shows whole, or cut at a word with an ellipsis, and only beside a name that shows whole.
        const Label* detail = dynamic_cast<const Label*>(FindByClass(*rows[index], "scribe-row-detail"));
        if (!detail || detail->HasClass("hidden"))
            continue;
        const std::string& whole = outline[index].Detail;
        const std::string& shown = detail->GetText();
        if (shown != whole)
        {
            const std::string ellipsis = "\xE2\x80\xA6";
            ASSERT_GT(shown.size(), ellipsis.size()) << whole;
            ASSERT_EQ(shown.substr(shown.size() - ellipsis.size()), ellipsis) << shown;
            const std::string start = shown.substr(0, shown.size() - ellipsis.size());
            EXPECT_EQ(whole.rfind(start, 0), 0u) << shown << " is not the start of " << whole;
            EXPECT_TRUE(start.size() < whole.size() && (whole[start.size()] == ' ' || whole[start.size()] == ','))
                << shown << " does not end at a word of " << whole;
            EXPECT_NE(start.back(), ',') << shown;
        }
        const Label* rowName = dynamic_cast<const Label*>(FindByClass(*rows[index], "scribe-row-text"));
        ASSERT_NE(rowName, nullptr);
        EXPECT_GE(rowName->GetLayoutWidth() + kTolerance, manager.MeasureTextWidth(*rowName, rowName->GetText()))
            << rowName->GetText() << " is cut beside its range " << shown;
    }
    for (const UIElement* row : rows)
    {
        const float rowRight = row->GetLayoutX() + row->GetLayoutWidth();
        const float rowBottom = row->GetLayoutY() + row->GetLayoutHeight();
        float previousRight = row->GetLayoutX();
        for (const std::unique_ptr<UIElement>& child : row->GetChildren())
        {
            if (child->HasClass("hidden"))
                continue;
            const std::string where =
                row->GetTooltip() + ", " + (child->GetClasses().empty() ? "" : child->GetClasses().front());
            EXPECT_GE(child->GetLayoutX() + kTolerance, previousRight) << where << " overlaps the text before it";
            EXPECT_LE(child->GetLayoutX() + child->GetLayoutWidth(), rowRight + kTolerance) << where;
            EXPECT_GE(child->GetLayoutY() + kTolerance, row->GetLayoutY()) << where << " is not on one line";
            EXPECT_LE(child->GetLayoutY() + child->GetLayoutHeight(), rowBottom + kTolerance)
                << where << " is not on one line";
            previousRight = child->GetLayoutX() + child->GetLayoutWidth();
        }
    }

    SendPointer(*longRow, kEventMouseDown, 0.0f);
    UIElement* chevron = nullptr;
    UIElement* dropdown = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &chevron, &dropdown, panel]
        {
            manager.GetDispatcher()->Drain();
            manager.Update(1.0f / 60.0f, /*interactive=*/true);
            dropdown = FindFirst<Dropdown>(*panel);
            chevron = dropdown ? InspectorLayoutTesting::FindByClass(dropdown, "dropdown-chevron") : nullptr;
            return chevron != nullptr && chevron->GetLayoutWidth() > 0.0f;
        }))
        << "no Input field with a chevron";
    const UIElement* field = dropdown->GetParent();
    EXPECT_LE(chevron->GetLayoutX() + chevron->GetLayoutWidth(),
              field->GetLayoutX() + field->GetLayoutWidth() + kTolerance)
        << "the Input field's chevron is cut";
    const UIElement* label = InspectorLayoutTesting::FindByClass(dropdown, "dropdown-header-label");
    ASSERT_NE(label, nullptr);
    EXPECT_EQ(label->GetResolvedStyle().Layout.Overflow, Overflow::Hidden) << "the name draws past its box";
    EXPECT_EQ(label->GetResolvedStyle().Visual.TextOverflow, TextOverflowMode::Ellipsis)
        << "the name is cut with no ellipsis";
}

// A consideration and the Inputs group show the caption and the unit that the game registers for an input. The row
// keeps the name of the file for the name check, so a registered input with a caption is not refused.
TEST_F(ScribePanelTests, AnInputShowsTheCaptionAndTheUnitThatTheGameRegisters)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "ReadySoldiers", "Soldiers ready",
                        "count");
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Morale", "", "");
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Threat", "Threat level", "");
    const std::shared_ptr<ScribeDocument> document = Open();
    ASSERT_NE(document, nullptr);

    const std::vector<Row> rows = document->BuildOutline();
    std::vector<std::string> lines;
    for (const Row& row : rows)
        if (row.RowKind == Row::Kind::Consideration || row.RowKind == Row::Kind::Name)
            lines.push_back(row.Text + " | " + row.Detail + " | " + row.Identifier);
    EXPECT_EQ(lines, (std::vector<std::string>{"Soldiers ready | 0 to 6 count, linear | ReadySoldiers",
                                               "Morale | 0 to 1, logistic | Morale",
                                               "Threat level | 0 to 1, linear | Threat",
                                               "Soldiers ready | count | ReadySoldiers", "Morale |  | Morale",
                                               "Threat level |  | Threat"}));
    EXPECT_TRUE(document->GetRefusals().empty()) << document->GetRefusals().front().Message;
    const std::vector<const Row*> considerations = RowsOfKind(rows, Row::Kind::Consideration);
    ASSERT_FALSE(considerations.empty());
    EXPECT_EQ(document->GetRowPath(*considerations[0]), "Attack > Consider Soldiers ready");
}

namespace
{
// Selects the row whose text label reads `text` and waits for the fields of the row; false when the row or its
// fields do not show.
bool SelectRow(UIManager& manager, ScribePanel& panel, const std::string& text)
{
    UIElement* row = nullptr;
    if (!WaitUntil(
            [&manager, &row, &panel, &text]
            {
                manager.GetDispatcher()->Drain();
                row = FindRowWithText(panel, text);
                return row != nullptr;
            }))
        return false;
    SendPointer(*row, kEventMouseDown, 0.0f);
    return WaitUntil(
        [&manager, &panel, &text]
        {
            manager.GetDispatcher()->Drain();
            return HeadingText(panel).find(text) != std::string::npos;
        });
}

// Waits until the heading over the fields reads `text`; false when it does not.
bool WaitForHeading(UIManager& manager, ScribePanel& panel, const std::string& text)
{
    return WaitUntil(
        [&manager, &panel, &text]
        {
            manager.GetDispatcher()->Drain();
            return HeadingText(panel) == text;
        });
}

// Clicks the action of the fields whose text is `text`; false when the fields have no such action or it is off.
bool ClickAction(UIManager& manager, ScribePanel& panel, const std::string& text)
{
    manager.GetDispatcher()->Drain();
    EditorUI::InspectorActionButton* action = FindAction(panel, text);
    if (!action || !action->IsEnabled())
        return false;
    SendPointer(*action, kEventButtonClick, 0.0f);
    return true;
}

// The text of `notice` while it shows; empty while it is hidden.
std::string ShownNoticeText(const UIElement& notice)
{
    const Label* text = dynamic_cast<const Label*>(FindByClass(notice, "inspector-notice-text"));
    return notice.HasClass("hidden") || !text ? std::string() : text->GetText();
}
} // namespace

// The Input field lists each input under its caption and unit and keeps the input's name as its value; the row's
// tooltip gives the name in the code.
TEST_F(ScribePanelLayoutTests, TheInputFieldListsTheCaptionsAndTheRowGivesTheNameInTheCode)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "ReadySoldiers", "Soldiers ready",
                        "count");
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Morale");
    Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, "Threat");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Soldiers ready"));
    // The rows get their tooltips after a layout.
    panel->OnPostLayout();

    const UIElement* row = FindRowWithText(*panel, "Soldiers ready");
    ASSERT_NE(row, nullptr);
    EXPECT_NE(row->GetTooltip().find("Name in the game's code: ReadySoldiers"), std::string::npos)
        << row->GetTooltip();
    const Dropdown* input = FindFirst<Dropdown>(*panel);
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->GetSelectedLabel(), "Soldiers ready (count)");
    EXPECT_EQ(input->GetSelectedValue(), "ReadySoldiers");
}

// A consideration's range is one row of two values with "to" between them. An edit of the second value changes the
// maximum of the range and is one undo step; the first value can be above the second.
TEST_F(ScribePanelLayoutTests, TheRangeRowEditsBothEndsOfTheRange)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "ReadySoldiers"));

    EditorUI::FloatRangeField* range = FindFirst<EditorUI::FloatRangeField>(*panel);
    ASSERT_NE(range, nullptr) << "no Range row for the selected consideration";
    ASSERT_NE(range->GetFirstField(), nullptr);
    ASSERT_NE(range->GetSecondField(), nullptr);
    EXPECT_EQ(range->GetFirstField()->GetValue(), 0.0f);
    EXPECT_EQ(range->GetSecondField()->GetValue(), 6.0f);
    const auto consideration = [&workspace]
    { return workspace->GetDocument()->GetSource().Definition.States[0].Utility.Considerations[0]; };

    range->GetSecondField()->SetValue(8.0f);
    range->GetSecondField()->NotifyValueChanged();
    EXPECT_EQ(consideration().Min, 0.0f);
    EXPECT_EQ(consideration().Max, 8.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);

    range->GetFirstField()->SetValue(9.0f);
    range->GetFirstField()->NotifyValueChanged();
    EXPECT_EQ(consideration().Min, 9.0f);
    EXPECT_EQ(consideration().Max, 8.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 2u);
}

// A drag of a Range value previews each step and keeps the Range row; the drag end is one undo step.
TEST_F(ScribePanelLayoutTests, ADragOfARangeValueIsOneUndoStep)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "ReadySoldiers"));
    EditorUI::FloatRangeField* range = FindFirst<EditorUI::FloatRangeField>(*panel);
    ASSERT_NE(range, nullptr);
    ASSERT_NE(range->GetSecondField(), nullptr);
    const UIElement::WeakRef<EditorUI::FloatRangeField> dragged = UIElement::MakeWeakRef(range);
    TextInput* editor = FindChildOfType<TextInput>(*range->GetSecondField());
    ASSERT_NE(editor, nullptr);

    SendPointer(*editor, kEventMouseDown, 100.0f);
    SendPointer(*editor, kEventMouseMove, 140.0f);
    for (int drain = 0; drain < 4; ++drain)
        manager.GetDispatcher()->Drain();
    ASSERT_NE(dragged.Get(), nullptr) << "the preview built the Range row again";
    EXPECT_NE(workspace->GetDocument()->GetSource().Definition.States[0].Utility.Considerations[0].Max, 6.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);

    SendPointer(*editor, kEventMouseUp, 140.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
}

// A commit that builds the fields again, as Enter on a changed value or Tab to the next field, leaves the focus in
// the field that had it, as Enter on an unchanged value does.
TEST_F(ScribePanelLayoutTests, AFieldKeepsTheFocusWhenItsCommitBuildsTheFieldsAgain)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "ReadySoldiers"));
    EditorUI::FloatRangeField* range = FindFirst<EditorUI::FloatRangeField>(*panel);
    ASSERT_NE(range, nullptr);
    FloatField* second = range->GetSecondField();
    ASSERT_NE(second, nullptr);
    manager.FocusElement(second);
    const std::string focused = manager.GetFocusedElementId();
    ASSERT_FALSE(focused.empty());

    second->SetValue(8.0f);
    second->NotifyValueChanged();
    ASSERT_EQ(Undo.GetUndoCount(), 1u) << "the commit did not reach the program";
    panel->Refresh();
    EditorUI::FloatRangeField* rebuilt = FindFirst<EditorUI::FloatRangeField>(*panel);
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_EQ(manager.GetFocusedElementId(), focused);
    EXPECT_EQ(panel->FindById(HashStringId(focused)), rebuilt->GetSecondField())
        << "the focus names no field of the new build";

    // Tab from the second value goes to Remove Consideration, because the Curve takes no focus. The commit as the
    // focus leaves builds the fields again, and the focus goes to the button of the new build.
    EditorUI::InspectorActionButton* remove = FindAction(*panel, "Remove Consideration");
    ASSERT_NE(remove, nullptr);
    manager.FocusElement(remove);
    rebuilt->GetSecondField()->SetValue(7.0f);
    rebuilt->GetSecondField()->NotifyValueChanged();
    ASSERT_EQ(Undo.GetUndoCount(), 2u) << "the commit did not reach the program";
    panel->Refresh();
    UIElement* focusedRemove = panel->FindById(HashStringId(manager.GetFocusedElementId()));
    ASSERT_NE(focusedRemove, nullptr) << "the focus names no element of the new build";
    EXPECT_EQ(focusedRemove, FindAction(*panel, "Remove Consideration"));

    // Tab from Rank goes to Add Consideration on the option.
    ASSERT_TRUE(SelectRow(manager, *panel, "Attack"));
    IntField* rank = dynamic_cast<IntField*>(panel->FindById(HashStringId("ScribeFieldRank")));
    ASSERT_NE(rank, nullptr);
    EditorUI::InspectorActionButton* add = FindAction(*panel, "Add Consideration");
    ASSERT_NE(add, nullptr);
    manager.FocusElement(add);
    rank->SetValue(1);
    rank->NotifyValueChanged();
    ASSERT_EQ(Undo.GetUndoCount(), 3u) << "the commit did not reach the program";
    panel->Refresh();
    UIElement* focusedAdd = panel->FindById(HashStringId(manager.GetFocusedElementId()));
    ASSERT_NE(focusedAdd, nullptr) << "the focus names no element of the new build";
    EXPECT_EQ(focusedAdd, FindAction(*panel, "Add Consideration"));
}

// After a changed name and Enter, the Name field of the new build has the focus and its whole text is selected, as
// after Enter on an unchanged name, so the next key press replaces the name.
TEST_F(ScribePanelLayoutTests, AChangedNameAndEnterSelectTheWholeName)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Attack"));
    TextField* name = dynamic_cast<TextField*>(panel->FindById(HashStringId("ScribeFieldName")));
    ASSERT_NE(name, nullptr);
    manager.FocusElement(name);
    SendPointer(*name, kEventFocusIn, 0.0f);

    ASSERT_TRUE(name->OnChar('s'));
    ASSERT_TRUE(name->OnKey(Input::kKeyCode_Enter, 0, nullptr));
    ASSERT_EQ(Undo.GetUndoCount(), 1u) << "Enter did not commit the name";
    panel->Refresh();
    // The UI manager sends FocusIn to the field of the new build at its next update.
    TextField* rebuilt = dynamic_cast<TextField*>(panel->FindById(HashStringId(manager.GetFocusedElementId())));
    ASSERT_NE(rebuilt, nullptr) << "the focus did not come back to the Name field";
    SendPointer(*rebuilt, kEventFocusIn, 0.0f);
    const TextInput* text = FindChildOfType<TextInput>(*rebuilt);
    ASSERT_NE(text, nullptr);
    const int length = static_cast<int>(text->GetValue().size());
    EXPECT_EQ(std::min(text->GetSelectionStart(), text->GetSelectionEnd()), 0);
    EXPECT_EQ(std::max(text->GetSelectionStart(), text->GetSelectionEnd()), length)
        << "the name '" << text->GetValue() << "' is not selected whole";
}

// Add Consideration selects the new row, so its fields show at once. With no input registered, the action is off
// and its tooltip says why.
TEST_F(ScribePanelLayoutTests, AddConsiderationSelectsTheNewRow)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Attack"));
    EditorUI::InspectorActionButton* add = FindAction(*panel, "Add Consideration");
    ASSERT_NE(add, nullptr);
    ASSERT_TRUE(add->IsEnabled());

    SendPointer(*add, kEventButtonClick, 0.0f);
    ASSERT_TRUE(WaitUntil(
        [&manager, panel]
        {
            manager.GetDispatcher()->Drain();
            return HeadingText(*panel) == "Attack > Consider ReadySoldiers";
        }))
        << "the new consideration is not selected";
    std::vector<const UIElement*> rows;
    CollectRows(*panel, rows);
    const auto selected = std::find_if(rows.begin(), rows.end(), [](const UIElement* row)
                                       { return row->HasClass("scribe-row-selected"); });
    ASSERT_NE(selected, rows.end());
    // Commander, Attack, ReadySoldiers, Morale, then the new row.
    EXPECT_EQ(selected - rows.begin(), 4);
    EXPECT_EQ(FindByClass(*panel, "inspector-field-caption"), nullptr) << "a hint shows under an action that is on";
}

// After Add Consideration, the action in the place of the clicked button is Add Consideration of the new row, and
// Remove Consideration is elsewhere: a second click, as in a double click, adds again and does not remove the new row.
TEST_F(ScribePanelLayoutTests, AfterAddConsiderationTheActionUnderThePointerIsAddAgain)
{
    WriteCommander();
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ViewportW = 600;
    fixture.ViewportH = 400;
    fixture.Assets = &Assets();
    fixture.ExtraSheets = {"Assets/UI/theme/widgets.css", "Assets/UI/panels/Scribe/ScribePanel.css"};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    if (!fixture.Build(std::move(owned)))
        GTEST_SKIP() << fixture.Diagnostic;
    UIManager& manager = *fixture.Ui;

    UIElement* attack = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &attack, panel]
        {
            LayOut(manager);
            attack = FindRowWithText(*panel, "Attack");
            return attack != nullptr;
        }));
    SendPointer(*attack, kEventMouseDown, 0.0f);
    EditorUI::InspectorActionButton* add = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &add, panel]
        {
            LayOut(manager);
            add = FindAction(*panel, "Add Consideration");
            return add != nullptr && add->GetLayoutWidth() > 0.0f;
        }));
    const float pointerX = add->GetLayoutX() + add->GetLayoutWidth() * 0.5f;
    const float pointerY = add->GetLayoutY() + add->GetLayoutHeight() * 0.5f;

    SendPointer(*add, kEventButtonClick, 0.0f);
    const UIElement* remove = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &remove, panel]
        {
            LayOut(manager);
            remove = FindAction(*panel, "Remove Consideration");
            return remove != nullptr && remove->GetLayoutWidth() > 0.0f;
        }))
        << "the new consideration is not selected";
    const EditorUI::InspectorActionButton* again = FindAction(*panel, "Add Consideration");
    ASSERT_NE(again, nullptr) << "the fields of a consideration have no Add Consideration";
    EXPECT_TRUE(ContainsPoint(*again, pointerX, pointerY)) << "Add Consideration of the new row is not under the pointer";
    EXPECT_FALSE(ContainsPoint(*remove, pointerX, pointerY)) << "Remove Consideration is under the pointer";
}

// With no input registered, Add Consideration is off, and a hint line under it and its tooltip say why.
TEST_F(ScribePanelLayoutTests, AddConsiderationIsOffWhenTheGameRegistersNoInput)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Attack"));
    const EditorUI::InspectorActionButton* add = FindAction(*panel, "Add Consideration");
    ASSERT_NE(add, nullptr);
    EXPECT_FALSE(add->IsEnabled());
    EXPECT_NE(add->GetTooltip().find("GE_REGISTER_AI_INPUT"), std::string::npos) << add->GetTooltip();
    const Label* hint = dynamic_cast<const Label*>(FindByClass(*panel, "inspector-field-caption"));
    ASSERT_NE(hint, nullptr) << "no line under Add Consideration says why it is off";
    EXPECT_NE(hint->GetText().find("GE_REGISTER_AI_INPUT"), std::string::npos) << hint->GetText();
}

// A program that has only its root state shows the shared information notice over the outline, with Add Child State
// and the action that opens the documentation, and no details with a hint that promises an edit. A program with one
// child state shows the details with the hint, and no notice.
TEST_F(ScribePanelLayoutTests, AProgramWithOnlyItsRootShowsTheStartNoticeInPlaceOfTheHint)
{
    struct Case
    {
        const char* Program;
        bool ShowsStart;
    };
    for (const Case& test : {Case{R"({ "root": { "id": 1, "name": "Root" } })", true},
                             Case{R"({ "root": { "id": 1, "name": "Root", "children": [
                                  { "id": 2, "name": "Idle" } ] } })",
                                  false}})
    {
        SCOPED_TRACE(test.Program);
        std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(test.Program);
        const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
        workspace->Open(File);
        UIManager manager{nullptr, &Assets()};
        ScribePanel* panel = ShowPanel(manager, workspace);
        ASSERT_TRUE(WaitUntil(
            [&manager, panel]
            {
                manager.GetDispatcher()->Drain();
                return FindRowWithText(*panel, "Root") != nullptr;
            }));

        const EditorUI::InspectorNotice* start =
            dynamic_cast<const EditorUI::InspectorNotice*>(panel->FindById(HashStringId("ScribeStartNotice")));
        ASSERT_NE(start, nullptr) << "the layout has no InspectorNotice ScribeStartNotice";
        EXPECT_EQ(!start->HasClass("hidden"), test.ShowsStart);
        EXPECT_TRUE(start->HasClass("inspector-notice-information"));
        const UIElement* details = panel->FindById(HashStringId("ScribeDetails"));
        ASSERT_NE(details, nullptr);
        EXPECT_EQ(details->HasClass("hidden"), test.ShowsStart) << "the details show beside the start notice";
        const Label* hint = dynamic_cast<const Label*>(FindByClass(*panel, "scribe-details-hint"));
        EXPECT_EQ(hint == nullptr, test.ShowsStart) << "the hint promises an edit beside the start notice";
        const Label* title = dynamic_cast<const Label*>(FindByClass(*start, "inspector-notice-title"));
        ASSERT_NE(title, nullptr);
        EXPECT_EQ(title->GetText(), "This program has only its root state");
        const Label* text = dynamic_cast<const Label*>(FindByClass(*start, "inspector-notice-text"));
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->GetText().find("in a text editor"), std::string::npos)
            << "the notice sends the user to a text editor to add a state: " << text->GetText();
        EXPECT_NE(text->GetText().find("Add Child State adds a state under the root"), std::string::npos)
            << text->GetText();
        const Button* add = dynamic_cast<const Button*>(FindByClass(*start, "inspector-notice-action"));
        ASSERT_NE(add, nullptr);
        EXPECT_EQ(add->GetText(), "Add Child State");
        const Button* guide = dynamic_cast<const Button*>(FindByClass(*start, "inspector-notice-second-action"));
        ASSERT_NE(guide, nullptr);
        EXPECT_FALSE(guide->HasClass("hidden"));
        EXPECT_EQ(guide->GetText(), "Open Docs in Browser");
        EXPECT_NE(guide->GetTooltip().find("web browser"), std::string::npos) << guide->GetTooltip();
    }
}

// Add Child State of the start notice adds a state under the root as one undo step, selects it and gives its Name
// field the focus with the whole name selected; the notice hides. An undo of the add shows the notice again with no
// selection.
TEST_F(ScribePanelLayoutTests, TheStartNoticeAddsAChildStateAndOpensItsName)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc)
        << CanonicalProgram(R"({ "root": { "id": 1, "name": "Root" } })");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(WaitUntil(
        [&manager, panel]
        {
            manager.GetDispatcher()->Drain();
            return FindRowWithText(*panel, "Root") != nullptr;
        }));
    UIElement* notice = panel->FindById(HashStringId("ScribeStartNotice"));
    ASSERT_NE(notice, nullptr) << "the layout has no ScribeStartNotice";
    UIElement* add = InspectorLayoutTesting::FindByClass(notice, "inspector-notice-action");
    ASSERT_NE(add, nullptr) << "the start notice has no action";

    SendPointer(*add, kEventButtonClick, 0.0f);
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State New State")) << "the new state is not selected";
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    ASSERT_EQ(panel->GetDocument()->GetSource().Definition.States.size(), 2u);
    EXPECT_TRUE(notice->HasClass("hidden")) << "the start notice shows beside a child state";
    EXPECT_EQ(manager.GetFocusedElementId(), "ScribeFieldName") << "the new state's name is not open for editing";
    const TextField* name = dynamic_cast<const TextField*>(panel->FindById(HashStringId("ScribeFieldName")));
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->GetValue(), "New State");

    Undo.Undo();
    panel->Refresh();
    EXPECT_FALSE(notice->HasClass("hidden")) << "an undo of the add does not show the start notice again";
    EXPECT_EQ(FindByClass(*panel, "scribe-row-selected"), nullptr) << "a row is selected after the undo";
}

// Add Child State on a state adds the state as its last child, after the states under it, selects it and gives its
// Name field the focus. The action stays in its place, so a second click adds a child of the new state.
TEST_F(ScribePanelLayoutTests, AddChildStateSelectsTheNewStateAndOpensItsName)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    EditorUI::InspectorActionButton* add = FindAction(*panel, "Add Child State");
    ASSERT_NE(add, nullptr) << "a state has no Add Child State";
    ASSERT_TRUE(add->IsEnabled());

    SendPointer(*add, kEventButtonClick, 0.0f);
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State New State")) << "the new state is not selected";
    EXPECT_EQ(manager.GetFocusedElementId(), "ScribeFieldName");
    const AIECS::AiStateTreeSource& source = panel->GetDocument()->GetSource();
    ASSERT_EQ(source.Definition.States.size(), 4u);
    EXPECT_EQ(source.States[2].Name, "New State") << "the new state is not the last child of Patrol";
    EXPECT_EQ(source.Definition.States[2].ParentId, 2u);
    std::vector<const UIElement*> rows;
    CollectRows(*panel, rows);
    const auto selected = std::find_if(rows.begin(), rows.end(), [](const UIElement* row)
                                       { return row->HasClass("scribe-row-selected"); });
    ASSERT_NE(selected, rows.end());
    EXPECT_TRUE((*selected)->HasClass("scribe-depth-2")) << "the new state is not indented under Patrol";
}

// Escape in the Name field of a new state cancels the edit: the name stays and no step is added. A typed name and
// Enter then rename the state as one more step.
TEST_F(ScribePanelLayoutTests, EscapeInTheNameOfANewStateKeepsTheName)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    ASSERT_TRUE(ClickAction(manager, *panel, "Add Child State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State New State"));
    ASSERT_EQ(Undo.GetUndoCount(), 1u);
    TextField* name = dynamic_cast<TextField*>(panel->FindById(HashStringId("ScribeFieldName")));
    ASSERT_NE(name, nullptr);
    SendPointer(*name, kEventFocusIn, 0.0f);
    const auto newStateName = [panel] { return panel->GetDocument()->GetSource().States[2].Name; };

    ASSERT_TRUE(name->OnKey(Input::kKeyCode_Delete, 0, nullptr));
    const TextInput* text = FindChildOfType<TextInput>(*name);
    ASSERT_NE(text, nullptr);
    ASSERT_EQ(text->GetValue(), "") << "Delete did not clear the selected name";
    ASSERT_TRUE(name->OnKey(Input::kKeyCode_Escape, 0, nullptr));
    EXPECT_EQ(newStateName(), "New State") << "Escape renamed the state";
    EXPECT_EQ(Undo.GetUndoCount(), 1u) << "Escape added a step";

    name->SelectAll();
    for (const char letter : std::string("Wait"))
        ASSERT_TRUE(name->OnChar(letter));
    ASSERT_TRUE(name->OnKey(Input::kKeyCode_Enter, 0, nullptr));
    EXPECT_EQ(newStateName(), "Wait");
    EXPECT_EQ(Undo.GetUndoCount(), 2u);
}

// Remove State selects the next sibling, else the sibling before, else the parent. The selection follows its state's
// stable id: an undo that puts a removed state back before it keeps the same state selected.
TEST_F(ScribePanelLayoutTests, RemoveStateSelectsTheNeighborThenTheParentAndTheSelectionFollowsItsState)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);

    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Chase")) << "the next sibling is not selected";
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_EQ(manager.GetFocusedElementId(), "ScribeOutline") << "the outline does not keep the focus for Delete";

    Undo.Undo();
    panel->Refresh();
    ASSERT_EQ(panel->GetDocument()->GetSource().Definition.States.size(), 3u);
    EXPECT_TRUE(WaitForHeading(manager, *panel, "State Chase")) << "the undo moved the selection off Chase";

    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Patrol")) << "the sibling before is not selected";
    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Guard")) << "the parent is not selected";
    EXPECT_EQ(panel->GetDocument()->GetSource().Definition.States.size(), 1u);
}

// The root has Remove State off, and the line under it gives the reason.
TEST_F(ScribePanelLayoutTests, RemoveStateIsOffOnTheRoot)
{
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Guard"));
    const EditorUI::InspectorActionButton* remove = FindAction(*panel, "Remove State");
    ASSERT_NE(remove, nullptr);
    EXPECT_FALSE(remove->IsEnabled());
    const Label* reason = dynamic_cast<const Label*>(FindByClass(*panel, "inspector-field-caption"));
    ASSERT_NE(reason, nullptr) << "no line under Remove State says why it is off";
    EXPECT_NE(reason->GetText().find("keeps its root state"), std::string::npos) << reason->GetText();
    EXPECT_TRUE(FindAction(*panel, "Add Child State")->IsEnabled());
}

// A state that runs another program file has that file's states as its children: Add Child State is off, with that
// reason and its fix, and the state can still be removed.
TEST_F(ScribePanelLayoutTests, AddChildStateIsOffOnAStateThatRunsAProgram)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard",
  "children": [ { "id": 2, "name": "Patrol", "program": { "asset": "5b1c2d3e-4f50-4a61-9b72-c3d4e5f60718" } },
  { "id": 3, "name": "Chase", "tasks": ["Walk"] } ] } })");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    const EditorUI::InspectorActionButton* add = FindAction(*panel, "Add Child State");
    ASSERT_NE(add, nullptr);
    EXPECT_FALSE(add->IsEnabled());
    const Label* reason = dynamic_cast<const Label*>(FindByClass(*panel, "inspector-field-caption"));
    ASSERT_NE(reason, nullptr) << "no line under Add Child State says why it is off";
    EXPECT_NE(reason->GetText().find("runs another program file"), std::string::npos) << reason->GetText();
    EXPECT_TRUE(FindAction(*panel, "Remove State")->IsEnabled());
}

// The Remove State shortcut belongs to the field that has the focus: in the Name field and in the Enter if field the
// state stays. On the outline it removes the selected state, selects the next state, and the outline keeps the focus.
TEST_F(ScribePanelLayoutTests, TheRemoveStateShortcutRemovesTheStateOnlyFromTheOutline)
{
    const TestStubs::ScopedCatalogShortcut removeKey("Scribe", "Remove State", Input::kKeyCode_Delete, 0, "Delete");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    // The key can change the name in the field, so the test keeps the row that it presses later.
    const UIElement::WeakRef<UIElement> patrolRow = UIElement::MakeWeakRef(FindRowWithText(*panel, "Patrol"));
    UIElement* name = panel->FindById(HashStringId("ScribeFieldName"));
    ASSERT_NE(name, nullptr);
    manager.FocusElement(name);
    ASSERT_EQ(manager.GetFocusedElementId(), "ScribeFieldName");

    manager.OnKey(Input::kKeyCode_Delete, Input::kKeyActionPress, 0);
    LayOut(manager);
    EXPECT_EQ(panel->GetDocument()->GetSource().Definition.States.size(), 3u)
        << "Delete in the Name field removed a state";
    EXPECT_NE(panel->GetDocument()->FindState(2), Row::kNoState) << "Delete in the Name field removed Patrol";

    // The Enter if field takes no Delete, so the key reaches the panel, which leaves it to the field.
    UIElement* enterIf = panel->FindById(HashStringId("ScribeFieldEnterIf"));
    ASSERT_NE(enterIf, nullptr);
    manager.FocusElement(enterIf);
    ASSERT_EQ(manager.GetFocusedElementId(), "ScribeFieldEnterIf");
    manager.OnKey(Input::kKeyCode_Delete, Input::kKeyActionPress, 0);
    LayOut(manager);
    EXPECT_NE(panel->GetDocument()->FindState(2), Row::kNoState) << "Delete in the Enter if field removed Patrol";

    // A press on the row of Patrol gives the outline the focus.
    ASSERT_NE(patrolRow.Get(), nullptr) << "the outline was built again";
    SendPointer(*patrolRow.Get(), kEventMouseDown, 0.0f);
    LayOut(manager);
    ASSERT_EQ(manager.GetFocusedElementId(), "ScribeOutline");

    manager.OnKey(Input::kKeyCode_Delete, Input::kKeyActionPress, 0);
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Chase")) << "the next state is not selected";
    EXPECT_EQ(panel->GetDocument()->FindState(2), Row::kNoState) << "Delete on the outline did not remove Patrol";
    EXPECT_EQ(panel->GetDocument()->GetSource().Definition.States.size(), 2u);
    EXPECT_EQ(manager.GetFocusedElementId(), "ScribeOutline") << "the outline does not keep the focus";
}

// With no row selected in a program that has states, the hint names what a selected state offers, with the key of
// Remove State when it has one.
TEST_F(ScribePanelLayoutTests, TheHintWithNoSelectionNamesTheStateActionsAndTheKey)
{
    struct Case
    {
        bool Bound;
        const char* Hint;
    };
    for (const Case& test :
         {Case{false, "Select a state to rename it, add a child state or remove it."},
          Case{true, "Select a state to rename it, add a child state or remove it (Delete)."}})
    {
        SCOPED_TRACE(test.Hint);
        std::optional<TestStubs::ScopedCatalogShortcut> removeKey;
        if (test.Bound)
            removeKey.emplace("Scribe", "Remove State", Input::kKeyCode_Delete, 0, "Delete");
        const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
        workspace->Open(File);
        UIManager manager{nullptr, &Assets()};
        ScribePanel* panel = ShowPanel(manager, workspace);
        const Label* hint = nullptr;
        ASSERT_TRUE(WaitUntil(
            [&manager, &hint, panel]
            {
                manager.GetDispatcher()->Drain();
                hint = dynamic_cast<const Label*>(FindByClass(*panel, "scribe-details-hint"));
                return hint != nullptr;
            }));
        EXPECT_EQ(hint->GetText(), test.Hint);
    }
}

// After Remove State, the line over the heading of the fields names the state and counts the states under it, until
// the next selection or edit. An undo of the removal clears it.
TEST_F(ScribePanelLayoutTests, AfterRemoveStateALineSaysWhatWentUntilTheNextSelectionOrEdit)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard",
  "children": [ { "id": 2, "name": "Patrol", "children": [ { "id": 5, "name": "Look" }, { "id": 6, "name": "Wait" } ] },
  { "id": 3, "name": "Chase" }, { "id": 4, "name": "Rest" } ] } })");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    const UIElement* line = panel->FindById(HashStringId("ScribeRemovedNotice"));
    ASSERT_NE(line, nullptr) << "the layout has no InspectorNotice ScribeRemovedNotice";
    EXPECT_TRUE(line->HasClass("inspector-notice-information"));
    EXPECT_EQ(ShownNoticeText(*line), "");
    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Chase"));
    EXPECT_EQ(ShownNoticeText(*line), "Removed Patrol and 2 states under it. Undo restores them.");

    ASSERT_TRUE(SelectRow(manager, *panel, "Rest"));
    EXPECT_EQ(ShownNoticeText(*line), "") << "a selection keeps the line";

    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Chase"));
    EXPECT_EQ(ShownNoticeText(*line), "Removed Rest. Undo restores it.");

    Undo.Undo();
    panel->Refresh();
    EXPECT_EQ(ShownNoticeText(*line), "") << "the undo of the removal keeps the line";
}

// A transition to a state that is not in the program reads "To a missing state" in the warning tone, in its row and
// in the heading, where the kind word has the rows' muted tone. Its refused row shows the fix, with the key of Undo,
// and no hint about the triggers.
TEST_F(ScribePanelLayoutTests, ATransitionToAMissingStateNamesNoStateAndShowsOnlyItsFix)
{
    const TestStubs::ScopedCatalogShortcut undoKey("Global", "Undo", Input::kKeyCode_Z, Input::kModControl, "Ctrl+Z");
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard",
  "children": [ { "id": 2, "name": "Patrol" },
  { "id": 3, "name": "Chase", "transitions": [ { "to": 2, "on": "timeout", "ticks": 100 } ] } ] } })");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Chase"));

    ASSERT_TRUE(SelectRow(manager, *panel, "a missing state"));
    EXPECT_EQ(HeadingText(*panel), "Chase > To a missing state");
    EXPECT_EQ(FindByClass(*panel, "scribe-details-hint"), nullptr) << "a hint about the triggers is under the fix";
    const UIElement* row = FindRowWithText(*panel, "a missing state");
    ASSERT_NE(row, nullptr);
    EXPECT_NE(FindByClass(*row, "scribe-row-missing"), nullptr) << "the row's name has no warning tone";
    const UIElement* heading = FindByClass(*panel, "scribe-details-heading");
    ASSERT_NE(heading, nullptr);
    EXPECT_NE(FindByClass(*heading, "scribe-row-missing"), nullptr) << "the heading's name has no warning tone";
    const Label* kind = dynamic_cast<const Label*>(FindByClass(*heading, "scribe-row-kind"));
    EXPECT_TRUE(kind && !kind->HasClass("hidden") && kind->GetText() == "To")
        << "the heading's kind word To has no muted tone";
    UIElement* details = panel->FindById(HashStringId("ScribeDetailsFields"));
    ASSERT_NE(details, nullptr);
    const EditorUI::InspectorNotice* fix = FindFirst<EditorUI::InspectorNotice>(*details);
    ASSERT_NE(fix, nullptr) << "the refused row shows no fix";
    const Label* text = dynamic_cast<const Label*>(FindByClass(*fix, "inspector-notice-text"));
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetText(), "This transition goes to a state that is not in the program. If you removed the state, "
                               "undo the removal (Ctrl+Z). If not, set the transition's target to a state of this "
                               "program in the program file (.scribe).");
}

// A refused input of the Inputs group shows its refusal over the fields when the user selects it, as the notice
// asks of each row marked Refused.
TEST_F(ScribePanelLayoutTests, ARefusedInputOfTheInputsGroupShowsItsFixWhenSelected)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kCommanderProgram);
    for (const char* input : {"ReadySoldiers", "Threat"})
        Names.RegisterInput(&ReadNothing, AIECS::AiCallThreading::CallingThread, input);
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);

    // The consideration row of Morale comes first; the row of the Inputs group comes last.
    UIElement* inputRow = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &inputRow, panel]
        {
            manager.GetDispatcher()->Drain();
            inputRow = FindLastRowWithText(*panel, "Morale");
            return inputRow != nullptr;
        }));
    ASSERT_TRUE(inputRow->HasClass("scribe-depth-1")) << "the row is not in the Inputs group";
    SendPointer(*inputRow, kEventMouseDown, 0.0f);

    const EditorUI::InspectorNotice* notice = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &notice, panel]
        {
            manager.GetDispatcher()->Drain();
            UIElement* details = panel->FindById(HashStringId("ScribeDetailsFields"));
            notice = details ? FindFirst<EditorUI::InspectorNotice>(*details) : nullptr;
            return notice != nullptr;
        }))
        << "the selected row of the Inputs group shows no fix";
    const Label* text = dynamic_cast<const Label*>(FindByClass(*notice, "inspector-notice-text"));
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetText().rfind("The game does not register the input 'Morale'.", 0), 0u) << text->GetText();
    EXPECT_EQ(HeadingText(*panel), "Morale");
}

// Each row of no state has a key of its own: the first refused name of the Inputs group and the first of the Events
// group are two rows, and a click on the input selects the input alone.
TEST_F(ScribePanelLayoutTests, AClickOnARefusedInputSelectsItAndNotTheEventInTheSamePlace)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "name": "Commander",
  "policy": "utility", "children": [
  { "id": 2, "name": "Attack", "tasks": ["Walk"], "transitions": [ { "to": 3, "on": "event", "event": "Siren" } ],
    "option": { "considerations": [ { "input": "Morale", "curve": { "preset": "linear" } } ] } },
  { "id": 3, "name": "Wait", "tasks": ["Walk"], "option": { "considerations": [
    { "input": "Morale", "curve": { "preset": "linear" } } ] } } ] } })");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    UIElement* morale = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &morale, panel]
        {
            manager.GetDispatcher()->Drain();
            morale = FindLastRowWithText(*panel, "Morale");
            return morale != nullptr;
        }));
    ASSERT_NE(FindRowWithText(*panel, "Siren"), nullptr) << "the Events group has no row of the refused event";
    SendPointer(*morale, kEventMouseDown, 0.0f);

    ASSERT_TRUE(WaitUntil(
        [&manager, panel]
        {
            manager.GetDispatcher()->Drain();
            return !HeadingText(*panel).empty();
        }));
    EXPECT_EQ(HeadingText(*panel), "Morale");
    std::vector<const UIElement*> rows;
    CollectRows(*panel, rows);
    EXPECT_EQ(std::count_if(rows.begin(), rows.end(),
                            [](const UIElement* row) { return row->HasClass("scribe-row-selected"); }),
              1);
}

namespace
{
// Chase has two transitions to Patrol; a removal of Patrol gives two refused rows "To a missing state".
constexpr const char* kTwoTransitionsToPatrol = R"({ "root": { "id": 1, "name": "Guard", "children": [
  { "id": 2, "name": "Patrol" },
  { "id": 3, "name": "Chase", "transitions": [ { "to": 2, "on": "timeout", "ticks": 50 },
    { "to": 2, "on": "timeout", "ticks": 80 } ] } ] } })";

// Builds `fixture` around a Scribe panel of `workspace`, `width` pixels wide, with the sheets of the panel, its notices
// and its actions; null when the fixture does not build.
ScribePanel* BuildPanelInFixture(InspectorLayoutTesting::InspectorLayoutFixture& fixture, AssetManager& assets,
                                 const std::shared_ptr<ScribeWorkspace>& workspace, uint32_t width)
{
    fixture.ViewportW = width;
    fixture.ViewportH = 600;
    fixture.Assets = &assets;
    fixture.ExtraSheets = {"Assets/UI/theme/widgets.css", "Assets/UI/controls/InspectorNotice/InspectorNotice.css",
                           "Assets/UI/controls/InspectorActionButton/InspectorActionButton.css",
                           "Assets/UI/panels/Scribe/ScribePanel.css"};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    return fixture.Build(std::move(owned)) ? panel : nullptr;
}

// Presses the row `row`, then lays the panel out until the heading over the fields reads `heading`.
bool PressRowAndWaitForHeading(UIManager& manager, ScribePanel& panel, UIElement& row, const std::string& heading)
{
    SendPointer(row, kEventMouseDown, 0.0f);
    return WaitUntil(
        [&manager, &panel, &heading]
        {
            LayOut(manager);
            return HeadingText(panel) == heading;
        });
}

// Removes Patrol of kTwoTransitionsToPatrol through Remove State and lays the panel out until both refused rows show.
bool RemovePatrolInFixture(UIManager& manager, ScribePanel& panel)
{
    UIElement* patrol = nullptr;
    if (!WaitUntil(
            [&manager, &patrol, &panel]
            {
                LayOut(manager);
                patrol = FindRowWithText(panel, "Patrol");
                return patrol != nullptr;
            }) ||
        !PressRowAndWaitForHeading(manager, panel, *patrol, "State Patrol") ||
        !ClickAction(manager, panel, "Remove State"))
        return false;
    return WaitUntil(
        [&manager, &panel]
        {
            LayOut(manager);
            const UIElement* first = FindRowWithText(panel, "a missing state");
            return first && first != FindLastRowWithText(panel, "a missing state");
        });
}
} // namespace

// The line after a removal shows over the heading of the fields, so it moves no row of the outline: not when it shows
// and not when the next selection clears it.
TEST_F(ScribePanelLayoutTests, TheRemovalLineMovesNoRowOfTheOutline)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(R"({ "root": { "id": 1, "name": "Guard",
  "children": [ { "id": 2, "name": "Patrol", "children": [ { "id": 4, "name": "Look" } ] },
  { "id": 3, "name": "Chase" } ] } })");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    ScribePanel* panel = BuildPanelInFixture(fixture, Assets(), workspace, 400);
    if (!panel)
        GTEST_SKIP() << fixture.Diagnostic;
    UIManager& manager = *fixture.Ui;
    UIElement* look = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &look, panel]
        {
            LayOut(manager);
            look = FindRowWithText(*panel, "Look");
            return look != nullptr;
        }));
    ASSERT_TRUE(PressRowAndWaitForHeading(manager, *panel, *look, "State Look"));
    const auto patrolY = [panel] { return FindRowWithText(*panel, "Patrol")->GetLayoutY(); };
    const float before = patrolY();
    const UIElement* line = panel->FindById(HashStringId("ScribeRemovedNotice"));
    ASSERT_NE(line, nullptr);

    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Patrol"));
    LayOut(manager);
    ASSERT_EQ(ShownNoticeText(*line), "Removed Look. Undo restores it.");
    EXPECT_EQ(patrolY(), before) << "the removal line moved the rows";

    ASSERT_TRUE(PressRowAndWaitForHeading(manager, *panel, *FindRowWithText(*panel, "Chase"), "State Chase"));
    ASSERT_EQ(ShownNoticeText(*line), "");
    EXPECT_EQ(patrolY(), before) << "the selection that cleared the line moved the rows";
}

// A selected row to a missing state keeps the warning tone of its name, as the row that is not selected does. A
// selected state row reads bright.
TEST_F(ScribePanelLayoutTests, ASelectedRowToAMissingStateKeepsTheWarningTone)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kTwoTransitionsToPatrol);
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    ScribePanel* panel = BuildPanelInFixture(fixture, Assets(), workspace, 400);
    if (!panel)
        GTEST_SKIP() << fixture.Diagnostic;
    UIManager& manager = *fixture.Ui;
    ASSERT_TRUE(RemovePatrolInFixture(manager, *panel));

    ASSERT_TRUE(PressRowAndWaitForHeading(manager, *panel, *FindRowWithText(*panel, "a missing state"),
                                          "Chase > To a missing state"));
    const UIElement* selected = FindRowWithText(*panel, "a missing state");
    const UIElement* other = FindLastRowWithText(*panel, "a missing state");
    ASSERT_TRUE(selected->HasClass("scribe-row-selected"));
    const UIElement* selectedName = FindByClass(*selected, "scribe-row-text");
    const UIElement* otherName = FindByClass(*other, "scribe-row-text");
    ASSERT_TRUE(selectedName && otherName);
    EXPECT_EQ(selectedName->GetResolvedStyle().Visual.Color, otherName->GetResolvedStyle().Visual.Color)
        << "the selected row's name lost the warning tone";

    // The name of a selected state row reads bright, as the file name in the toolbar.
    ASSERT_TRUE(PressRowAndWaitForHeading(manager, *panel, *FindRowWithText(*panel, "Chase"), "State Chase"));
    const UIElement* chaseName = FindByClass(*FindRowWithText(*panel, "Chase"), "scribe-row-text");
    const UIElement* fileName = FindByClass(*panel, "scribe-file-name");
    ASSERT_TRUE(chaseName && fileName);
    EXPECT_EQ(chaseName->GetResolvedStyle().Visual.Color, fileName->GetResolvedStyle().Visual.Color);
}

// In a panel 239 pixels wide, each row to a missing state keeps the start of its trigger and the name takes the
// cut, so two such rows still read apart.
TEST_F(ScribePanelLayoutTests, ANarrowPanelKeepsTheTriggerOfEachRowToAMissingState)
{
    std::ofstream(File, std::ios::binary | std::ios::trunc) << CanonicalProgram(kTwoTransitionsToPatrol);
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    ScribePanel* panel = BuildPanelInFixture(fixture, Assets(), workspace, 239);
    if (!panel)
        GTEST_SKIP() << fixture.Diagnostic;
    UIManager& manager = *fixture.Ui;
    ASSERT_TRUE(RemovePatrolInFixture(manager, *panel));
    // The layout after the first fits the rows' texts again.
    LayOut(manager);

    constexpr float kTolerance = 0.5f;
    std::vector<std::string> shown;
    const UIElement* first = FindRowWithText(*panel, "a missing state");
    const UIElement* second = FindLastRowWithText(*panel, "a missing state");
    for (const UIElement* row : {first, second})
    {
        const Label* detail = dynamic_cast<const Label*>(FindByClass(*row, "scribe-row-detail"));
        ASSERT_NE(detail, nullptr);
        EXPECT_FALSE(detail->HasClass("hidden")) << "a row to a missing state hides its trigger";
        EXPECT_EQ(detail->GetText().rfind("after ", 0), 0u) << detail->GetText();
        EXPECT_GE(detail->GetLayoutWidth() + kTolerance, manager.MeasureTextWidth(*detail, detail->GetText()))
            << "the layout cuts the trigger " << detail->GetText();
        shown.push_back(detail->GetText());
    }
    EXPECT_NE(shown[0], shown[1]) << "the two rows read the same: " << shown[0];
}

// The removal line names the key of Undo the way the hint names the key of Remove State.
TEST_F(ScribePanelLayoutTests, TheRemovalLineNamesTheUndoKey)
{
    const TestStubs::ScopedCatalogShortcut undoKey("Global", "Undo", Input::kKeyCode_Z, Input::kModControl, "Ctrl+Z");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    ASSERT_TRUE(SelectRow(manager, *panel, "Patrol"));
    ASSERT_TRUE(ClickAction(manager, *panel, "Remove State"));
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Chase"));
    const UIElement* line = panel->FindById(HashStringId("ScribeRemovedNotice"));
    ASSERT_NE(line, nullptr);
    EXPECT_EQ(ShownNoticeText(*line), "Removed Patrol. Undo (Ctrl+Z) restores it.");
}

// Delete on the outline removes the state that the selection names by its stable id, also after an edit moved the
// state before the next build of the outline.
TEST_F(ScribePanelLayoutTests, TheRemoveStateShortcutFindsTheSelectedStateByItsId)
{
    const TestStubs::ScopedCatalogShortcut removeKey("Scribe", "Remove State", Input::kKeyCode_Delete, 0, "Delete");
    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    UIManager manager{nullptr, &Assets()};
    ScribePanel* panel = ShowPanel(manager, workspace);
    UIElement* chase = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &chase, panel]
        {
            manager.GetDispatcher()->Drain();
            chase = FindLastRowWithText(*panel, "Chase");
            return chase != nullptr;
        }));
    SendPointer(*chase, kEventMouseDown, 0.0f);
    ASSERT_TRUE(WaitForHeading(manager, *panel, "State Chase"));
    ASSERT_EQ(manager.GetFocusedElementId(), "ScribeOutline");

    // Patrol goes before Chase, so Chase moves up one place; the key comes before the panel builds the outline again.
    ASSERT_EQ(panel->GetDocument()->RemoveState(1), 1u);
    manager.OnKey(Input::kKeyCode_Delete, Input::kKeyActionPress, 0);
    EXPECT_EQ(panel->GetDocument()->FindState(3), Row::kNoState) << "Delete did not remove Chase";
    EXPECT_EQ(panel->GetDocument()->GetSource().Definition.States.size(), 1u) << "Delete removed another state";
}

namespace
{
struct InspectorRowCells
{
    const UIElement* LabelCell = nullptr;
    const UIElement* FieldCell = nullptr;
};

InspectorRowCells ReadInspectorRowCells(const UIElement& row)
{
    InspectorRowCells cells;
    for (const std::unique_ptr<UIElement>& cell : row.GetChildren())
    {
        if (cell->HasClass("inspector-label-cell"))
            cells.LabelCell = cell.get();
        else if (cell->HasClass("inspector-field"))
            cells.FieldCell = cell.get();
    }
    return cells;
}
} // namespace

// In a narrow Scribe panel, every field row and action row in #ScribeDetailsFields stays on one horizontal line and
// shares the label column and the remaining-width field column. Squeezing past the row's gap still keeps each row on one
// line instead of wrapping the field underneath its label.
TEST_F(ScribePanelLayoutTests, DetailsRowsStayOnOneLineAndShareColumnsAtNarrowWidth)
{
    constexpr uint32_t kNarrowWidthPx = 250;
    // After .scribe-panel-root's 8 px horizontal padding, inner width is 12 px: 45 % label + 8 px gap exceeds 12 px,
    // so flex-wrap: wrap drops every field onto a second line while flex-wrap: nowrap keeps one line.
    constexpr uint32_t kSqueezedWidthPx = 28;
    constexpr uint32_t kPanelHeightPx = 600;
    constexpr int kResizeSettleFrames = 3;
    constexpr float kExpectedLabelFraction = InspectorUI::kDefaultInspectorLabelWidthPercent * 0.01f;
    constexpr float kTolerancePx = 0.5f;

    const std::shared_ptr<ScribeWorkspace> workspace = std::make_shared<ScribeWorkspace>(&Undo, &Names);
    workspace->Open(File);
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ViewportW = kNarrowWidthPx;
    fixture.ViewportH = kPanelHeightPx;
    fixture.Assets = &Assets();
    fixture.ExtraSheets = {"Assets/UI/theme/widgets.css", "Assets/UI/controls/InspectorNotice/InspectorNotice.css",
                           "Assets/UI/controls/InspectorActionButton/InspectorActionButton.css",
                           "Assets/UI/panels/Scribe/ScribePanel.css",
                           GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css"};
    std::unique_ptr<ScribePanel> owned = std::make_unique<ScribePanel>(workspace);
    ScribePanel* panel = owned.get();
    if (!fixture.Build(std::move(owned)))
        GTEST_SKIP() << fixture.Diagnostic;
    UIManager& manager = *fixture.Ui;

    UIElement* guardRow = nullptr;
    ASSERT_TRUE(WaitUntil(
        [&manager, &guardRow, panel]
        {
            LayOut(manager);
            guardRow = FindRowWithText(*panel, "Guard");
            return guardRow != nullptr;
        }));
    ASSERT_TRUE(PressRowAndWaitForHeading(manager, *panel, *guardRow, "State Guard"));
    LayOut(manager);

    const UIElement* detailsFields = panel->FindById(HashStringId("ScribeDetailsFields"));
    ASSERT_NE(detailsFields, nullptr);
    ASSERT_GE(detailsFields->GetChildren().size(), 4u) << "expected Name, Enter if, Add Child State, and Remove State";

    const UIElement* firstLabelCell = nullptr;
    const UIElement* firstFieldCell = nullptr;
    std::vector<float> singleLineHeights;
    size_t checkedRows = 0;
    for (const std::unique_ptr<UIElement>& child : detailsFields->GetChildren())
    {
        if (!child->HasClass("inspector-row"))
            continue;
        ++checkedRows;
        const InspectorRowCells cells = ReadInspectorRowCells(*child);
        const UIElement* labelCell = cells.LabelCell;
        const UIElement* fieldCell = cells.FieldCell;
        ASSERT_NE(labelCell, nullptr);
        ASSERT_NE(fieldCell, nullptr);
        ASSERT_GT(child->GetLayoutWidth(), 0.0f);
        ASSERT_GT(fieldCell->GetLayoutHeight(), 0.0f);

        EXPECT_FALSE(child->GetResolvedStyle().Layout.FlexWrap) << "details row kept flex-wrap: wrap";
        EXPECT_GE(fieldCell->GetLayoutX(), labelCell->GetLayoutX() + labelCell->GetLayoutWidth() - kTolerancePx)
            << "details field wrapped under label cell";
        EXPECT_NEAR(labelCell->GetLayoutWidth(), child->GetLayoutWidth() * kExpectedLabelFraction, kTolerancePx)
            << "details label cell does not take the label share of the row";
        const float labelCenter = labelCell->GetLayoutY() + labelCell->GetLayoutHeight() * 0.5f;
        const float fieldCenter = fieldCell->GetLayoutY() + fieldCell->GetLayoutHeight() * 0.5f;
        EXPECT_NEAR(fieldCenter, labelCenter, kTolerancePx) << "details label and field are not vertically centered";
        singleLineHeights.push_back(child->GetLayoutHeight());

        if (!firstLabelCell)
        {
            firstLabelCell = labelCell;
            firstFieldCell = fieldCell;
        }
        else
        {
            EXPECT_NEAR(labelCell->GetLayoutX(), firstLabelCell->GetLayoutX(), kTolerancePx);
            EXPECT_NEAR(labelCell->GetLayoutWidth(), firstLabelCell->GetLayoutWidth(), kTolerancePx);
            EXPECT_NEAR(fieldCell->GetLayoutX(), firstFieldCell->GetLayoutX(), kTolerancePx);
            EXPECT_NEAR(fieldCell->GetLayoutWidth(), firstFieldCell->GetLayoutWidth(), kTolerancePx);
        }
    }
    EXPECT_EQ(checkedRows, 4u);

    manager.SetLayoutSizeOverride(kSqueezedWidthPx, kPanelHeightPx);
    for (int frame = 0; frame < kResizeSettleFrames; ++frame)
        LayOut(manager);

    size_t squeezedRowIndex = 0;
    for (const std::unique_ptr<UIElement>& child : detailsFields->GetChildren())
    {
        if (!child->HasClass("inspector-row"))
            continue;
        const InspectorRowCells cells = ReadInspectorRowCells(*child);
        const UIElement* labelCell = cells.LabelCell;
        const UIElement* fieldCell = cells.FieldCell;
        ASSERT_NE(labelCell, nullptr);
        ASSERT_NE(fieldCell, nullptr);
        ASSERT_GT(child->GetLayoutWidth(), 0.0f);
        ASSERT_GT(labelCell->GetLayoutWidth(), 0.0f);
        ASSERT_GT(fieldCell->GetLayoutHeight(), 0.0f);

        EXPECT_FALSE(child->GetResolvedStyle().Layout.FlexWrap) << "squeezed details row kept flex-wrap: wrap";
        EXPECT_GE(fieldCell->GetLayoutX(), labelCell->GetLayoutX() + labelCell->GetLayoutWidth() - kTolerancePx)
            << "squeezed details field wrapped under label cell";
        const float labelCenter = labelCell->GetLayoutY() + labelCell->GetLayoutHeight() * 0.5f;
        const float fieldCenter = fieldCell->GetLayoutY() + fieldCell->GetLayoutHeight() * 0.5f;
        EXPECT_NEAR(fieldCenter, labelCenter, kTolerancePx)
            << "squeezed details label and field moved onto separate lines";
        if (squeezedRowIndex < 2u)
        {
            EXPECT_NEAR(child->GetLayoutHeight(), singleLineHeights[squeezedRowIndex], kTolerancePx)
                << "squeezed single-line field row grew taller than one line";
        }
        ++squeezedRowIndex;
    }
    EXPECT_EQ(squeezedRowIndex, 4u);
}

} // namespace GameEngine::Editor
