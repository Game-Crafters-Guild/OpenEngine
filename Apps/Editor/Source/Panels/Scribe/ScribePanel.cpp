#include "Panels/Scribe/ScribePanel.h"

#include "AI/StateTree/StateTreeDefinition.h"
#include "AI/StateTree/StateTreeProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/AssetCreation.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Editor/Registries/AssetOpenerRegistry.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "Editor/Registries/EditorPanelRegistry.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "EditorPanelIds.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Logger/Logger.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Panels/Scribe/ScribeWorkspace.h"
#include "Panels/WebPanel.h"
#include "Platform/Shell.h"
#include "Types/StringId.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/FloatRangeField.h"
#include "UI/Controls/InspectorActionButton.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Controls/TextField.h"
#include "UI/EditorIcons.h"
#include "UI/ElementBuilder.h"
#include "UI/StyleUtil.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
using Row = ScribeOutlineRow;

constexpr const char* kNoneOption = "(none)";

// The width in logical pixels by which a text can pass its label before the label counts as cut.
constexpr float kCutTolerance = 0.5f;

// The end of a range that the row cuts at a word.
constexpr const char* kEllipsis = "\xE2\x80\xA6";

// The ids of the actions, so that a build of the fields gives the focus back to the action that had it.
constexpr const char* kAddConsiderationId = "ScribeActionAddConsideration";
constexpr const char* kRemoveConsiderationId = "ScribeActionRemoveConsideration";
constexpr const char* kAddChildStateId = "ScribeActionAddChildState";
constexpr const char* kRemoveStateId = "ScribeActionRemoveState";

// The Name field of a state: Add Child State gives it the focus.
constexpr const char* kNameFieldId = "ScribeFieldName";

constexpr const char* kAddChildStateLabel = "Add Child State";
constexpr const char* kAddChildStateTooltip =
    "Adds a state as the last child of this state, selects it and opens its name for editing.";
constexpr const char* kRemoveStateTooltip = "Removes this state and the states under it. A transition of another "
                                            "state to a removed state keeps its row and shows Refused. Undo puts "
                                            "the states back.";
constexpr const char* kRootStaysReason =
    "A program keeps its root state, so Remove State is off. Select a child state to remove it.";
constexpr const char* kRunStateReason = "This state runs another program file, and that file's states are its "
                                        "children. Add the state in that file, or under another state.";

// The shortcut catalog entry of Remove State (EditorShortcuts.cpp).
constexpr const char* kShortcutGroup = "Scribe";
constexpr const char* kRemoveStateShortcut = "Remove State";

// The fill variant of the action button (InspectorActionButton.css): Add Child State and Remove State fill the field
// column, as the fields over them do.
constexpr const char* kFillActionClass = "inspector-action-button-fill";

// The hint of the details while no row is selected, with the binding of Remove State when it has one.
std::string NoSelectionHint()
{
    return "Select a state to rename it, add a child state or remove it" +
           CatalogShortcutInParentheses(kShortcutGroup, kRemoveStateShortcut) + ".";
}

// The line after Remove State: the state that went, the count of the states under it, and that undo puts them back,
// with the binding of Undo when it has one.
std::string RemovedText(const std::string& name, uint16 removed)
{
    const std::string undo = "Undo" + ScribeDocument::UndoBindingInParentheses();
    if (removed <= 1)
        return "Removed " + name + ". " + undo + " restores it.";
    return "Removed " + name + " and " + FormatCount(removed - 1u, "state", "states") + " under it. " + undo +
           " restores them.";
}

// Adds `sentence` to `text`, after a space when `text` is not empty.
void AppendSentence(std::string& text, const std::string& sentence)
{
    text += (text.empty() ? "" : " ") + sentence;
}

// A modal goes on the window's root, so its backdrop covers the whole window; the anchor holds it when no
// manager owns the anchor.
void AddToWindowRoot(UIElement& anchor, std::unique_ptr<UIElement> modal)
{
    UIManager* manager = anchor.GetOwnerManager();
    UIElement* root = manager ? manager->GetRootElement() : nullptr;
    (root ? *root : anchor).AddChild(std::move(modal));
}

// ScribePanel.css indents the depths 0 to kDeepestIndent; a deeper row takes the deepest indent.
constexpr uint8 kDeepestIndent = 8;

// Below this panel width in logical pixels, the notice gives the count of refusals alone.
constexpr float kNarrowNoticeWidth = 480.0f;

// The class that ScribePanel.css styles for the row's kind; null for a row with no style of its own.
const char* RowKindClass(Row::Kind kind)
{
    switch (kind)
    {
    case Row::Kind::State: return "scribe-row-state";
    case Row::Kind::Group: return "scribe-row-group";
    case Row::Kind::Program:
    case Row::Kind::EnterCondition:
    case Row::Kind::Consideration:
    case Row::Kind::Task:
    case Row::Kind::Transition:
    case Row::Kind::Name: return nullptr;
    }
    return nullptr;
}

// The row as one line: its kind word, then its name.
std::string RowTitle(const Row& row)
{
    const std::string kindWord = ScribeDocument::KindWord(row);
    return kindWord.empty() ? row.Text : kindWord + " " + row.Text;
}

// The whole text of the row, for its tooltip: a narrow panel cuts the row's text with an ellipsis.
std::string RowLine(const Row& row)
{
    return row.Detail.empty() ? RowTitle(row) : RowTitle(row) + " " + row.Detail;
}

// The longest start of `detail` that ends at a word and fits in `width` logical pixels with an ellipsis after it. A
// comma at the end of the start is dropped. Empty when the first word does not fit.
std::string DetailStartThatFits(UIManager& manager, const Label& label, const std::string& detail, float width)
{
    std::string fits;
    for (size_t end = detail.find(' '); end != std::string::npos; end = detail.find(' ', end + 1))
    {
        std::string start = detail.substr(0, end);
        if (!start.empty() && start.back() == ',')
            start.pop_back();
        start += kEllipsis;
        if (manager.MeasureTextWidth(label, start) > width + kCutTolerance)
            break;
        fits = std::move(start);
    }
    return fits;
}

// The first word of `text` with an ellipsis after it; `text` when it is one word.
std::string FirstWordWithEllipsis(const std::string& text)
{
    const size_t end = text.find(' ');
    return end == std::string::npos ? text : text.substr(0, end) + kEllipsis;
}

// Fits the name and the detail of an outline row in the row's width after a layout. The detail shows whole, or cut at
// a word, or not at all when the name does not fit beside its first word; only then does the name end in an ellipsis.
// A transition to a missing state has the same name on each such row, so there the name gives its room to the trigger
// down to its first word. True when the row does not show all its text.
bool FitRowTexts(UIManager& manager, UIElement& rowElement, const Row& row)
{
    const Label* name = nullptr;
    Label* detail = nullptr;
    const UIElement* badge = nullptr;
    for (const std::unique_ptr<UIElement>& child : rowElement.GetChildren())
    {
        if (child->HasClass("scribe-row-text"))
            name = dynamic_cast<const Label*>(child.get());
        else if (child->HasClass("scribe-row-detail"))
            detail = dynamic_cast<Label*>(child.get());
        else if (child->HasClass("scribe-row-badge"))
            badge = child.get();
    }
    if (!name)
        return false;
    const LayoutInputs& layout = rowElement.GetResolvedStyle().Layout;
    // The name's left edge does not depend on the detail; the badge keeps its width at the row's right edge.
    float right = rowElement.GetLayoutX() + rowElement.GetLayoutWidth() - layout.Padding.Right;
    if (badge)
        right -= badge->GetLayoutWidth() + layout.ColumnGap;
    const float width = right - name->GetLayoutX();
    const float nameWidth = manager.MeasureTextWidth(*name, name->GetText());
    if (!detail)
        return nameWidth > width + kCutTolerance;
    const float keptNameWidth =
        row.MissingTarget ? manager.MeasureTextWidth(*name, FirstWordWithEllipsis(row.Text)) : nameWidth;
    const float detailWidth = width - keptNameWidth - layout.ColumnGap;
    const std::string shown = manager.MeasureTextWidth(*detail, row.Detail) <= detailWidth + kCutTolerance
                                  ? row.Detail
                                  : DetailStartThatFits(manager, *detail, row.Detail, detailWidth);
    if (detail->GetText() != shown)
        detail->SetText(shown);
    UIUtil::SetShown(*detail, !shown.empty());
    const float shownWidth = shown.empty() ? 0.0f : manager.MeasureTextWidth(*detail, shown) + layout.ColumnGap;
    return shown != row.Detail || nameWidth + shownWidth > width + kCutTolerance;
}

