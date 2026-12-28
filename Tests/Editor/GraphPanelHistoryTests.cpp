#include "Panels/GraphPanel.h"

#include "Assets/AssetFileLook.h"
#include "Assets/AssetManager.h"
#include "Assets/FollowedAssetPath.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "EditorContext.h"
#include "Graph/GraphCanvas.h"
#include "Graph/GraphModel.h"
#include "Graph/GraphAsset.h"
#include "Graph/GraphSubgraphStore.h"
#include "FileSystem/SharedFileRead.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Platform/Shell.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedAccessDenied.h"
#include "ScopedReadOnlyFile.h"
#include "SharedHeadlessDevice.h"
#include "TestTempDir.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
std::filesystem::path s_SavePath;
std::uint32_t s_SaveDialogCalls = 0;
std::filesystem::path s_OpenPath;

Graph::Model MakeModel(const std::string& nodeId, const std::string& value)
{
    Graph::Model model;
    model.KindId = Graph::kKindIdGameLogic;
    Graph::Node node;
    node.Id = nodeId;
    node.TypeId = "HistoryTestNode";
    node.Parameters["value"] = value;
    model.Nodes.push_back(std::move(node));
    Graph::Variable variable;
    variable.Name = "Parameter";
    variable.Type = "float";
    variable.Value = "0";
    model.Variables.push_back(std::move(variable));
    return model;
}

bool BuildHistorySample(Graph::Model& model)
{
    model = MakeModel("sample", "0");
    return true;
}

using EditorTesting::FindLabel;

class HistoryGraphPanel final : public GraphPanel
{
public:
    using GraphPanel::Canvas;
    using GraphPanel::RootModel;
    using GraphPanel::CommitLiveGraphMutation;
    using GraphPanel::CurrentNestKind;

    HistoryGraphPanel() : GraphPanel(Graph::kKindIdGameLogic)
    {
        GraphKindHooks hooks;
        hooks.Sample.Label = "History Sample";
        hooks.Sample.Build = BuildHistorySample;
        SetKindHooks(std::move(hooks));
        SetupUI();
        RootModel() = MakeModel("node", "0");
        Canvas()->SetModel(&RootModel());
    }

    std::string Value(const std::string& nodeId = "node") const
    {
        const Graph::Node* node = ActiveGraphModel()->FindNode(nodeId);
        return node ? node->Parameters.GetString("value", "") : "missing";
    }

    void LoadSample()
    {
        Label* label = FindLabel(*this, "History Sample");
        ASSERT_NE(label, nullptr);
        UIElement* parent = label;
        while (parent && !dynamic_cast<Button*>(parent))
            parent = parent->GetParent();
        ASSERT_NE(parent, nullptr);
        UIEvent click{};
        click.Id = kEventButtonClick;
        parent->DispatchEvent(click);
        GetOwnerManager()->DrainDeferredActionsOnce();
    }
};

class GraphPanelHistoryTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        s_SavePath = Directory.Path() / "first.graph";
        s_SaveDialogCalls = 0;
        Manager.SetRoot(std::make_unique<UIElement>());
        auto panel = std::make_unique<HistoryGraphPanel>();
        Panel = panel.get();
        Panel->SetUndoRedoService(&History);
        Manager.GetRootElement()->AddChild(std::move(panel));
    }

    void TearDown() override
    {
        Manager.DrainDeferredActionsOnce();
    }

    // Saves each unsaved document as after a lost graphics device, when nobody can see a dialog.
    static std::vector<std::string> SaveWithoutAScreen()
    {
        std::vector<std::string> texts;
        Editor::SaveAllUnsavedDocuments(nullptr,
                                        [&texts](std::vector<std::string> given) { texts = std::move(given); });
        EXPECT_EQ(s_SaveDialogCalls, 0u);
        return texts;
    }

    // Saves the graph, changes it, and deletes its file as the Assets panel does. Gives the path of the file.
    std::filesystem::path EditAndDeleteTheFile(Editor::FollowedAssetPath::DeletedPaths& outDeleted)
    {
        Context.Assets = &Assets;
        Panel->SetContext(&Context);
        EXPECT_TRUE(Panel->SaveGraph());
        EXPECT_TRUE(Panel->SetNodeParameter("node", "value", "7"));
        const std::filesystem::path file = Panel->GetCurrentGraphPath();
        std::filesystem::remove(file);
        outDeleted.Hold(&Assets, file);
        return file;
    }

    // Opens the nested graph of a node of the graph in view, as a double-click does.
    void OpenNest(const std::string& nodeId)
    {
        Panel->Canvas()->SetPanZoom(0.0f, 0.0f, 1.0f);
        const Graph::Node* node = Panel->ActiveGraphModel()->FindNode(nodeId);
        ASSERT_NE(node, nullptr) << nodeId;
        const float x = node->PositionX + 60.0f;
        const float y = node->PositionY + 10.0f;
        for (const auto id : {kEventMouseDown, kEventMouseUp, kEventMouseDown, kEventMouseUp})
        {
            UIEvent event{};
            event.Id = id;
            event.X = x;
            event.Y = y;
            Panel->Canvas()->DispatchEvent(event);
        }
    }

    TestUtils::ScopedTempDir Directory{TestUtils::MakeUniqueTempDirectory("GraphPanelHistoryTests")};
    AssetManager Assets;
    EditorContext Context;
    Editor::UndoRedoService History;
    UIManager Manager{nullptr};
    HistoryGraphPanel* Panel = nullptr;
};

