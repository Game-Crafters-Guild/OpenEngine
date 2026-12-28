#include "Panels/GraphPanel.h"

#include "Graph/GraphAsset.h"
#include "Graph/GraphModel.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/ConfirmActionModal.h"
#include "TestTempDir.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UndoRedo/UndoRedoService.h"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

Label* FindLabelContaining(UIElement& element, const std::string& text)
{
    if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText().find(text) != std::string::npos)
        return label;
    for (const auto& child : element.GetChildren())
        if (Label* found = FindLabelContaining(*child, text))
            return found;
    return nullptr;
}

// The controls under `element` that carry `cssClass`, in tree order.
template <class Control>
void CollectControls(UIElement& element, const std::string& cssClass, std::vector<Control*>& controls)
{
    if (auto* control = dynamic_cast<Control*>(&element); control && element.HasClass(cssClass))
        controls.push_back(control);
    for (const auto& child : element.GetChildren())
        CollectControls(*child, cssClass, controls);
}

// The control with `cssClass` in the Variables board row whose name field shows `name`.
template <class Control>
Control* RowControl(UIElement& board, const std::string& name, const std::string& cssClass)
{
    std::vector<TextField*> nameFields;
    CollectControls(board, "node-graph-variable-name", nameFields);
    for (TextField* field : nameFields)
    {
        if (field->GetValue() != name || !field->GetParent())
            continue;
        std::vector<Control*> controls;
        CollectControls(*field->GetParent(), cssClass, controls);
        return controls.empty() ? nullptr : controls.front();
    }
    return nullptr;
}

// A graph kind whose implied variables the test names. The shipped kinds imply a variable from the
// variableName text of a node, and nothing trims that text.
class VariableBoardPanel final : public GraphPanel
{
public:
    VariableBoardPanel() : GraphPanel(Graph::kKindIdGameLogic)
    {
        GraphKindHooks hooks;
        hooks.CollectImpliedVariables = [this](std::vector<Graph::Variable>& variables,
                                               std::unordered_set<std::string>& names) { AddImplied(variables, names); };
        hooks.OnPublicVariablesEdited = [this](bool syncDisk) { PublicEdits.push_back(syncDisk); };
        SetKindHooks(std::move(hooks));
        SetupUI();
    }

    using GraphPanel::RootModel;

    std::vector<std::string> Implied;
    std::vector<std::string> StoredNamesSeen;
    std::vector<bool> PublicEdits;

private:
    void AddImplied(std::vector<Graph::Variable>& variables, std::unordered_set<std::string>& names)
    {
        StoredNamesSeen.assign(names.begin(), names.end());
        for (const std::string& name : Implied)
        {
            Graph::Variable variable;
            variable.Name = name;
            variable.Type = "float";
            variable.Value = "0";
            variables.push_back(std::move(variable));
        }
    }
};

Graph::Model MakeBoardModel()
{
    Graph::Model model;
    model.KindId = Graph::kKindIdGameLogic;
    return model;
}

Graph::Variable MakeVariable(const std::string& name, const std::string& type, const std::string& value)
{
    Graph::Variable variable;
    variable.Name = name;
    variable.Type = type;
    variable.Value = value;
    return variable;
}

void AddVariableNode(Graph::Model& model, const std::string& nodeId, const std::string& variableName)
{
    Graph::Node node;
    node.Id = nodeId;
    node.TypeId = "HistoryTestNode";
    node.Parameters["variableName"] = variableName;
    model.Nodes.push_back(std::move(node));
}

// The Variables board trims a variable name at both ends wherever a name enters it: typed, read from
// a graph file, read from a node, or given by the Inspector.
class GraphPanelVariableNameTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        Manager.SetRoot(std::make_unique<UIElement>());
        auto panel = std::make_unique<VariableBoardPanel>();
        Panel = panel.get();
        Panel->SetUndoRedoService(&History);
        Manager.GetRootElement()->AddChild(std::move(panel));
    }

    void TearDown() override
    {
        Manager.DrainDeferredActionsOnce();
    }

    // Opens `model` from a graph file, as the editor does, and builds the board.
    void Open(const Graph::Model& model)
    {
        const std::filesystem::path path = Directory.Path() / "opened.graph";
        ASSERT_TRUE(SaveGraphToPath(model, path));
        ASSERT_TRUE(Panel->OpenGraph(path));
        Manager.DrainDeferredActionsOnce();
    }

    const Graph::Variable* Stored(const std::string& name) const
    {
        for (const Graph::Variable& variable : Panel->RootModel().Variables)
            if (variable.Name == name)
                return &variable;
        return nullptr;
    }

    std::string NodeVariableName(const std::string& nodeId)
    {
        const Graph::Node* node = Panel->RootModel().FindNode(nodeId);
        return node ? node->Parameters.GetString("variableName", "") : "missing";
    }

    std::vector<std::string> BoardNames()
    {
        std::vector<TextField*> fields;
        CollectControls(*Panel, "node-graph-variable-name", fields);
        std::vector<std::string> names;
        for (TextField* field : fields)
            names.push_back(field->GetValue());
        return names;
    }

    TestUtils::ScopedTempDir Directory{TestUtils::MakeUniqueTempDirectory("GraphPanelVariableNameTests")};
    Editor::UndoRedoService History;
    UIManager Manager{nullptr};
    VariableBoardPanel* Panel = nullptr;
};