// The tooltip of an outline row, one line for each part that the row does not show: the whole row when a text is
// cut, the name in the file of an input that shows its caption, and the refusal. Empty when the row shows all.
std::string RowTooltip(bool cut, const Row& row)
{
    std::vector<std::string> lines;
    if (cut)
        lines.push_back(RowLine(row));
    if (!row.Identifier.empty() && row.Identifier != row.Text)
        lines.push_back("Name in the game's code: " + row.Identifier);
    if (!row.Reason.empty())
        lines.push_back(row.Reason);
    return Join(lines, "\n");
}


bool IsSameDocument(const std::weak_ptr<const ScribeDocument>& shown, const std::shared_ptr<ScribeDocument>& document)
{
    return !shown.owner_before(document) && !document.owner_before(shown);
}

// The options of a name field: "(none)" when `allowNone`, the registered names, and the current name when no
// one registered it, so that the field shows the name that the file holds.
std::vector<std::string> NameOptions(std::vector<std::string> registered, const std::string& current, bool allowNone)
{
    if (!current.empty() && std::find(registered.begin(), registered.end(), current) == registered.end())
        registered.push_back(current);
    if (allowNone)
        registered.insert(registered.begin(), kNoneOption);
    return registered;
}

// The names of the inputs that a file can name now; empty with no registry.
std::vector<std::string> InputNames(const AIECS::AiRegistry* registry)
{
    return registry ? registry->GetInputNames() : std::vector<std::string>{};
}

int IndexOf(const std::vector<std::string>& options, const std::string& value)
{
    const auto found = std::find(options.begin(), options.end(), value);
    return found == options.end() ? 0 : static_cast<int>(found - options.begin());
}

// The options of the Input field: each input that the game registers under its caption and unit ("Soldiers ready
// (count)"), with its name as the value, and the current name when no loaded code registers it.
std::vector<Dropdown::Option> InputOptions(const AIECS::AiRegistry* registry, const std::string& current)
{
    std::vector<Dropdown::Option> options;
    bool hasCurrent = current.empty();
    for (const AIECS::AiRegistry::NamedInput& input :
         registry ? registry->GetNamedInputs() : std::vector<AIECS::AiRegistry::NamedInput>{})
    {
        Dropdown::Option option;
        option.value = input.Name;
        option.label = input.Caption.empty() ? input.Name : input.Caption;
        if (!input.Unit.empty())
            option.label += " (" + input.Unit + ")";
        options.push_back(std::move(option));
        hasCurrent = hasCurrent || input.Name == current;
    }
    if (!hasCurrent)
        options.push_back({current, current});
    return options;
}

int IndexOfValue(const std::vector<Dropdown::Option>& options, const std::string& value)
{
    const auto found = std::find_if(options.begin(), options.end(),
                                    [&value](const Dropdown::Option& option) { return option.value == value; });
    return found == options.end() ? 0 : static_cast<int>(found - options.begin());
}

// Gives a row outside an Inspector section the Inspector's single-line label and field columns (theme/inspector.css).
void ApplyInspectorColumnClasses(UIElement* row)
{
    if (!row)
        return;
    row->AddClass("inspector-column-row");
    for (const std::unique_ptr<UIElement>& child : row->GetChildren())
    {
        if (child->HasClass("inspector-label-cell"))
            child->AddClass("inspector-column-label-cell");
        else if (child->HasClass("inspector-field"))
            child->AddClass("inspector-column-field");
    }
}

// An inspector field row: the label cell and the field cell that every inspector row has. `id` names the field, so
// that a build of the fields gives the focus back to the field that had it; null for a field that takes no focus.
// `tooltip` goes on the label; null for none.
void AddFieldRow(UIElement& details, const char* id, const char* label, std::unique_ptr<UIElement> field,
                 const char* tooltip = nullptr)
{
    if (id)
        field->SetId(id);
    UIElement* row = InspectorUI::AddRow(&details);
    InspectorUI::AddLabel(row, label, tooltip);
    InspectorUI::AddFieldContainer(row)->AddChild(std::move(field));
    ApplyInspectorColumnClasses(row);
}

// An inspector action row: the action in the field column under an empty label, as the Inspector's lists add an
// item. `id` names the action, so that a build of the fields gives the focus back to it. Returns the field column.
UIElement* AddActionRow(UIElement& details, const char* id, std::unique_ptr<UIElement> action)
{
    action->SetId(id);
    UIElement* column = InspectorUI::AddActionRow(&details, "scribe-action-row");
    if (!column)
        return nullptr;
    ApplyInspectorColumnClasses(column->GetParent());
    column->AddChild(std::move(action));
    return column;
}

// An action that is off, in its own action row: its tooltip and a line under it give `reason`, with the fix.
void AddOffActionRow(UIElement& details, const char* id, std::unique_ptr<Button> action, const std::string& reason)
{
    action->SetEnabled(false);
    action->SetTooltip(reason);
    UIElement* column = AddActionRow(details, id, std::move(action));
    InspectorUI::AddTextBlock(column, reason, "inspector-field-caption");
}

// Why Add Child State is off on a state at the deepest level that the file holds.
std::string DeepestStateReason()
{
    return "A program can be " + std::to_string(AI::StateTreeProgram::kMaxDepth) +
           " levels deep, so this state cannot have a child. Add the state under a state higher in the outline.";
}

// The stable id of the state that the selection goes to when `state` is removed: its next sibling, else the sibling
// before it, else its parent.
uint32 NeighborAfterRemoval(const AI::StateTreeDefinition& definition, uint16 state)
{
    const uint32 parent = definition.States[state].ParentId;
    uint32 neighbor = parent;
    for (uint16 index = 0; index < definition.States.size(); ++index)
    {
        if (index == state || definition.States[index].ParentId != parent)
            continue;
        if (index > state)
            return definition.States[index].Id;
        neighbor = definition.States[index].Id;
    }
    return neighbor;
}

std::unique_ptr<Label> TextLabel(const char* className, std::string text)
{
    return UI::Element<Label>().Class(className).Set(&Label::SetText, std::move(text)).Build();
}

// The class in ScribePanel.css of the name of a transition to a missing state: the warning tone.
constexpr const char* kMissingTargetClass = "scribe-row-missing";
// The class in ScribePanel.css of the name of a selected row: the bright tone.
constexpr const char* kSelectedTextClass = "scribe-row-text-selected";

// The label of the row's name in the outline. A missing target keeps the warning tone when its row is selected.
std::unique_ptr<Label> RowNameLabel(const Row& row, bool selected)
{
    std::unique_ptr<Label> label = TextLabel("scribe-row-text", row.Text);
    if (row.MissingTarget)
        label->AddClass(kMissingTargetClass);
    else if (selected)
        label->AddClass(kSelectedTextClass);
    return label;
}

// The class in ScribePanel.css of a detail that keeps its width: the name beside it takes the cut.
constexpr const char* kKeptDetailClass = "scribe-row-detail-kept";