TEST_F(GraphPanelHistoryTests, DiscreteCommandSurvivesTheFirstSave)
{
    ASSERT_TRUE(Panel->GetCurrentGraphPath().empty());
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    ASSERT_TRUE(Panel->SaveGraph());
    ASSERT_FALSE(Panel->GetCurrentGraphPath().empty());
    ASSERT_TRUE(std::filesystem::exists(Panel->GetCurrentGraphPath()));
    EXPECT_EQ(s_SaveDialogCalls, 1u);
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
    EXPECT_TRUE(Panel->HasUnsavedChanges());
    History.Redo();
    EXPECT_EQ(Panel->Value(), "1");
    EXPECT_TRUE(Panel->SaveGraph());
    EXPECT_EQ(s_SaveDialogCalls, 1u);
}

TEST_F(GraphPanelHistoryTests, InteractiveParameterSnapshotSurvivesTheFirstSave)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1", false));
    ASSERT_TRUE(Panel->SaveGraph());
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
    History.Redo();
    EXPECT_EQ(Panel->Value(), "1");
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "2", false));
    ASSERT_TRUE(Panel->SaveGraph());
    History.Undo();
    EXPECT_EQ(Panel->Value(), "1");
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
}

TEST_F(GraphPanelHistoryTests, InteractiveVariableSnapshotSurvivesTheFirstSave)
{
    ASSERT_TRUE(Panel->EditGraphVariableFromInspector("Parameter", "2", false));
    ASSERT_TRUE(Panel->SaveGraph());
    History.Undo();
    EXPECT_EQ(Panel->ActiveGraphModel()->Variables.front().Value, "0");
    History.Redo();
    EXPECT_EQ(Panel->ActiveGraphModel()->Variables.front().Value, "2");
}

TEST_F(GraphPanelHistoryTests, UnsavedSampleCommandsSurviveTheFirstSave)
{
    Panel->LoadSample();
    ASSERT_TRUE(Panel->GetCurrentGraphPath().empty());
    ASSERT_EQ(Panel->Value("sample"), "0");
    ASSERT_TRUE(Panel->SetNodeParameter("sample", "value", "3"));
    ASSERT_TRUE(Panel->SaveGraph());
    History.Undo();
    EXPECT_EQ(Panel->Value("sample"), "0");
    History.Redo();
    EXPECT_EQ(Panel->Value("sample"), "3");
}

TEST_F(GraphPanelHistoryTests, ReplacingAnUnsavedDocumentPassesOverItsOldCommands)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    Panel->LoadSample();
    ASSERT_EQ(Panel->Value("sample"), "0");
    History.Undo();
    EXPECT_EQ(Panel->Value("sample"), "0");
    EXPECT_EQ(Panel->Value(), "missing");
    EXPECT_FALSE(History.CanUndo()) << "the step of the replaced graph writes nothing and moves";
    EXPECT_TRUE(History.GetLastError().empty());
}

TEST_F(GraphPanelHistoryTests, ReloadingTheSamePathPassesOverThePreviousDocumentHistory)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    ASSERT_TRUE(Panel->SaveGraph());
    const auto path = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "2"));
    ASSERT_TRUE(SaveGraphToPath(MakeModel("node", "9"), path));
    ASSERT_TRUE(Panel->OpenGraph(path));
    History.Undo();
    EXPECT_EQ(Panel->Value(), "9");
    EXPECT_TRUE(History.GetLastError().empty());
}

TEST_F(GraphPanelHistoryTests, FailedOpenKeepsTheCurrentHistoryValid)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    EXPECT_FALSE(Panel->OpenGraph(Directory.Path() / "missing.graph"));
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
    EXPECT_TRUE(History.GetLastError().empty());
}

TEST_F(GraphPanelHistoryTests, ReplacingAnUnsavedDocumentSettlesAndPassesOverItsInteractiveEdit)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1", false));
    Panel->LoadSample();
    ASSERT_EQ(Panel->Value("sample"), "0");
    EXPECT_FALSE(History.HasPendingEdit());
    History.Undo();
    EXPECT_EQ(Panel->Value("sample"), "0");
    EXPECT_TRUE(History.GetLastError().empty());
    ASSERT_TRUE(Panel->SetNodeParameter("sample", "value", "2", false));
    ASSERT_TRUE(Panel->SaveGraph());
    History.Undo();
    EXPECT_EQ(Panel->Value("sample"), "0");
    EXPECT_TRUE(History.GetLastError().empty());
}