TEST_F(GraphPanelVariableNameTests, ARenameAlsoRenamesANodeWhoseVariableNameHasSpacesAroundIt)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("Speed", "float", "0"));
    AddVariableNode(model, "reader", " Speed ");
    Open(model);
    TextField* nameField = RowControl<TextField>(*Panel, "Speed", "node-graph-variable-name");
    ASSERT_NE(nameField, nullptr);

    nameField->SetValue("Pace");
    nameField->NotifyValueChanged();

    EXPECT_EQ(NodeVariableName("reader"), "Pace");
}

TEST_F(GraphPanelVariableNameTests, ABoolValueWithSpacesAroundItReadsAsTrue)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("Flag", "bool", "false"));
    Open(model);

    ASSERT_TRUE(Panel->EditGraphVariableFromInspector("Flag", " TRUE ", true));

    ASSERT_NE(Stored("Flag"), nullptr);
    EXPECT_EQ(Stored("Flag")->Value, "true");
}

TEST_F(GraphPanelVariableNameTests, ThePublicToggleOfAnImpliedNameWithSpacesStoresTheNameTrimmed)
{
    Panel->Implied = {"  Implied  "};
    Open(MakeBoardModel());
    Toggle* publicToggle = RowControl<Toggle>(*Panel, "  Implied  ", "node-graph-variable-toggle");
    ASSERT_NE(publicToggle, nullptr);

    publicToggle->SetValue(true);
    publicToggle->NotifyValueChanged();

    ASSERT_NE(Stored("Implied"), nullptr);
    EXPECT_TRUE(Stored("Implied")->IsPublic);
    EXPECT_EQ(Stored("  Implied  "), nullptr);
}

TEST_F(GraphPanelVariableNameTests, AStoredNameWithSpacesReachesTheKindTrimmed)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("  Speed  ", "float", "0"));
    Open(model);

    EXPECT_EQ(Panel->StoredNamesSeen, std::vector<std::string>{"Speed"});
}

TEST_F(GraphPanelVariableNameTests, RenamingAnImpliedNameWithSpacesRenamesTheNodesOfTheTrimmedName)
{
    Panel->Implied = {"  Implied  "};
    Graph::Model model = MakeBoardModel();
    AddVariableNode(model, "reader", "Implied");
    Open(model);
    TextField* nameField = RowControl<TextField>(*Panel, "  Implied  ", "node-graph-variable-name");
    ASSERT_NE(nameField, nullptr);

    nameField->SetValue("Renamed");
    nameField->NotifyValueChanged();

    EXPECT_EQ(NodeVariableName("reader"), "Renamed");
    EXPECT_NE(Stored("Renamed"), nullptr);
}

TEST_F(GraphPanelVariableNameTests, ATypedNameWithSpacesAroundItIsStoredTrimmed)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("Speed", "float", "0"));
    Open(model);
    TextField* nameField = RowControl<TextField>(*Panel, "Speed", "node-graph-variable-name");
    ASSERT_NE(nameField, nullptr);

    nameField->SetValue("  Pace  ");
    nameField->NotifyValueChanged();

    EXPECT_NE(Stored("Pace"), nullptr);
    EXPECT_EQ(Stored("  Pace  "), nullptr);
}

TEST_F(GraphPanelVariableNameTests, ATypeChangeOfAnImpliedNameWithSpacesWarnsWithTheTrimmedName)
{
    Panel->Implied = {"  Implied  "};
    Graph::Model model = MakeBoardModel();
    AddVariableNode(model, "reader", "Implied");
    Open(model);
    Dropdown* typeDropdown = RowControl<Dropdown>(*Panel, "  Implied  ", "node-graph-variable-type");
    ASSERT_NE(typeDropdown, nullptr);

    typeDropdown->SetSelectedValue("int");

    EXPECT_NE(FindLabelContaining(*Manager.GetRootElement(), "Variable \"Implied\" is already used by 1 node."), nullptr);
}