// The label of the row's detail in the outline. On a transition to a missing state the detail keeps the width that
// FitRowTexts gives it, and the name takes the cut.
std::unique_ptr<Label> RowDetailLabel(const Row& row)
{
    std::unique_ptr<Label> label = TextLabel("scribe-row-detail", row.Detail);
    if (row.MissingTarget)
        label->AddClass(kKeptDetailClass);
    return label;
}

// Shows `text` in `label`, and hides the label when `text` is empty.
void ShowText(Label& label, const std::string& text)
{
    label.SetText(text);
    UIUtil::SetShown(label, !text.empty());
}

bool IsStateTreeExtension(std::string_view lowercaseExtension)
{
    return GetAssetTypeFromExtension(std::string(lowercaseExtension)) == AssetType::AiStateTree;
}

// The refused rows of the outline, and the names that no module registers, as a list of the kinds and then the
// names in the same order ("1 condition, 1 event and 1 task are not registered: SeesEnemy, Alarm, Walk").
struct RefusalSummary
{
    // The refused rows, one for each badge, the rows of the Events and Inputs groups too.
    size_t Rows = 0;
    // The refused rows whose cause is a name that no module registers.
    size_t NamedRows = 0;
    std::string Names;
    // The refusal of the first refused row whose cause is not an unregistered name.
    std::string FirstOther;
};

RefusalSummary SummarizeRefusals(const std::vector<ScribeOutlineRow>& rows)
{
    static constexpr const char* kKinds[] = {"input", "condition", "event", "task"};
    std::vector<std::string> names[std::size(kKinds)];
    RefusalSummary summary;
    for (const ScribeOutlineRow& row : rows)
    {
        if (row.Refusal.empty())
            continue;
        ++summary.Rows;
        if (!row.UnregisteredKind)
        {
            if (summary.FirstOther.empty())
                summary.FirstOther = row.Refusal;
            continue;
        }
        ++summary.NamedRows;
        for (size_t kind = 0; kind < std::size(kKinds); ++kind)
            if (std::string_view(row.UnregisteredKind) == kKinds[kind] &&
                std::find(names[kind].begin(), names[kind].end(), row.UnregisteredName) == names[kind].end())
                names[kind].push_back(row.UnregisteredName);
    }
    std::vector<std::string> counts;
    std::vector<std::string> ordered;
    for (size_t kind = 0; kind < std::size(kKinds); ++kind)
    {
        if (names[kind].empty())
            continue;
        counts.push_back(FormatCount(names[kind].size(), kKinds[kind], std::string(kKinds[kind]) + "s"));
        ordered.insert(ordered.end(), names[kind].begin(), names[kind].end());
    }
    if (ordered.empty())
        return summary;
    summary.Names = Join(counts, ", ", " and ") + (ordered.size() == 1 ? " is" : " are") + " not registered: " +
                    Join(ordered, ", ");
    return summary;
}

// The menu path that the empty state names. U+00A0 between its words keeps the path on one line.
// The literal is split after "\xA0" because "A" is a hex digit.
constexpr const char* kCreateMenuPath = "Create\xC2\xA0>\xC2\xA0" "AI\xC2\xA0Program";

// The heading and the actions of the start notice ScribeStartNotice in ScribePanel.uxml. The layout gives its text.
constexpr const char* kStartTitle = "This program has only its root state";
constexpr const char* kStartAddTooltip = "Adds a state under the root, selects it and opens its name for editing.";
constexpr const char* kStartGuideLabel = "Open Docs in Browser";
constexpr const char* kStartGuideTooltip = "Opens the documentation page \"AI state trees\" in your web browser. Its "
                                           "example shows a program file with states, tasks and transitions.";
// The root is the first state: the states are depth first.
constexpr uint16 kRootState = 0;

// The heading "An example" of docs/ai/ai-state-trees.mdx, under WebPanel::kHelpDocsURL. A new name of that heading
// breaks this link.
constexpr const char* kStateTreeGuidePage = "ai/ai-state-trees/#an-example";

// True when the program holds only its root state, as a new program does.
bool HoldsOnlyTheRoot(const ScribeDocument* document)
{
    return document && document->GetSource().Definition.States.size() == 1;
}

void OpenStateTreeGuide()
{
    const std::string url = std::string(WebPanel::kHelpDocsURL) + kStateTreeGuidePage;
    if (!Platform::OpenUrl(url))
        Logger::Log::Error("Scribe: could not open {} in a web browser. Open the address in a browser.", url);
}

bool OpenInScribe(ScribeWorkspace& workspace, const std::filesystem::path& path)
{
    workspace.Open(path);
    EditorPanelRegistry::Get().OpenPanel(kScribePanelId);
    return true;
}

// The place of Create > AI Program in the folder menu: directly under Navigation Grid (-1077).
constexpr int32_t kCreateAiProgramPriority = -1076;

// The stable id and the name of the root state of a new AI program.
constexpr uint32 kNewAiProgramRootId = 1;
constexpr const char* kNewAiProgramRootName = "Root";

AIECS::AiStateTreeSource MakeNewAiProgram()
{
    AI::StateTreeDefinition::State root;
    root.Id = kNewAiProgramRootId;
    AIECS::AiStateTreeSource program;
    program.Definition.States.push_back(std::move(root));
    program.States.push_back({kNewAiProgramRootName, {}});
    return program;
}

// Writes NewAIProgram.scribe in `folder` as one undo step: one root state with no tasks and no children, written by
// the format's writer. A failed create logs its cause.
EditorMenuItemOutcome CreateAiProgramInFolder(const std::filesystem::path& folder, UndoRedoService* undo)
{
    std::string text;
    std::string error;
    if (!AIECS::WriteAiStateTree(MakeNewAiProgram(), text, error))
    {
        Logger::Log::Error("Create AI Program: the writer refused the new program: {}", error);
        return EditorMenuItemOutcome::CreateFailed();
    }
    return EditorMenuItemOutcome::Created(
        CreateAssetFile(folder, "NewAIProgram", ".scribe", [&text](const std::string&) { return text; },
                        "Create AI Program", undo, EngineCore::GetInstance().TryGetAssetManager())
            .path);
}
} // namespace

void ScribePanel::Register(UndoRedoService* undo)
{
    const std::shared_ptr<ScribeWorkspace> workspace =
        std::make_shared<ScribeWorkspace>(undo, &AIECS::AiRegistry::Get());

    EditorPanelDescriptor panel;
    panel.PanelId = kScribePanelId;
    panel.Title = "Scribe";
    panel.TabIconClass = "dock-scribe-icon";
    // A program's outline is tall, so the panel docks in the Inspector's column.
    panel.DefaultDockAnchorPanelId = EditorPanelIds::Inspector;
    panel.Factory = [workspace]() -> std::unique_ptr<UIElement> { return std::make_unique<ScribePanel>(workspace); };
    EditorPanelRegistry::Get().RegisterPanel(std::move(panel));

    AssetOpenerRegistry::Get().Register(
        {"aiStateTree", &IsStateTreeExtension,
         [workspace](const std::filesystem::path& path) { return OpenInScribe(*workspace, path); }});

    EditorMenuRegistry::Get().RegisterDirectoryMenuItem(
        {"Create/AI Program", kCreateAiProgramPriority, EditorIcons::kPerson,
         [undo](const std::filesystem::path& folder) { return CreateAiProgramInFolder(folder, undo); }});
}

ScribePanel::ScribePanel(std::shared_ptr<ScribeWorkspace> workspace)
    : AssetBoundDockPanel("Scribe", std::string(kAssetSourceAliasEditor), "UI/panels/Scribe/ScribePanel.uxml", {}),
      m_Workspace(std::move(workspace))
{
    AddClass("scribe-panel");
    RequestSubtreeStyleAssetPath("UI/panels/Scribe/ScribePanel.css");
    RegisterEventHandler(kEventKeyDown, [this](UIEvent& event) { OnOutlineKey(event); });
}