TEST_F(GraphPanelHistoryTests, CancelingTheFirstSaveKeepsTheCurrentHistoryValid)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1", false));
    s_SavePath.clear();
    EXPECT_FALSE(Panel->SaveGraph());
    EXPECT_TRUE(Panel->GetCurrentGraphPath().empty());
    EXPECT_EQ(s_SaveDialogCalls, 1u);
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
    EXPECT_TRUE(History.GetLastError().empty());
}
TEST_F(GraphPanelHistoryTests, CommittingAnotherParameterSettlesThePreviewBeforeWriting)
{
    Panel->RootModel().FindNode("node")->Parameters["other"] = "0";
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1", false));
    ASSERT_TRUE(Panel->SetNodeParameter("node", "other", "2", true));
    History.Undo();
    EXPECT_EQ(Panel->Value(), "1");
    EXPECT_EQ(Panel->RootModel().FindNode("node")->Parameters.GetString("other", ""), "0");
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
    History.Redo();
    EXPECT_EQ(Panel->Value(), "1");
    EXPECT_EQ(Panel->RootModel().FindNode("node")->Parameters.GetString("other", ""), "0");
    History.Redo();
    EXPECT_EQ(Panel->RootModel().FindNode("node")->Parameters.GetString("other", ""), "2");
}

TEST_F(GraphPanelHistoryTests, LiveMutationSettlesThePreviewBeforeCapturingItsBeforeState)
{
    Panel->RootModel().FindNode("node")->Parameters["other"] = "0";
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1", false));
    Panel->CommitLiveGraphMutation("Set Other", [panel = Panel]() {
        panel->RootModel().FindNode("node")->Parameters["other"] = "2";
    });
    History.Undo();
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
    History.Redo();
    EXPECT_EQ(Panel->Value(), "1");
    EXPECT_EQ(Panel->RootModel().FindNode("node")->Parameters.GetString("other", ""), "0");
    History.Redo();
    EXPECT_EQ(Panel->RootModel().FindNode("node")->Parameters.GetString("other", ""), "2");
}

TEST_F(GraphPanelHistoryTests, AVariableCommitDoesNotEnterThePendingParameterRevision)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1", false));
    ASSERT_TRUE(Panel->EditGraphVariableFromInspector("Parameter", "2", true));
    History.Undo();
    History.Undo();
    History.Redo();
    EXPECT_EQ(Panel->Value(), "1");
    EXPECT_EQ(Panel->ActiveGraphModel()->Variables.front().Value, "0");
    History.Redo();
    EXPECT_EQ(Panel->ActiveGraphModel()->Variables.front().Value, "2");
}

TEST_F(GraphPanelHistoryTests, CommittingTheSameParameterFinishesOneGesture)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1", false));
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "2", true));
    History.CommitPendingEdit();
    EXPECT_EQ(History.GetUndoCount(), 1u);
    History.Undo();
    EXPECT_EQ(Panel->Value(), "0");
    History.Redo();
    EXPECT_EQ(Panel->Value(), "2");
}

// A blend space hides the canvas, and the canvas keeps the graph of the state around it. An undo reads that graph, so it
// must stay in its place when the blend space opens: the test compares the places and reads nothing that could be freed.
TEST_F(GraphPanelHistoryTests, TheGraphOfAStateStaysInItsPlaceWhenABlendSpaceInItOpens)
{
    const auto modelWith = [](const std::string& nodeId, const std::string& typeId)
    {
        Graph::Model model = MakeModel(nodeId, "0");
        model.Nodes.front().TypeId = typeId;
        return model;
    };
    Graph::Model states = modelWith("state", "State");
    GraphSubgraphStore::StoreSubgraph(states.Nodes.front(), modelWith("blend", "BlendSpace1D"));
    Graph::Model root = modelWith("machine", "StateMachine");
    GraphSubgraphStore::StoreSubgraph(root.Nodes.front(), states);
    Panel->RootModel() = std::move(root);
    Panel->Canvas()->SetModel(&Panel->RootModel());
    ASSERT_TRUE(Panel->SetNodeParameter("machine", "value", "1"));

    OpenNest("machine");
    OpenNest("state");
    ASSERT_EQ(Panel->CurrentNestKind(), GraphNestKind::PoseGraph);
    const Graph::Model* state = Panel->ActiveGraphModel();
    ASSERT_EQ(Panel->Canvas()->GetModel(), state);

    OpenNest("blend");
    ASSERT_EQ(Panel->CurrentNestKind(), GraphNestKind::BlendSpace1D);
    ASSERT_EQ(Panel->ActiveGraphModel(), state) << "the canvas has a graph that is freed";
    ASSERT_EQ(Panel->Canvas()->GetModel(), state);

    History.Undo();
    EXPECT_EQ(Panel->RootModel().FindNode("machine")->Parameters.GetString("value", ""), "0");
    EXPECT_EQ(Panel->CurrentNestKind(), GraphNestKind::BlendSpace1D);
    ASSERT_EQ(Panel->Canvas()->GetModel(), Panel->ActiveGraphModel());
    EXPECT_NE(Panel->Canvas()->GetModel()->FindNode("blend"), nullptr);
}

} // namespace