TEST_F(GraphPanelVariableNameTests, ATypeChangeWarningIgnoresEnterAndNumPadEnter)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("Speed", "float", "0"));
    AddVariableNode(model, "reader", "Speed");
    Open(model);
    Dropdown* typeDropdown = RowControl<Dropdown>(*Panel, "Speed", "node-graph-variable-type");
    ASSERT_NE(typeDropdown, nullptr);

    typeDropdown->SetSelectedValue("int");
    ConfirmActionModal* modal = nullptr;
    for (const auto& child : Manager.GetRootElement()->GetChildren())
        if (auto* candidate = dynamic_cast<ConfirmActionModal*>(child.get()); candidate && candidate->IsVisible())
            modal = candidate;
    ASSERT_NE(modal, nullptr);
    Manager.DrainDeferredActionsOnce();

    EXPECT_TRUE(Manager.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(modal->IsVisible());
    ASSERT_NE(Stored("Speed"), nullptr);
    EXPECT_EQ(Stored("Speed")->Type, "float");

    EXPECT_TRUE(Manager.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(modal->IsVisible());
    EXPECT_EQ(Stored("Speed")->Type, "float");

    EXPECT_TRUE(Manager.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    EXPECT_FALSE(modal->IsVisible());
    EXPECT_EQ(Stored("Speed")->Type, "float");
}

TEST_F(GraphPanelVariableNameTests, AnInspectorNameWithSpacesOfAPublicVariableReportsThePublicEdit)
{
    Graph::Model model = MakeBoardModel();
    Graph::Variable variable = MakeVariable("Speed", "float", "0");
    variable.IsPublic = true;
    model.Variables.push_back(std::move(variable));
    Open(model);
    Panel->PublicEdits.clear();

    ASSERT_TRUE(Panel->EditGraphVariableFromInspector("  Speed  ", "2", true));

    ASSERT_NE(Stored("Speed"), nullptr);
    EXPECT_EQ(Stored("Speed")->Value, "2");
    EXPECT_EQ(Panel->PublicEdits, std::vector<bool>{true});
}

TEST_F(GraphPanelVariableNameTests, TheVariablesSearchMatchesANameInAnyLetterCase)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("Speed", "float", "0"));
    Open(model);
    std::vector<TextField*> searchFields;
    CollectControls(*Panel, "node-graph-variables-search", searchFields);
    ASSERT_EQ(searchFields.size(), 1u);

    searchFields.front()->SetValue("SPE");
    searchFields.front()->NotifyValueChanging();
    Manager.DrainDeferredActionsOnce();

    EXPECT_EQ(BoardNames(), std::vector<std::string>{"Speed"});
}

TEST_F(GraphPanelVariableNameTests, TheBoardListsNamesInLetterOrderWhateverTheirCase)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("gamma", "float", "0"));
    model.Variables.push_back(MakeVariable("beta", "float", "0"));
    model.Variables.push_back(MakeVariable("Beta", "float", "0"));
    model.Variables.push_back(MakeVariable("alpha", "float", "0"));
    Open(model);

    // Two names that differ only in letter case keep the order of their bytes.
    EXPECT_EQ(BoardNames(), (std::vector<std::string>{"alpha", "Beta", "beta", "gamma"}));
}

TEST_F(GraphPanelVariableNameTests, TwoVariablesWithOneCreatedOrderGetTwoOrders)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("First", "float", "0"));
    model.Variables.push_back(MakeVariable("Second", "float", "0"));
    Open(model);

    const std::vector<Graph::Variable>& variables = Panel->RootModel().Variables;
    ASSERT_EQ(variables.size(), 2u);
    EXPECT_EQ(variables[0].CreatedOrder, 0u);
    EXPECT_EQ(variables[1].CreatedOrder, 1u);
}

TEST_F(GraphPanelVariableNameTests, AnAddedVariableTakesTheFirstFreeName)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("variable", "float", "0"));
    Open(model);
    std::vector<Button*> addButtons;
    CollectControls(*Panel, "node-graph-variables-add", addButtons);
    ASSERT_EQ(addButtons.size(), 1u);

    UIEvent click{};
    click.Id = kEventButtonClick;
    addButtons.front()->DispatchEvent(click);

    EXPECT_NE(Stored("variable1"), nullptr);
}

TEST_F(GraphPanelVariableNameTests, AStringVariableKeepsItsValue)
{
    Graph::Model model = MakeBoardModel();
    model.Variables.push_back(MakeVariable("Title", "string", ""));
    Open(model);

    ASSERT_TRUE(Panel->EditGraphVariableFromInspector("Title", "Hello there", true));

    ASSERT_NE(Stored("Title"), nullptr);
    EXPECT_EQ(Stored("Title")->Value, "Hello there");
}

} // namespace