ScribePanel::~ScribePanel()
{
    if (UIManager* manager = m_RefreshManager.Get(); manager && m_RefreshToken != 0)
        manager->UnregisterPeriodicRefresh(m_RefreshToken);
    // The modals live on the window's root, which can outlive the panel: they close and their actions drop
    // this panel. The tree is not changed here, because the root can be in its own teardown.
    if (ConfirmActionModal* saveConfirm = m_SaveConfirm.Get())
    {
        saveConfirm->Hide();
        saveConfirm->SetOnConfirm({});
        saveConfirm->SetOnCancel({});
    }
    if (SaveSceneChangesModal* openConfirm = m_OpenConfirm.Get())
    {
        openConfirm->Hide();
        openConfirm->SetOnSave({});
        openConfirm->SetOnDontSave({});
        openConfirm->SetOnCancel({});
    }
}

const std::shared_ptr<ScribeDocument>& ScribePanel::GetDocument() const
{
    return m_Workspace->GetDocument();
}

void ScribePanel::OnOwnerManagerChanged(UIManager* owner)
{
    AssetBoundDockPanel::OnOwnerManagerChanged(owner);
    if (UIManager* previous = m_RefreshManager.Get(); previous && m_RefreshToken != 0)
        previous->UnregisterPeriodicRefresh(m_RefreshToken);
    m_RefreshToken = 0;
    m_RefreshManager = UIManagerRef(owner);
    if (owner)
        m_RefreshToken = owner->RegisterPeriodicRefresh([this]() { Refresh(); });
}

void ScribePanel::OnPostLayout()
{
    AssetBoundDockPanel::OnPostLayout();
    if (const bool narrow = GetLayoutWidth() < kNarrowNoticeWidth; narrow != m_NarrowNotice)
    {
        m_NarrowNotice = narrow;
        RequestBuild();
    }
    if (m_RevealSelectedRow)
        RevealSelectedRow();
    UpdateRowTexts();
}

void ScribePanel::UpdateRowTexts()
{
    UIManager* manager = GetOwnerManager();
    UIElement* content = m_OutlineContent.Get();
    if (!manager || !content)
        return;
    const float width = content->GetLayoutWidth();
    if (!m_RowTextsStale && width == m_RowTextsWidth)
        return;
    m_RowTextsStale = false;
    m_RowTextsWidth = width;
    const std::vector<std::unique_ptr<UIElement>>& elements = content->GetChildren();
    for (size_t index = 0; index < elements.size() && index < m_Rows.size(); ++index)
    {
        const bool cut = FitRowTexts(*manager, *elements[index], m_Rows[index]);
        elements[index]->SetTooltip(RowTooltip(cut, m_Rows[index]));
    }
}

// Scrolls the outline the least distance that shows the whole selected row. Runs after a layout, because a
// build replaces the rows and their positions are known only then.
void ScribePanel::RevealSelectedRow()
{
    m_RevealSelectedRow = false;
    ScrollView* scroll = m_OutlineScroll.Get();
    const UIElement* content = m_OutlineContent.Get();
    const UIElement* row = m_SelectedRow.Get();
    if (!scroll || !content || !row)
        return;
    const float rowTop = row->GetLayoutY() - content->GetLayoutY();
    const float rowBottom = rowTop + row->GetLayoutHeight();
    const float viewTop = scroll->GetScrollY();
    const float viewHeight = scroll->GetViewportHeight();
    if (rowTop < viewTop)
        scroll->SetScrollY(rowTop);
    else if (rowBottom > viewTop + viewHeight)
        scroll->SetScrollY(rowBottom - viewHeight);
}

void ScribePanel::OnLayoutBound()
{
    BindElements();
}

void ScribePanel::OnLayoutReconciled()
{
    BindElements();
}

void ScribePanel::BindElements()
{
    m_FileName = FindById<Label>("ScribeFileName"_sid);
    m_DirtyMark = FindById<Label>("ScribeDirtyMark"_sid);
    m_SaveButton = FindById<Button>("ScribeSave"_sid);
    m_Empty = FindById<Label>("ScribeEmpty"_sid);
    m_Notice = FindById<Label>("ScribeNotice"_sid);
    m_Start = FindById<EditorUI::InspectorNotice>("ScribeStartNotice"_sid);
    m_Removed = FindById<EditorUI::InspectorNotice>("ScribeRemovedNotice"_sid);
    m_OutlineScroll = FindById<ScrollView>("ScribeOutline"_sid);
    m_Details = FindById<UIElement>("ScribeDetails"_sid);
    m_DetailsFields = FindById<UIElement>("ScribeDetailsFields"_sid);
    m_Heading = FindById<UIElement>("ScribeHeading"_sid);
    m_HeadingHolder = FindById<Label>("ScribeHeadingHolder"_sid);
    m_HeadingKind = FindById<Label>("ScribeHeadingKind"_sid);
    m_HeadingName = FindById<Label>("ScribeHeadingName"_sid);
    m_OutlineContent = {};
    // The outline takes the focus when a row is pressed, so that Delete removes the selected state.
    if (ScrollView* outline = m_OutlineScroll.Get())
        outline->SetFocusable(true);
    if (Button* save = m_SaveButton.Get())
        save->SetOnClick([this](UIEvent&) { SaveDocument(AfterSave::Stay); });
    if (EditorUI::InspectorNotice* start = m_Start.Get())
    {
        start->SetTitle(kStartTitle);
        start->SetAction(kAddChildStateLabel, kStartAddTooltip, [this]() { AddChildState(kRootState); });
        start->SetSecondAction(kStartGuideLabel, kStartGuideTooltip, &OpenStateTreeGuide);
    }
    else
    {
        Logger::Log::Error("Scribe: ScribePanel.uxml has no InspectorNotice 'ScribeStartNotice', so the panel cannot "
                           "show the start notice of a new program.");
    }
    m_NeedsBuild = true;
    Refresh();
}

void ScribePanel::Refresh()
{
    if (!m_Workspace->GetPendingOpen().empty())
        ConfirmPendingOpen();
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    // A build removes the field that the user drags, so a change of the names waits for the drag end.
    if (document && document->IsPreviewing())
        return;
    if (const AIECS::AiRegistry* names = m_Workspace->GetNames(); names && names->GetVersion() != m_ShownNamesVersion)
    {
        m_ShownNamesVersion = names->GetVersion();
        if (document)
            document->CheckNames();
    }
    const uint64 version = document ? document->GetVersion() : 0;
    const std::filesystem::path path = document ? document->GetPath() : std::filesystem::path();
    const bool sameDocument = IsSameDocument(m_ShownDocument, document);
    if (!m_NeedsBuild && sameDocument && version == m_ShownVersion && path == m_ShownPath)
        return;
    if (!sameDocument)
    {
        m_Selected = {};
        m_SaveError.clear();
        m_RemovedText.clear();
    }
    m_ShownDocument = document;
    m_ShownVersion = version;
    m_ShownPath = path;
    m_NeedsBuild = false;
    Build();
}

void ScribePanel::RequestBuild()
{
    m_NeedsBuild = true;
    // A row or a field asks from its own event handler: the rebuild that removes it runs after the handler.
    PostSafeAction([this]() { Refresh(); });
}