namespace GameEngine::Platform
{
// The test chooses a destination while GraphPanel performs its normal save and history work.
std::filesystem::path SaveFile(const std::filesystem::path&, const char*, const char*)
{
    ++s_SaveDialogCalls;
    return std::exchange(s_SavePath, {});
}

std::filesystem::path SelectFile(const std::filesystem::path&, const char*, const char*)
{
    return std::exchange(s_OpenPath, {});
}
} // namespace GameEngine::Platform

// Open in a graph panel shows the panel that has the file already. Two panels with one file would each save over the other.
// The panel keeps its own graph and asks nothing about its unsaved changes.
TEST_F(GraphPanelHistoryTests, OpenShowsThePanelThatHasTheGraphAlready)
{
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    auto owned = std::make_unique<HistoryGraphPanel>();
    HistoryGraphPanel& other = *owned;
    Manager.GetRootElement()->AddChild(std::move(owned));
    ASSERT_TRUE(other.SetNodeParameter("node", "value", "5"));
    std::filesystem::path shown;
    other.SetRequestOpenGraphAsset(
        [&shown](const std::filesystem::path& path)
        {
            shown = path;
            return true;
        });

    s_OpenPath = file;
    UIElement* open = other.FindById(HashStringId("NodeGraphOpenButton"));
    ASSERT_NE(open, nullptr);
    UIEvent click{};
    click.Id = kEventButtonClick;
    open->DispatchEvent(click);
    Manager.DrainDeferredActionsOnce();

    EXPECT_EQ(shown, file);
    EXPECT_TRUE(other.GetCurrentGraphPath().empty());
    EXPECT_EQ(other.Value(), "5");
    EXPECT_EQ(EditorTesting::FindFirst<SaveSceneChangesModal>(*Manager.GetRootElement()), nullptr);
}

// The question before a quit names the unsaved graph. Its Save asks for the file of an untitled graph, and gives the
// reason for a graph that is not saved. Another project without a save puts the graph back to its file.
TEST_F(GraphPanelHistoryTests, TheQuestionBeforeAQuitIsForTheGraphToo)
{
    EXPECT_TRUE(Editor::NamesOfAllUnsavedDocuments().empty());
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    EXPECT_EQ(Editor::NamesOfAllUnsavedDocuments().size(), 1u);
    int ends = 0;
    std::vector<std::string> notSaved;
    const auto save = [&]
    {
        Editor::SaveAllUnsavedDocuments(Manager.GetRootElement(),
                                        [&](std::vector<std::string> texts)
                                        {
                                            ++ends;
                                            notSaved = std::move(texts);
                                        });
    };

    const std::filesystem::path chosen = std::exchange(s_SavePath, {});
    save();
    EXPECT_EQ(ends, 0) << "the quit goes on after a Cancel in the save dialog";
    s_SavePath = chosen;
    save();
    EXPECT_EQ(ends, 1);
    EXPECT_TRUE(notSaved.empty());
    EXPECT_TRUE(Editor::NamesOfAllUnsavedDocuments().empty());

    const std::filesystem::path path = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "2"));
    EXPECT_EQ(Editor::NamesOfAllUnsavedDocuments(), std::vector<std::string>{path.filename().string()});
    {
        const TestUtils::ScopedReadOnlyFile readOnly(path);
        save();
    }
    ASSERT_EQ(notSaved.size(), 1u) << "nothing says that the graph is not saved";
    EXPECT_NE(notSaved.front().find("Graph: cannot write"), std::string::npos) << notSaved.front();
    EXPECT_EQ(Panel->Value(), "2");

    Editor::DiscardAllUnsavedDocuments();
    EXPECT_TRUE(Editor::NamesOfAllUnsavedDocuments().empty());
    EXPECT_EQ(Panel->Value(), "1");
}

// The project does not have the folder for a new graph yet.
TEST_F(GraphPanelHistoryTests, WithoutAScreenAnUntitledGraphGetsAFile)
{
    Context.AssetsRoot = Directory.Path() / "Assets";
    Panel->SetContext(&Context);
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    const std::vector<std::string> texts = SaveWithoutAScreen();

    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    EXPECT_EQ(file.parent_path(), Context.AssetsRoot);
    EXPECT_TRUE(std::filesystem::exists(file));
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_NE(texts.front().find("Untitled (Recovered)"), std::string::npos) << texts.front();
    EXPECT_FALSE(Panel->HasUnsavedChanges());
}

// The new file cannot be made. The graph still has no file, so the next save tries again and says the same.
TEST_F(GraphPanelHistoryTests, WithoutAScreenAnUntitledGraphThatGetsNoFileStaysUntitled)
{
    Context.AssetsRoot = Directory.Path() / "NotAFolder";
    std::ofstream(Context.AssetsRoot) << "a file";
    Panel->SetContext(&Context);
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    for (int save = 0; save < 2; ++save)
    {
        const std::vector<std::string> texts = SaveWithoutAScreen();
        ASSERT_EQ(texts.size(), 1u);
        EXPECT_NE(texts.front().find("has no file. Graph: cannot write the new file"), std::string::npos)
            << texts.front();
        EXPECT_TRUE(Panel->GetCurrentGraphPath().empty()) << Panel->GetCurrentGraphPath();
        EXPECT_TRUE(Panel->HasUnsavedChanges());
    }
}

// The user renames the file of an open graph that has an unsaved edit. The save writes the edit there and makes no file
// under the old name. A new file with the old name is another graph.
TEST_F(GraphPanelHistoryTests, TheSaveFollowsAGraphThatTheUserRenamed)
{
    Context.Assets = &Assets;
    Panel->SetContext(&Context);
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path oldFile = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "7"));

    const std::filesystem::path newFile = Directory.Path() / "second.graph";
    std::filesystem::rename(oldFile, newFile);
    const AssetRename move{GUID::Generate(), oldFile, newFile};
    Assets.AssetsRenamed.Invoke(std::span(&move, 1u));
    EXPECT_EQ(GraphPanel::FindLiveByPath(newFile), Panel) << "a double click opens the graph a second time";
    EXPECT_EQ(GraphPanel::FindLiveByPath(oldFile), nullptr) << "a new graph with the old name shows this one";

    ASSERT_TRUE(Panel->SaveGraph());
    EXPECT_FALSE(std::filesystem::exists(oldFile)) << "the graph is back under its old name";
    GraphAsset saved(move.Guid, newFile);
    ASSERT_TRUE(saved.Load());
    ASSERT_NE(saved.GetModel().FindNode("node"), nullptr);
    EXPECT_EQ(saved.GetModel().FindNode("node")->Parameters.GetString("value", ""), "7");
}

// A pull changed the file of a graph with an unsaved edit. The save writes nothing before the answer. Cancel keeps both,
// Replace writes the edit, and Reload shows the graph of the file.
TEST_F(GraphPanelHistoryTests, ASaveAsksBeforeItReplacesAGraphThatChangedOnDisk)
{
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "7"));
    ASSERT_TRUE(SaveGraphToPath(MakeModel("node", "3"), file));
    const auto savedValue = [&file]
    {
        GraphAsset saved(GUID::Generate(), file);
        EXPECT_TRUE(saved.Load());
        const Graph::Node* node = saved.GetModel().FindNode("node");
        return node ? node->Parameters.GetString("value", "") : "missing";
    };
    const auto question = [this]
    {
        return dynamic_cast<SaveSceneChangesModal*>(
            Manager.GetRootElement()->FindById(HashStringId("ChangedFileQuestion")));
    };

    EXPECT_FALSE(Panel->SaveGraph());
    ASSERT_NE(question(), nullptr);
    EXPECT_TRUE(question()->IsVisible());
    question()->ChooseCancel();
    EXPECT_EQ(savedValue(), "3");
    EXPECT_EQ(Panel->Value(), "7");
    EXPECT_TRUE(Panel->HasUnsavedChanges());

    EXPECT_FALSE(Panel->SaveGraph());
    question()->ChooseDontSave();
    EXPECT_EQ(savedValue(), "7");
    EXPECT_FALSE(Panel->HasUnsavedChanges());

    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "8"));
    ASSERT_TRUE(SaveGraphToPath(MakeModel("node", "4"), file));
    EXPECT_FALSE(Panel->SaveGraph());
    question()->ChooseSave();
    EXPECT_EQ(savedValue(), "4");
    EXPECT_EQ(Panel->Value(), "4");
    EXPECT_FALSE(Panel->HasUnsavedChanges());
}

// Each of the other answers loses a text that no undo brings back, so a person who presses Enter without a look keeps both.
TEST_F(GraphPanelHistoryTests, EnterCancelsTheQuestionAboutAGraphThatChangedOnDisk)
{
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "7"));
    ASSERT_TRUE(SaveGraphToPath(MakeModel("node", "3"), file));
    String pulled;
    ASSERT_TRUE(ReadFileTextShared(file, pulled));
    for (const int key : {Input::kKeyCode_Enter, Input::kKeyCode_NumPadEnter})
    {
        EXPECT_FALSE(Panel->SaveGraph());
        const auto* question = dynamic_cast<SaveSceneChangesModal*>(
            Manager.GetRootElement()->FindById(HashStringId("ChangedFileQuestion")));
        ASSERT_TRUE(question && question->IsVisible());
        Manager.DrainDeferredActionsOnce();
        (void)Manager.OnKey(key, Input::kKeyActionPress, 0);
        (void)Manager.OnKey(key, Input::kKeyActionRelease, 0);
        EXPECT_FALSE(question->IsVisible()) << "key " << key;
        String text;
        ASSERT_TRUE(ReadFileTextShared(file, text));
        EXPECT_EQ(std::string(text), std::string(pulled)) << "key " << key;
        EXPECT_EQ(Panel->Value(), "7") << "key " << key;
        EXPECT_TRUE(Panel->HasUnsavedChanges());
    }
}