std::string ScribePanel::NoticeText(bool narrow) const
{
    const ScribeDocument* document = GetDocument().get();
    std::string text;
    if (const std::string& openError = m_Workspace->GetOpenError(); document && !openError.empty())
        AppendSentence(text, "The file did not open: " + openError);
    if (!m_SaveError.empty())
        AppendSentence(text, "The program was not saved: " + m_SaveError);
    if (!document || document->GetRefusals().empty())
        return text;
    const RefusalSummary summary = SummarizeRefusals(m_Rows);
    if (narrow)
    {
        AppendSentence(text, "Refused: " + FormatCount(summary.Rows, "row needs", "rows need") +
                                 " a fix. Select a row marked Refused to see its fix.");
        return text;
    }
    if (summary.Rows == 1 && summary.NamedRows == 0)
    {
        AppendSentence(text, "The program is refused: " + summary.FirstOther);
        return text;
    }
    if (summary.NamedRows > 0)
        AppendSentence(text, summary.Names + ".");
    if (const size_t others = summary.Rows - summary.NamedRows; others > 0)
        AppendSentence(text, FormatCount(others, summary.NamedRows > 0 ? "other row needs" : "row needs",
                                         summary.NamedRows > 0 ? "other rows need" : "rows need") +
                                 " a fix.");
    AppendSentence(text, "Select a row marked Refused to see its fix.");
    return text;
}

void ScribePanel::Build()
{
    const ScribeDocument* document = GetDocument().get();
    FollowSelectedState();
    m_Rows = document ? document->BuildOutline() : std::vector<ScribeOutlineRow>{};

    if (Label* name = m_FileName.Get())
        name->SetText(document ? document->GetPath().filename().string() : std::string("No program open"));
    if (Label* dirty = m_DirtyMark.Get())
        UIUtil::SetShown(*dirty, document && document->IsDirty());
    if (Button* save = m_SaveButton.Get())
        save->SetEnabled(document && document->IsDirty());
    if (Label* empty = m_Empty.Get())
    {
        const std::string& openError = m_Workspace->GetOpenError();
        empty->SetText(openError.empty() ? std::string("This panel edits AI programs (.scribe files). To make one, "
                                                       "right-click a folder in the Assets panel and choose ") +
                                               kCreateMenuPath + ". Double-click a program to open it here."
                                         : "The program did not open: " + openError);
        UIUtil::SetShown(*empty, !document);
    }
    ShowNotice();
    if (EditorUI::InspectorNotice* removed = m_Removed.Get())
    {
        if (!document || document->GetVersion() != m_RemovedVersion)
            m_RemovedText.clear();
        removed->SetText(m_RemovedText);
        UIUtil::SetShown(*removed, !m_RemovedText.empty());
    }
    if (EditorUI::InspectorNotice* start = m_Start.Get())
        UIUtil::SetShown(*start, HoldsOnlyTheRoot(document));
    ScrollView* scroll = m_OutlineScroll.Get();
    if (scroll)
        UIUtil::SetShown(*scroll, document != nullptr);
    const bool showsDetails = ShowsDetails(document);
    if (UIElement* details = m_Details.Get())
        UIUtil::SetShown(*details, showsDetails);

    if (scroll && !m_OutlineContent.Get())
    {
        std::unique_ptr<UIElement> content = UI::Element<UIElement>().Class("scribe-outline-content").Build();
        m_OutlineContent = UIElement::MakeWeakRef(content.get());
        scroll->AddContent(std::move(content));
    }
    if (UIElement* content = m_OutlineContent.Get())
        BuildOutline(*content);
    if (UIElement* details = m_DetailsFields.Get())
    {
        if (!showsDetails)
        {
            details->RemoveAllChildren();
            ShowHeading(nullptr);
            return;
        }
        // The build replaces the fields; the field or the action that had the focus, as after Enter or Tab, gets it
        // back. After Add Child State, the new state's Name field gets it. A text field selects its whole value, as
        // Enter on an unchanged value does.
        UIManager* manager = GetOwnerManager();
        std::string focused = manager ? manager->GetFocusedElementId() : std::string();
        if (!focused.empty() && !details->FindById(HashStringId(focused)))
            focused.clear();
        if (std::exchange(m_FocusNewStateName, false) && manager)
            focused = kNameFieldId;
        BuildDetails(*details);
        if (UIElement* restored = focused.empty() ? nullptr : details->FindById(HashStringId(focused)))
        {
            manager->SetFocusById(focused);
            if (TextField* text = dynamic_cast<TextField*>(restored))
                text->SelectAll();
        }
    }
}

void ScribePanel::BuildOutline(UIElement& content)
{
    content.RemoveAllChildren();
    m_SelectedRow = {};
    m_RowTextsStale = true;
    for (const ScribeOutlineRow& row : m_Rows)
    {
        const RowKey key{row.RowKind, row.State, row.Item};
        std::unique_ptr<UIElement> element =
            UI::Element<UIElement>()
                .Class("scribe-row", "scribe-depth-" + std::to_string(std::min(row.Depth, kDeepestIndent)))
                .On(kEventMouseDown,
                    [this, key](UIEvent&)
                    {
                        Select(key);
                        FocusOutline();
                    })
                .Build();
        if (const char* kindClass = RowKindClass(row.RowKind))
            element->AddClass(kindClass);
        if (const char* kindWord = ScribeDocument::KindWord(row); kindWord[0] != '\0')
            element->AddChild(TextLabel("scribe-row-kind", kindWord));
        const bool selected = IsSelected(row);
        element->AddChild(RowNameLabel(row, selected));
        if (!row.Detail.empty())
            element->AddChild(RowDetailLabel(row));
        if (selected)
        {
            element->AddClass("scribe-row-selected");
            m_SelectedRow = MakeWeakRef(element.get());
            m_RevealSelectedRow = true;
        }
        if (!row.Refusal.empty())
        {
            std::unique_ptr<Label> badge = TextLabel("inspector-section-header-badge", "Refused");
            badge->AddClass("inspector-section-header-badge-error");
            badge->AddClass("scribe-row-badge");
            badge->SetTooltip(row.Refusal);
            element->AddChild(std::move(badge));
        }
        content.AddChild(std::move(element));
    }
}

void ScribePanel::BuildDetails(UIElement& details)
{
    details.RemoveAllChildren();
    const auto selected = std::find_if(m_Rows.begin(), m_Rows.end(),
                                       [this](const ScribeOutlineRow& row) { return IsSelected(row); });
    if (selected == m_Rows.end())
    {
        ShowHeading(nullptr);
        details.AddChild(TextLabel("scribe-details-hint", NoSelectionHint()));
        return;
    }
    ShowHeading(&*selected);
    // The heading names the row, so the notice gives the refusal without the row's path.
    if (!selected->Reason.empty())
        details.AddChild(std::make_unique<EditorUI::InspectorNotice>(selected->Reason,
                                                                     EditorUI::InspectorNotice::Kind::Error));
    switch (selected->RowKind)
    {
    case ScribeOutlineRow::Kind::State:
    case ScribeOutlineRow::Kind::EnterCondition:
        AddStateFields(details, selected->State);
        AddOptionFields(details, selected->State);
        AddUtilityFields(details, selected->State);
        break;
    case ScribeOutlineRow::Kind::Consideration:
        AddConsiderationFields(details, selected->State, selected->Item);
        break;
    case ScribeOutlineRow::Kind::Transition: AddTransitionEventField(details, *selected); break;
    case ScribeOutlineRow::Kind::Task: details.AddChild(TextLabel("scribe-details-hint", RowTitle(*selected))); break;
    // The heading names the row and the notice gives its refusal; the row has no field.
    case ScribeOutlineRow::Kind::Program:
    case ScribeOutlineRow::Kind::Group:
    case ScribeOutlineRow::Kind::Name: break;
    }
}

void ScribePanel::ShowHeading(const ScribeOutlineRow* row)
{
    UIElement* heading = m_Heading.Get();
    Label* holder = m_HeadingHolder.Get();
    Label* kind = m_HeadingKind.Get();
    Label* name = m_HeadingName.Get();
    if (!heading || !holder || !kind || !name)
        return;
    UIUtil::SetShown(*heading, row != nullptr);
    if (!row)
        return;
    // The row's path ends with its title, so the words before the title name the state that holds the row.
    const std::string path = GetDocument()->GetRowPath(*row);
    const std::string title = RowTitle(*row);
    ShowText(*holder, path.size() > title.size() ? path.substr(0, path.size() - title.size() - 1) : std::string());
    ShowText(*kind, ScribeDocument::KindWord(*row));
    name->SetText(row->Text);
    UIUtil::SetClassPresent(*name, kMissingTargetClass, row->MissingTarget);
}

void ScribePanel::AddStateFields(UIElement& details, uint16 state)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    const AIECS::AiStateTreeSource& source = document->GetSource();
    std::weak_ptr<ScribeDocument> weak = document;

    auto name = std::make_unique<TextField>();
    name->SetValue(source.States[state].Name);
    TextField* nameField = name.get();
    nameField->SetOnCommit([weak, nameField, state]() {
        if (const std::shared_ptr<ScribeDocument> edited = weak.lock())
            edited->RenameState(state, nameField->GetValue());
    });
    AddFieldRow(details, kNameFieldId, "Name", std::move(name));

    const uint16 condition = source.Definition.States[state].EnterCondition;
    const std::string current = condition < source.ConditionNames.size() ? source.ConditionNames[condition] : "";
    const AIECS::AiRegistry* names = m_Workspace->GetNames();
    const std::vector<std::string> options =
        NameOptions(names ? names->GetConditionNames() : std::vector<std::string>{}, current, true);
    auto enterIf = std::make_unique<Dropdown>();
    enterIf->SetOptionsFromLabels(options, current.empty() ? 0 : IndexOf(options, current));
    enterIf->SetTooltip("The parent's policy chooses this state only when the condition is true. The list holds the "
                        "conditions that the game registers.");
    enterIf->SetOnValueChanged([weak, state](const std::string& value) {
        if (const std::shared_ptr<ScribeDocument> edited = weak.lock())
            edited->SetEnterCondition(state, value == kNoneOption ? std::string_view() : std::string_view(value));
    });
    AddFieldRow(details, "ScribeFieldEnterIf", "Enter if", std::move(enterIf));
    // The actions come before the fields that only some states have, so Add Child State is at the same place on each
    // state. A second click there after an add adds a child of the new state.
    AddStateActions(details, state);
}

void ScribePanel::AddStateActions(UIElement& details, uint16 state)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    auto add = std::make_unique<EditorUI::InspectorActionButton>(kAddChildStateLabel, "inspector-action-add");
    add->AddClass(kFillActionClass);
    if (document->CanAddChildState(state))
    {
        add->SetTooltip(kAddChildStateTooltip);
        add->SetOnClick([this, state](UIEvent&) { AddChildState(state); });
        AddActionRow(details, kAddChildStateId, std::move(add));
    }
    else
    {
        const std::vector<AIECS::AiStateTreeSource::StateText>& texts = document->GetSource().States;
        const bool runsProgram = state < texts.size() && !texts[state].Program.IsNull();
        AddOffActionRow(details, kAddChildStateId, std::move(add), runsProgram ? kRunStateReason : DeepestStateReason());
    }

    auto remove = std::make_unique<EditorUI::InspectorActionButton>("Remove State", "inspector-action-remove");
    remove->AddClass(kFillActionClass);
    if (document->GetSource().Definition.States[state].ParentId == AI::StateTreeDefinition::kNoParent)
    {
        AddOffActionRow(details, kRemoveStateId, std::move(remove), kRootStaysReason);
        return;
    }
    remove->SetTooltip(kRemoveStateTooltip);
    remove->SetOnClick([this, state](UIEvent&) { RemoveState(state); });
    AddActionRow(details, kRemoveStateId, std::move(remove));
}

void ScribePanel::AddChildState(uint16 parent)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    if (!document)
        return;
    const uint16 added = document->AddChildState(parent);
    if (added == Row::kNoState)
        return;
    m_FocusNewStateName = true;
    Select({Row::Kind::State, added, 0});
}

void ScribePanel::RemoveState(uint16 state)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    if (!document || state >= document->GetSource().Definition.States.size())
        return;
    const uint32 neighbor = NeighborAfterRemoval(document->GetSource().Definition, state);
    const std::string name = AIECS::StateTitle(document->GetSource(), state);
    const uint16 removed = document->RemoveState(state);
    if (removed == 0)
        return;
    Select({Row::Kind::State, document->FindState(neighbor), 0});
    m_RemovedText = RemovedText(name, removed);
    m_RemovedVersion = document->GetVersion();
    // The outline keeps the focus, so that Delete removes the next state and the build gives the focus to no action.
    FocusOutline();
}

void ScribePanel::OnOutlineKey(UIEvent& event)
{
    // A key typed into a field of the details belongs to the field.
    if (event.Target != m_OutlineScroll.Get() || m_Selected.RowKind != Row::Kind::State ||
        m_Selected.State == Row::kNoState ||
        !MatchesCatalogShortcut(kShortcutGroup, kRemoveStateShortcut, event.Key, event.Mods))
        return;
    // An undo can move the state before the next build, so the stable id gives its index now.
    const ScribeDocument* document = GetDocument().get();
    const uint16 state = document ? document->FindState(m_Selected.StateId) : Row::kNoState;
    if (state == Row::kNoState)
        return;
    RemoveState(state);
    event.Stop();
}

void ScribePanel::FocusOutline()
{
    UIManager* manager = GetOwnerManager();
    ScrollView* outline = m_OutlineScroll.Get();
    if (manager && outline)
        manager->FocusElement(outline);
}

void ScribePanel::FollowSelectedState()
{
    const ScribeDocument* document = GetDocument().get();
    if (!document || m_Selected.State == Row::kNoState)
        return;
    const uint16 state = document->FindState(m_Selected.StateId);
    if (state == Row::kNoState)
        m_Selected = {};
    else
        m_Selected.State = state;
}

std::unique_ptr<FloatField> ScribePanel::MakeFloatEdit(float value, float minimum, FloatEdit edit)
{
    auto field = std::make_unique<FloatField>();
    field->EnableDragToChange();
    field->SetValueRange(minimum, std::numeric_limits<float>::max());
    field->SetValue(value);
    std::weak_ptr<ScribeDocument> weak = GetDocument();
    field->SetOnValueChanging([this, weak, edit](const float& changing) {
        if (const std::shared_ptr<ScribeDocument> document = weak.lock())
        {
            edit(*document, changing, ScribeDocument::Phase::Preview);
            ShowPreview();
        }
    });
    field->SetOnValueChanged([weak, edit](const float& changed) {
        if (const std::shared_ptr<ScribeDocument> document = weak.lock())
            edit(*document, changed, ScribeDocument::Phase::Commit);
    });
    return field;
}

std::unique_ptr<EditorUI::FloatRangeField> ScribePanel::MakeRangeEdit(float first, float second, RangeEdit edit)
{
    auto range = std::make_unique<EditorUI::FloatRangeField>();
    range->SetRange(first, second);
    if (FloatField* firstField = range->GetFirstField())
        firstField->SetId("ScribeFieldRangeFirst");
    if (FloatField* secondField = range->GetSecondField())
        secondField->SetId("ScribeFieldRangeSecond");
    std::weak_ptr<ScribeDocument> weak = GetDocument();
    range->SetOnRangeChanging([this, weak, edit](float changingFirst, float changingSecond) {
        if (const std::shared_ptr<ScribeDocument> document = weak.lock())
        {
            edit(*document, changingFirst, changingSecond, ScribeDocument::Phase::Preview);
            ShowPreview();
        }
    });
    range->SetOnRangeChanged([weak, edit](float changedFirst, float changedSecond) {
        if (const std::shared_ptr<ScribeDocument> document = weak.lock())
            edit(*document, changedFirst, changedSecond, ScribeDocument::Phase::Commit);
    });
    return range;
}