// A merge leaves its marks in the file of a graph without unsaved changes, and the panel keeps the graph that it has.
// The save asks, and Replace writes that graph.
TEST_F(GraphPanelHistoryTests, ReplaceRepairsAFileThatDoesNotOpenAsAGraph)
{
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    ASSERT_FALSE(Panel->HasUnsavedChanges());
    String good;
    ASSERT_TRUE(ReadFileTextShared(file, good));
    std::ofstream(file, std::ios::binary) << "<<<<<<< HEAD\n";
    int saved = 0;
    EXPECT_FALSE(Panel->SaveGraph([&saved] { ++saved; }));
    auto* question = dynamic_cast<SaveSceneChangesModal*>(
        Manager.GetRootElement()->FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_NE(question, nullptr);

    question->ChooseDontSave();
    String repaired;
    ASSERT_TRUE(ReadFileTextShared(file, repaired));
    EXPECT_EQ(std::string(repaired), std::string(good));
    EXPECT_EQ(saved, 1);
}

// The same file, and the user chooses the Reload. It cannot open, so the panel keeps its graph and says why.
TEST_F(GraphPanelHistoryTests, AReloadOfAFileThatDoesNotOpenAsAGraphSaysThat)
{
    ASSERT_TRUE(Panel->SaveGraph());
    const std::string value = Panel->Value();
    std::ofstream(Panel->GetCurrentGraphPath(), std::ios::binary) << "<<<<<<< HEAD\n";
    int saved = 0;
    EXPECT_FALSE(Panel->SaveGraph([&saved] { ++saved; }));
    auto* question = dynamic_cast<SaveSceneChangesModal*>(
        Manager.GetRootElement()->FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_NE(question, nullptr);
    Editor::TestStubs::SceneViewNoticeCount() = 0;

    question->ChooseSave();
    EXPECT_EQ(Panel->Value(), value);
    EXPECT_EQ(saved, 0);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("does not open as a graph now"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
}

// A graph without unsaved changes takes the text that a pull brought, and the user stays at the node and in the view where
// they were. The selection goes when the new graph does not have the node.
TEST_F(GraphPanelHistoryTests, AGraphWithoutChangesTakesTheTextOfItsFileAndKeepsThePlace)
{
    ASSERT_TRUE(Assets.Initialize(Directory.Path(), nullptr, Directory.Path() / "AssetDatabase.assetdb",
                                  Directory.Path() / "Cache"));
    Context.Assets = &Assets;
    Panel->SetContext(&Context);
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    const GUID guid = Assets.ResolveAssetGuid(file);
    ASSERT_FALSE(guid.IsNull());
    Panel->Canvas()->SetSelectedNodeId("node");
    Panel->Canvas()->SetPanZoom(40.0f, 50.0f, 0.75f);
    const auto pull = [&](const Graph::Model& model)
    {
        EXPECT_TRUE(SaveGraphToPath(model, file));
        Assets.FilesChanged.Invoke(std::span(&guid, 1u));
        for (int read = 0; read < 2; ++read)
        {
            std::this_thread::sleep_for(Editor::AssetFileLook::kInterval);
            Editor::TakeNewTextsOfAllDocuments(&History);
        }
    };

    std::vector<std::string> inspected;
    bool isNodeInspected = true;
    Panel->SetIsNodeInspected([&isNodeInspected] { return isNodeInspected; });
    Panel->SetOnNodeSelected([&inspected](const std::string&, const std::string&, const std::string&,
                                          const std::unordered_map<std::string, std::string>& parameters,
                                          const std::string&) { inspected.push_back(parameters.at("value")); });

    pull(MakeModel("node", "3"));
    Panel->Update();
    EXPECT_EQ(Panel->Value(), "3");
    EXPECT_EQ(inspected, std::vector<std::string>{"3"});
    EXPECT_FALSE(Panel->HasUnsavedChanges());
    EXPECT_EQ(Panel->Canvas()->GetSelectedNodeId(), "node");
    float panX = 0.0f;
    float panY = 0.0f;
    float zoom = 0.0f;
    Panel->Canvas()->GetPanZoom(panX, panY, zoom);
    EXPECT_FLOAT_EQ(panX, 40.0f);
    EXPECT_FLOAT_EQ(panY, 50.0f);
    EXPECT_FLOAT_EQ(zoom, 0.75f);

    // The Inspector shows another object now, and keeps it.
    isNodeInspected = false;
    pull(MakeModel("node", "4"));
    Panel->Update();
    EXPECT_EQ(Panel->Value(), "4");
    EXPECT_EQ(inspected.size(), 1u);

    pull(MakeModel("other", "5"));
    EXPECT_EQ(Panel->Value("other"), "5");
    EXPECT_EQ(Panel->Canvas()->GetSelectedNodeId(), "");
    Panel->SetContext(nullptr);
    Assets.Shutdown();
}

// A pull comes while the user holds something. The graph takes the text after the end, so no gesture loses its node.
TEST_F(GraphPanelHistoryTests, AGraphTakesTheTextOfItsFileAfterTheOpenGesture)
{
    ASSERT_TRUE(Assets.Initialize(Directory.Path(), nullptr, Directory.Path() / "AssetDatabase.assetdb",
                                  Directory.Path() / "Cache"));
    Context.Assets = &Assets;
    Panel->SetContext(&Context);
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    const GUID guid = Assets.ResolveAssetGuid(file);
    ASSERT_FALSE(guid.IsNull());
    const auto takeNewTexts = [this]
    {
        for (int read = 0; read < 2; ++read)
        {
            std::this_thread::sleep_for(Editor::AssetFileLook::kInterval);
            Editor::TakeNewTextsOfAllDocuments(&History);
        }
    };
    const auto pull = [&](const std::string& value)
    {
        EXPECT_TRUE(SaveGraphToPath(MakeModel("node", value), file));
        Assets.FilesChanged.Invoke(std::span(&guid, 1u));
        takeNewTexts();
    };

    // The pointer is held, as in a drag of a wire.
    Manager.CaptureMouse(Panel->Canvas());
    pull("3");
    EXPECT_EQ(Panel->Value(), "0");
    Manager.ReleaseMouseCapture();
    takeNewTexts();
    EXPECT_EQ(Panel->Value(), "3");

    // An edit of another object is open: a read of the graph would end it.
    using Target = Editor::UndoRedoService::SnapshotTarget;
    Editor::UndoRedoService::InteractiveEdit edit = History.BeginInteractiveEdit(
        "Move", Target(0, [](const int&, Target::Snapshot&) { return true; },
                       [](const int&, const Target::Snapshot&) { return true; }));
    ASSERT_TRUE(History.HasOpenInteractiveEdit());
    pull("4");
    EXPECT_EQ(Panel->Value(), "3");
    EXPECT_TRUE(History.HasOpenInteractiveEdit()) << "the read of the graph ended the edit of another object";
    edit.Commit();
    takeNewTexts();
    EXPECT_EQ(Panel->Value(), "4");

    // A drag of the node changes the graph, so the save asks. The node stays where the user put it.
    const auto pointer = [this](auto id, float x, float y)
    {
        UIEvent event{};
        event.Id = id;
        event.X = x;
        event.Y = y;
        Panel->Canvas()->DispatchEvent(event);
    };
    Panel->Canvas()->SetPanZoom(0.0f, 0.0f, 1.0f);
    const auto place = [this] { return Panel->RootModel().FindNode("node")->PositionX; };
    const float start = place();
    const float y = Panel->RootModel().FindNode("node")->PositionY + 10.0f;
    pointer(kEventMouseDown, start + 60.0f, y);
    pointer(kEventMouseMove, start + 80.0f, y);
    pointer(kEventMouseMove, start + 460.0f, y);
    ASSERT_NE(place(), start) << "the test drags no node";
    pull("5");
    EXPECT_EQ(Panel->Value(), "4");
    pointer(kEventMouseUp, start + 460.0f, y);
    Manager.DrainDeferredActionsOnce();
    takeNewTexts();
    EXPECT_EQ(Panel->Value(), "4");
    EXPECT_NE(place(), start);
    EXPECT_TRUE(Panel->HasUnsavedChanges());
    EXPECT_FALSE(Panel->SaveGraph()) << "the save replaced the pull without a question";
    EXPECT_TRUE(History.Undo());
    EXPECT_EQ(place(), start);
    Panel->SetContext(nullptr);
    Assets.Shutdown();
}

// The same graph before a quit, and after a lost graphics device, when nobody can answer: the edit goes beside the file.
TEST_F(GraphPanelHistoryTests, AQuitDoesNotReplaceAGraphThatChangedOnDisk)
{
    ASSERT_TRUE(Panel->SaveGraph());
    s_SaveDialogCalls = 0;
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "7"));
    ASSERT_TRUE(SaveGraphToPath(MakeModel("node", "3"), file));
    String pulled;
    ASSERT_TRUE(ReadFileTextShared(file, pulled));
    const auto fileText = [&file]
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(file, text));
        return text;
    };

    int ends = 0;
    Editor::SaveAllUnsavedDocuments(Manager.GetRootElement(), [&ends](std::vector<std::string>) { ++ends; });
    EXPECT_EQ(ends, 0);
    EXPECT_EQ(fileText(), pulled);
    auto* question = dynamic_cast<SaveSceneChangesModal*>(
        Manager.GetRootElement()->FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_NE(question, nullptr);
    question->ChooseCancel();

    const std::vector<std::string> texts = SaveWithoutAScreen();
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_NE(texts.front().find("first (Recovered).graph"), std::string::npos) << texts.front();
    EXPECT_EQ(fileText(), pulled);
    EXPECT_EQ(Panel->Value(), "3");
    GraphAsset recovered(GUID::Generate(), Directory.Path() / "first (Recovered).graph");
    ASSERT_TRUE(recovered.Load());
    ASSERT_NE(recovered.GetModel().FindNode("node"), nullptr);
    EXPECT_EQ(recovered.GetModel().FindNode("node")->Parameters.GetString("value", ""), "7");
}

// A delete takes the file of a graph with an unsaved edit, and another graph gets the name. The save of the first one
// leaves it and says what to do. When the name is free again, the save writes the edit.
TEST_F(GraphPanelHistoryTests, AGraphIsNotSavedOverTheOneThatTookItsDeletedName)
{
    Editor::FollowedAssetPath::DeletedPaths deleted;
    const std::filesystem::path file = EditAndDeleteTheFile(deleted);
    std::ofstream(file, std::ios::binary) << "another graph";
    EXPECT_FALSE(Panel->SaveGraph());
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("another file has the name now"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(Panel->HasUnsavedChanges());
    String onDisk;
    ASSERT_TRUE(ReadFileTextShared(file, onDisk));
    EXPECT_EQ(std::string(onDisk), "another graph");

    std::filesystem::remove(file);
    EXPECT_TRUE(Panel->SaveGraph());
    EXPECT_FALSE(Panel->HasUnsavedChanges());
}

// A double click on the graph that took the name opens that one. The panel of the deleted graph is not it.
TEST_F(GraphPanelHistoryTests, TheGraphThatTookADeletedNameIsNotTheOpenOne)
{
    Editor::FollowedAssetPath::DeletedPaths deleted;
    const std::filesystem::path file = EditAndDeleteTheFile(deleted);
    EXPECT_EQ(GraphPanel::FindLiveByPath(file), Panel);
    std::ofstream(file, std::ios::binary) << "another graph";
    EXPECT_EQ(GraphPanel::FindLiveByPath(file), nullptr);
}

TEST_F(GraphPanelHistoryTests, AGraphWhoseDeletedFileIsWrittenAgainFollowsARename)
{
    Editor::FollowedAssetPath::DeletedPaths deleted;
    const std::filesystem::path file = EditAndDeleteTheFile(deleted);
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path newFile = Directory.Path() / "second.graph";
    std::filesystem::rename(file, newFile);
    const AssetRename move{GUID::Generate(), file, newFile};
    Assets.AssetsRenamed.Invoke(std::span(&move, 1u));
    EXPECT_EQ(Panel->GetCurrentGraphPath(), newFile);
}

// A discard of the edits reads the file of the graph again. When another graph has the name now, the panel is empty.
TEST_F(GraphPanelHistoryTests, ADiscardDoesNotReadTheGraphThatTookTheDeletedName)
{
    Context.Assets = &Assets;
    Panel->SetContext(&Context);
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "7"));
    Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&Assets, file); // the file that is there now is another one

    Panel->DiscardUnsavedDocuments();
    EXPECT_TRUE(Panel->GetCurrentGraphPath().empty()) << Panel->GetCurrentGraphPath();
    EXPECT_EQ(Panel->Value(), "missing");
}