void ScribePanel::ShowPreview()
{
    const ScribeDocument* document = GetDocument().get();
    if (!document)
        return;
    m_ShownVersion = document->GetVersion();
    m_Rows = document->BuildOutline();
    if (UIElement* content = m_OutlineContent.Get())
        BuildOutline(*content);
    if (Label* dirty = m_DirtyMark.Get())
        UIUtil::SetShown(*dirty, document->IsDirty());
    if (Button* save = m_SaveButton.Get())
        save->SetEnabled(document->IsDirty());
    ShowNotice();
}

void ScribePanel::ShowNotice()
{
    Label* notice = m_Notice.Get();
    if (!notice)
        return;
    const std::string text = NoticeText(m_NarrowNotice);
    notice->SetText(text);
    UIUtil::SetShown(*notice, !text.empty());
    // A narrow notice gives the count alone; its tooltip gives the causes.
    notice->SetTooltip(m_NarrowNotice ? NoticeText(false) : std::string());
}

void ScribePanel::AddOptionFields(UIElement& details, uint16 state)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    uint16 utility = Row::kNoState;
    const AI::OptionSet::Option* option = document->FindOption(state, utility);
    if (!option)
        return;
    std::weak_ptr<ScribeDocument> weak = document;

    AddFieldRow(details, "ScribeFieldWeight", "Weight",
                MakeFloatEdit(option->Weight, 0.0f,
                              [state](ScribeDocument& edited, float32 value, ScribeDocument::Phase phase)
                              { edited.SetOptionWeight(state, value, phase); }),
                "The option's score is its weight times the product of the scores of its considerations. "
                "0 turns the option off.");

    auto rank = std::make_unique<IntField>();
    rank->SetRange(0, std::numeric_limits<uint8>::max());
    rank->SetValue(option->Rank);
    rank->SetOnValueChanged([weak, state](const int& value) {
        if (const std::shared_ptr<ScribeDocument> edited = weak.lock())
            edited->SetOptionRank(state, static_cast<uint8>(value));
    });
    AddFieldRow(details, "ScribeFieldRank", "Rank", std::move(rank),
                "The highest rank that has an option with a score above 0 wins; the score decides inside that rank.");

    AddConsiderationAction(details, state);
}

void ScribePanel::AddConsiderationAction(UIElement& details, uint16 state)
{
    auto add = std::make_unique<EditorUI::InspectorActionButton>("Add Consideration", "inspector-action-add");
    const std::vector<std::string> inputs = InputNames(m_Workspace->GetNames());
    if (inputs.empty())
    {
        AddOffActionRow(details, kAddConsiderationId, std::move(add),
                        "The game registers no AI input, so Add Consideration is off. Register an input in the game's "
                        "code with " +
                            std::string(AIECS::RegistrationMacro("input")) + ".");
        return;
    }
    add->SetTooltip("Adds a consideration and selects it. Choose its input in Input.");
    const std::string input = inputs.front();
    add->SetOnClick([this, state, input](UIEvent&) { AddConsideration(state, input); });
    AddActionRow(details, kAddConsiderationId, std::move(add));
}

void ScribePanel::AddConsideration(uint16 state, const std::string& input)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    if (!document)
        return;
    uint16 utility = Row::kNoState;
    const AI::OptionSet::Option* option = document->FindOption(state, utility);
    if (!option)
        return;
    const uint16 added = option->ConsiderationCount;
    document->AddConsideration(state, input);
    option = document->FindOption(state, utility);
    if (option && option->ConsiderationCount > added)
        Select({Row::Kind::Consideration, state, added});
}

void ScribePanel::AddUtilityFields(UIElement& details, uint16 state)
{
    const AIECS::AiStateTreeSource& source = GetDocument()->GetSource();
    const AI::StateTreeDefinition::State& definition = source.Definition.States[state];
    if (definition.Policy != AI::StateTreePolicy::Utility)
        return;
    const AI::OptionSet& options = definition.Utility;
    AddFieldRow(details, "ScribeFieldCommitmentMargin", "Commitment margin",
                MakeFloatEdit(options.CommitmentMargin, 0.0f,
                              [state](ScribeDocument& edited, float32 value, ScribeDocument::Phase phase)
                              { edited.SetCommitmentMargin(state, value, phase); }),
                "A score value. A challenger of the active option's rank must score above the active option's "
                "score plus this value before it takes over.");

    auto ticks = std::make_unique<IntField>();
    ticks->SetRange(0, std::numeric_limits<int>::max());
    ticks->SetValue(static_cast<int>(std::min<uint32>(options.MinimumTicks, std::numeric_limits<int>::max())));
    std::weak_ptr<ScribeDocument> weak = GetDocument();
    ticks->SetOnValueChanged([weak, state](const int& value) {
        if (const std::shared_ptr<ScribeDocument> edited = weak.lock())
            edited->SetMinimumTicks(state, static_cast<uint32>(value));
    });
    // AiClock::kDefaultRateHz is 20, and a game can set AiClock::RateHz, so the field counts AI ticks.
    AddFieldRow(details, "ScribeFieldHoldTime", "Hold time (ticks)", std::move(ticks),
                "The AI ticks that an active option holds against a challenger of the same rank. At the default AI "
                "rate of 20 ticks per second, 20 ticks are 1 second; a game can set another rate.");

    AddFieldRow(details, "ScribeFieldNoiseMargin", "Noise margin",
                MakeFloatEdit(options.NoiseMargin, 0.0f,
                              [state](ScribeDocument& edited, float32 value, ScribeDocument::Phase phase)
                              { edited.SetNoiseMargin(state, value, phase); }),
                "A score value. The options that score within this value of the best score share a random draw. "
                "At 0, the best score wins.");
}

void ScribePanel::AddConsiderationFields(UIElement& details, uint16 state, uint16 consideration)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    uint16 utility = Row::kNoState;
    const AI::OptionSet::Option* option = document->FindOption(state, utility);
    if (!option || consideration >= option->ConsiderationCount)
        return;
    const AIECS::AiStateTreeSource& source = document->GetSource();
    const AI::OptionSet::Consideration& current =
        source.Definition.States[utility].Utility.Considerations[option->FirstConsideration + consideration];
    std::weak_ptr<ScribeDocument> weak = document;

    const std::string currentInput = current.Column < source.InputNames.size() ? source.InputNames[current.Column] : "";
    const std::vector<Dropdown::Option> inputs = InputOptions(m_Workspace->GetNames(), currentInput);
    auto input = std::make_unique<Dropdown>();
    input->SetOptions(inputs, IndexOfValue(inputs, currentInput));
    input->SetTooltip("The value that the consideration reads. The list holds the inputs that the game registers.");
    input->SetOnValueChanged([weak, state, consideration](const std::string& value) {
        if (const std::shared_ptr<ScribeDocument> edited = weak.lock())
            edited->SetConsiderationInput(state, consideration, value);
    });
    AddFieldRow(details, "ScribeFieldInput", "Input", std::move(input));

    AddFieldRow(details, nullptr, "Range",
                MakeRangeEdit(current.Min, current.Max,
                              [state, consideration](ScribeDocument& edited, float32 first, float32 second,
                                                     ScribeDocument::Phase phase)
                              { edited.SetConsiderationRange(state, consideration, first, second, phase); }),
                "The curve starts at the first value and ends at the second. Each preset curve with a positive shape "
                "scores lowest at its start, so set the first value above the second to score high when the input is "
                "low.");

    auto curve = TextLabel("scribe-details-value", ScribeDocument::CurveWord(
                                                      source.States[utility].Curves[option->FirstConsideration +
                                                                                    consideration].Preset));
    AddFieldRow(details, nullptr, "Curve", std::move(curve),
                "The shape of the score over the range. Edit the curve in the program file (.scribe).");

    auto remove = std::make_unique<EditorUI::InspectorActionButton>("Remove Consideration", "inspector-action-remove");
    remove->SetOnClick([weak, state, consideration](UIEvent&) {
        if (const std::shared_ptr<ScribeDocument> edited = weak.lock())
            edited->RemoveConsideration(state, consideration);
    });
    AddActionRow(details, kRemoveConsiderationId, std::move(remove));
    // The fields end at the bottom of the panel, so Add Consideration is last, in the place that it has on the
    // option: a second click after Add adds again and does not remove the new row.
    AddConsiderationAction(details, state);
}