// The title shows the new name of the file, also after the panel moved to another window.
TEST_F(GraphPanelHistoryTests, TheTitleFollowsAGraphThatTheUserRenamed)
{
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "no Vulkan device, and a window without one refreshes nothing";
    Context.Assets = &Assets;
    Panel->SetContext(&Context);
    ASSERT_TRUE(Panel->SaveGraph());
    UIManager window{SharedHeadlessDevice()};
    window.SetRoot(std::make_unique<UIElement>());
    window.GetRootElement()->AddChild(Panel->GetParent()->TakeChild(Panel));

    const AssetRename move{GUID::Generate(), Panel->GetCurrentGraphPath(), Directory.Path() / "second.graph"};
    Assets.AssetsRenamed.Invoke(std::span(&move, 1u));
    window.Update(1.0f);
    const auto* title = dynamic_cast<const Label*>(Panel->FindById(HashStringId("NodeGraphTitleLabel")));
    ASSERT_NE(title, nullptr);
    EXPECT_NE(title->GetText().find("second.graph"), std::string::npos) << title->GetText();
}

// Nobody knows if a file that cannot be read has a change, so the save writes nothing and says that.
TEST_F(GraphPanelHistoryTests, ASaveOverAFileThatCannotBeReadSaysThat)
{
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path file = Panel->GetCurrentGraphPath();
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "7"));
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    {
        const ScopedAccessDenied unread(file, kReadOfFile);
        ASSERT_TRUE(unread.IsDenied());
        EXPECT_FALSE(Panel->SaveGraph());
    }
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("cannot be read now"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(Panel->HasUnsavedChanges());
    EXPECT_TRUE(Panel->SaveGraph());
}

// A save that cannot write the graph's file reports false, keeps the panel's unsaved changes and the file as it was.
TEST_F(GraphPanelHistoryTests, ASaveThatFailsKeepsTheUnsavedChangesAndTheFile)
{
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "1"));
    ASSERT_TRUE(Panel->SaveGraph());
    const std::filesystem::path path = Panel->GetCurrentGraphPath();
    String saved;
    ASSERT_TRUE(ReadFileTextShared(path, saved));
    ASSERT_TRUE(Panel->SetNodeParameter("node", "value", "2"));
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    {
        const TestUtils::ScopedReadOnlyFile readOnly(path);
        EXPECT_FALSE(Panel->SaveGraph());
    }
    Editor::NoteSourceAssetSaved(path);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Graph: cannot write"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(Panel->HasUnsavedChanges());
    String onDisk;
    ASSERT_TRUE(ReadFileTextShared(path, onDisk));
    EXPECT_EQ(std::string(onDisk), std::string(saved));
}