void ScribePanel::AddTransitionEventField(UIElement& details, const ScribeOutlineRow& row)
{
    const uint16 state = row.State;
    const uint16 transition = row.Item;
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    const AIECS::AiStateTreeSource& source = document->GetSource();
    const AI::StateTreeDefinition::Transition& definition = source.Definition.States[state].Transitions[transition];
    if (definition.Trigger != AI::StateTreeTrigger::Event)
    {
        if (row.Reason.empty())
            details.AddChild(TextLabel("scribe-details-hint", "This transition fires on a condition, a completion or "
                                                              "a timeout. Choose an event on an event transition."));
        return;
    }
    if (const GUID signal = AIECS::EventSignal(source, definition.Event); !signal.IsNull())
    {
        if (row.Reason.empty())
            details.AddChild(TextLabel("scribe-details-hint", "This transition fires on the signal " +
                                                                  signal.ToString() +
                                                                  ". Change its signal in the program file (.scribe)."));
        return;
    }
    const std::string current = definition.Event < source.EventNames.size() ? source.EventNames[definition.Event] : "";
    const AIECS::AiRegistry* names = m_Workspace->GetNames();
    const std::vector<std::string> options =
        NameOptions(names ? names->GetEventTypeNames() : std::vector<std::string>{}, current, false);
    auto event = std::make_unique<Dropdown>();
    event->SetOptionsFromLabels(options, IndexOf(options, current));
    event->SetTooltip("The event that fires this transition. The list holds the event types that the game registers.");
    std::weak_ptr<ScribeDocument> weak = document;
    event->SetOnValueChanged([weak, state, transition](const std::string& value) {
        if (const std::shared_ptr<ScribeDocument> edited = weak.lock())
            edited->SetTransitionEvent(state, transition, value);
    });
    AddFieldRow(details, "ScribeFieldEvent", "Event", std::move(event));
}

void ScribePanel::Select(RowKey key)
{
    const ScribeDocument* document = GetDocument().get();
    if (document && key.State < document->GetSource().Definition.States.size())
        key.StateId = document->GetSource().Definition.States[key.State].Id;
    m_Selected = key;
    m_RemovedText.clear();
    RequestBuild();
}

bool ScribePanel::IsSelected(const ScribeOutlineRow& row) const
{
    // A row of no state has no field; it selects only to show its refusal.
    return row.RowKind == m_Selected.RowKind && row.State == m_Selected.State && row.Item == m_Selected.Item &&
           (row.State != ScribeOutlineRow::kNoState || !row.Refusal.empty());
}

bool ScribePanel::ShowsDetails(const ScribeDocument* document) const
{
    const bool hasSelection =
        std::any_of(m_Rows.begin(), m_Rows.end(), [this](const ScribeOutlineRow& row) { return IsSelected(row); });
    return document && (hasSelection || !HoldsOnlyTheRoot(document));
}

void ScribePanel::SaveDocument(AfterSave after)
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    if (document && !document->GetRefusals().empty())
        ConfirmSaveWithRefusal(after);
    else
        WriteDocument(after);
}

void ScribePanel::WriteDocument(AfterSave after)
{
    m_SaveError.clear();
    const std::shared_ptr<ScribeDocument> document = GetDocument();
    if (!document)
    {
        EndSave(after, {});
        return;
    }
    m_SaveWaitsForAnswer = true;
    SaveProgramOrAsk(
        document, *this,
        [panelRef = MakeWeakRef(this), after](const std::string& error)
        {
            if (ScribePanel* panel = panelRef.Get())
                panel->EndSave(after, error);
        },
        [panelRef = MakeWeakRef(this), after]
        {
            ScribePanel* panel = panelRef.Get();
            if (!panel)
                return;
            panel->m_SaveWaitsForAnswer = false;
            if (after == AfterSave::OpenPending)
                panel->CancelPendingOpen();
        });
}

void ScribePanel::EndSave(AfterSave after, const std::string& error)
{
    m_SaveWaitsForAnswer = false;
    m_SaveError = error;
    if (after == AfterSave::OpenPending)
    {
        if (error.empty())
            m_Workspace->ConfirmPendingOpen();
        else
            m_Workspace->CancelPendingOpen();
    }
    RequestBuild();
}

void ScribePanel::CancelPendingOpen()
{
    m_Workspace->CancelPendingOpen();
    RequestBuild();
}

void ScribePanel::ConfirmPendingOpen()
{
    const std::shared_ptr<ScribeDocument>& document = GetDocument();
    if (!document)
    {
        m_Workspace->ConfirmPendingOpen();
        return;
    }
    SaveSceneChangesModal* openConfirm = m_OpenConfirm.Get();
    if (!openConfirm)
    {
        auto modal = std::make_unique<SaveSceneChangesModal>("scribe");
        openConfirm = modal.get();
        m_OpenConfirm = MakeWeakRef(openConfirm);
        openConfirm->SetOnSave([this]() { SaveDocument(AfterSave::OpenPending); });
        openConfirm->SetOnDontSave([this]() {
            m_Workspace->ConfirmPendingOpen();
            RequestBuild();
        });
        openConfirm->SetOnCancel([this]() { CancelPendingOpen(); });
        AddToWindowRoot(*this, std::move(modal));
    }
    // The open waits while its prompt or a question of its Save shows.
    const ConfirmActionModal* saveConfirm = m_SaveConfirm.Get();
    if (openConfirm->IsVisible() || (saveConfirm && saveConfirm->IsVisible()) || m_SaveWaitsForAnswer)
        return;
    const std::string shown = document->GetPath().filename().string();
    openConfirm->Show("Save the changes to " + shown + "?",
                      "Opening " + m_Workspace->GetPendingOpen().filename().string() + " loses the unsaved changes to " +
                          shown + " unless you save them first.");
}

void ScribePanel::ConfirmSaveWithRefusal(AfterSave after)
{
    ConfirmActionModal* saveConfirm = m_SaveConfirm.Get();
    if (!saveConfirm)
    {
        auto modal = std::make_unique<ConfirmActionModal>();
        saveConfirm = modal.get();
        m_SaveConfirm = MakeWeakRef(saveConfirm);
        AddToWindowRoot(*this, std::move(modal));
    }
    saveConfirm->SetOnConfirm([this, after]() { WriteDocument(after); });
    // A cancel of the Save that the open prompt asked for cancels the open too.
    saveConfirm->SetOnCancel([this, after]() {
        if (after == AfterSave::OpenPending)
            CancelPendingOpen();
    });
    const auto refused =
        std::find_if(m_Rows.begin(), m_Rows.end(), [](const ScribeOutlineRow& row) { return !row.Refusal.empty(); });
    saveConfirm->Show("Save a program that is refused?",
                      "Save writes the file. Running agents keep the program they run until the file compiles. " +
                          (refused != m_Rows.end() ? refused->Refusal : GetDocument()->GetRefusals().front().Message),
                      "Save Anyway");
}

} // namespace GameEngine::Editor
