#include "ProviderButton/ProviderMenu.h"

#include "AgentSessionState.h"
#include "AgentSetupWatch.h"
#include "AgentStatusMessages.h"
#include "ProviderButton/ProviderButton.h"

#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Input/KeyCodes.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/StatusDot.h"
#include "UI/Controls/TextField.h"
#include "UI/Layout/PopupPlacement.h"
#include "UI/StyleProperties.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <utility>

namespace GameEngine
{
namespace
{
constexpr const char* kLayoutAssetPath = "ai-assistant:Editor/UI/controls/ProviderButton/ProviderMenu.uxml";
constexpr const char* kRowLayoutAssetPath = "ai-assistant:Editor/UI/controls/ProviderButton/ProviderMenuRow.uxml";
constexpr const char* kStyleAssetPath = "Editor/UI/controls/ProviderButton/ProviderButton.css";
constexpr const char* kPackageAlias = "ai-assistant";
constexpr const char* kHiddenClass = "hidden";
constexpr const char* kChosenMarkClass = "provider-menu-row-chosen-mark";
constexpr const char* kHighlightedClass = "provider-menu-row-highlighted";
constexpr const char* kRowMarkClass = "provider-menu-row-mark";
constexpr const char* kRowDotClass = "provider-menu-row-dot";
constexpr const char* kRowLabelClass = "provider-menu-row-label";
constexpr const char* kRowWordClass = "provider-menu-row-word";
// On the button while the menu is open; the caret's own class draws the up caret (ProviderButton::ShowMenuOpen).
constexpr const char* kButtonOpenClass = "provider-button-open";
// Short enough for the Model field; the button's tooltip holds the whole sentence.
constexpr const char* kCodexModelHint = "Set in Codex's config.toml";
// When a change applies, naming only the rows the menu shows.
constexpr const char* kModelAndEffortApply = "Model and effort apply from the next prompt.";
constexpr const char* kModelApplies = "The model applies from the next prompt.";
constexpr const char* kEffortTooltip = "How much the model reasons before it answers: higher levels answer more "
                                       "carefully, take longer and cost more.";
// Until the panel has a layout of its own: the height of its rows.
constexpr float kPanelHeightEstimatePx = 300.0f;
// Between the panel's bottom edge and the button's top edge.
constexpr float kAnchorGapPx = 6.0f;
// The panel keeps this far from the AI Assistant panel's edges.
constexpr float kEdgePaddingPx = 8.0f;
// A placement that moves less than this is left alone, so an open menu costs no layout while nothing moves.
constexpr float kPlacementEpsilonPx = 0.25f;

const AiAssistantSettings::Choice* FindChoice(std::span<const AiAssistantSettings::Choice> choices,
                                              std::string_view id)
{
    for (const AiAssistantSettings::Choice& choice : choices)
        if (choice.Id == id)
            return &choice;
    return nullptr;
}

void SetHidden(UIElement& element, bool hidden)
{
    if (hidden)
        element.AddClass(kHiddenClass);
    else
        element.RemoveClass(kHiddenClass);
}

// True when the pixel position `current` differs from `value`.
bool Moved(const std::optional<StyleLength>& current, float value)
{
    return !current || !current->IsPx() || std::fabs(current->Value - value) > kPlacementEpsilonPx;
}
} // namespace

struct ProviderMenu::Row
{
    std::string ProviderId;
    UIElement* Element = nullptr;
    UIElement* Mark = nullptr;
    EditorUI::StatusDot* Dot = nullptr;
    Label* Word = nullptr;
    // The look of a CLI provider that is not chosen, while the menu is open.
    std::unique_ptr<AgentSetupWatch> Watch;
    // What this editor run last showed for the provider while it was chosen; Word is empty before.
    ProviderStateView Seen;
};

ProviderMenu::ProviderMenu(ProviderButton& button, JobSystem::WorkStealingThreadPool& jobs,
                           CliSessionProvider::SearchRoots searchRoots, std::function<void()> checkSetup)
    : DismissablePopup(this)
    , m_Button(button)
    , m_Jobs(jobs)
    , m_SearchRoots(std::move(searchRoots))
    , m_CheckSetup(std::move(checkSetup))
{
    // Above the panel's neighbors too, as a dropdown's list is: an overlay paints after the main
    // tree and takes the pointer there. A z-index would order it only among its siblings.
    SetOverlayLayer(OverlayLayer::Dropdown);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, kPackageAlias);
}

ProviderMenu::~ProviderMenu() = default;

bool ProviderMenu::Build(UIManager& ui)
{
    if (!ui.InstantiateLayoutChildrenFromAssetPath(this, kLayoutAssetPath))
    {
        Logger::Log::Error("AI Assistant: {} did not instantiate; check that the package's assets are staged.",
                           kLayoutAssetPath);
        return false;
    }
    m_Panel = FindById("ProviderMenuPanel"_sid);
    m_List = FindById("ProviderMenuList"_sid);
    m_ModelDropdown = dynamic_cast<Dropdown*>(FindById("ProviderMenuModel"_sid));
    m_CodexModel = dynamic_cast<TextField*>(FindById("ProviderMenuCodexModel"_sid));
    m_EffortRow = FindById("ProviderMenuEffortRow"_sid);
    m_EffortSlider = dynamic_cast<Slider*>(FindById("ProviderMenuEffortSlider"_sid));
    m_EffortValue = dynamic_cast<Label*>(FindById("ProviderMenuEffortValue"_sid));
    m_EffortEnds = FindById("ProviderMenuEffortEnds"_sid);
    m_EffortLowest = dynamic_cast<Label*>(FindById("ProviderMenuEffortLowest"_sid));
    m_EffortHighest = dynamic_cast<Label*>(FindById("ProviderMenuEffortHighest"_sid));
    m_ApplyCaption = dynamic_cast<Label*>(FindById("ProviderMenuApplyCaption"_sid));
    m_StateDot = dynamic_cast<EditorUI::StatusDot*>(FindById("ProviderMenuStateDot"_sid));
    m_StateText = dynamic_cast<Label*>(FindById("ProviderMenuState"_sid));
    m_Check = dynamic_cast<Button*>(FindById("ProviderMenuCheck"_sid));
    auto* openSettings = dynamic_cast<Button*>(FindById("ProviderMenuOpenSettings"_sid));
    if (!m_Panel || !m_List || !m_ModelDropdown || !m_CodexModel || !m_EffortRow || !m_EffortSlider ||
        !m_EffortValue || !m_EffortEnds || !m_EffortLowest || !m_EffortHighest || !m_ApplyCaption || !m_StateDot ||
        !m_StateText || !m_Check || !openSettings)
    {
        Logger::Log::Error("AI Assistant: {} is missing one of its controls.", kLayoutAssetPath);
        m_Panel = nullptr;
        return false;
    }
    m_Rows.clear();
    m_List->RemoveAllChildren();
    for (const AiAssistantSettings::ProviderChoice& choice : AiAssistantSettings::ProviderChoices())
        AddRow(ui, choice);
    m_List->SetFocusable(true);
    m_List->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e) { OnListKey(e); });

    m_ModelDropdown->SetOnValueChanged([this](const std::string& modelId) { OnModelChosen(modelId); });
    m_CodexModel->SetPlaceholder(kCodexModelHint);
    m_CodexModel->SetOnCommit([this] { OnCodexModelCommitted(); });
    m_EffortRow->SetTooltip(kEffortTooltip);
    // The row's gap already spaces the track from the label.
    m_EffortSlider->SetTrackPaddingPx(0.0f);
    m_EffortSlider->SetOnValueChanging([this](const float& stop) { OnEffortMoved(stop, false); });
    m_EffortSlider->SetOnValueChanged([this](const float& stop) { OnEffortMoved(stop, true); });
    m_Check->SetText(kCheckSetupLabel);
    m_Check->SetTooltip(kCheckSetupTooltip);
    m_Check->SetOnClick([this](UIEvent&) { m_CheckSetup(); });
    openSettings->SetText(kOpenSettingsLabel);
    openSettings->SetTooltip(kOpenSettingsTooltip);
    openSettings->SetOnClick([this](UIEvent&) { OpenSettings(); });
    m_ModelGeneration = UINT64_MAX;
    m_ModelLabels.clear();
    return true;
}

void ProviderMenu::AddRow(UIManager& ui, const AiAssistantSettings::ProviderChoice& choice)
{
    auto element = std::make_unique<UIElement>();
    if (!ui.InstantiateLayoutChildrenFromAssetPath(element.get(), kRowLayoutAssetPath))
        return;
    UIElement* mark = InspectorDrag::FindChildByClass(element.get(), kRowMarkClass);
    auto* dot = dynamic_cast<EditorUI::StatusDot*>(InspectorDrag::FindChildByClass(element.get(), kRowDotClass));
    auto* label = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(element.get(), kRowLabelClass));
    auto* word = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(element.get(), kRowWordClass));
    if (!mark || !dot || !label || !word)
    {
        Logger::Log::Error("AI Assistant: {} needs an element '{}', a StatusDot '{}' and Labels '{}' and '{}'.",
                           kRowLayoutAssetPath, kRowMarkClass, kRowDotClass, kRowLabelClass, kRowWordClass);
        return;
    }
    label->SetText(std::string(choice.Label));
    const size_t index = m_Rows.size();
    element->RegisterEventHandler(kEventMouseDown, [this, index](UIEvent& e) {
        if (e.Button == 0)
            PickByPointer(index);
    });
    m_Rows.push_back({.ProviderId = std::string(choice.Id), .Element = element.get(), .Mark = mark, .Dot = dot, .Word = word});
    m_List->AddChild(std::move(element));
}

void ProviderMenu::ShowState(const std::string& providerId, const ProviderStateView& state)
{
    const bool chosenChanged = providerId != m_ChosenId;
    m_ChosenId = providerId;
    m_ChosenState = state;
    for (Row& row : m_Rows)
        if (row.ProviderId == providerId)
            row.Seen = state;
    if (!m_Open)
        return;
    if (chosenChanged)
        StartLooks();
    RefreshRows();
    RefreshStateRow();
}

void ProviderMenu::Update()
{
    if (!m_Open)
        return;
    bool looked = false;
    for (Row& row : m_Rows)
        if (row.Watch && row.Watch->Update(row.ProviderId))
            looked = true;
    if (looked)
        RefreshRows();
    if (m_ModelProvider != m_ChosenId || AiAssistantSettings::ModelGeneration() != m_ModelGeneration)
        RefreshModel();
    Place();
}

void ProviderMenu::Open()
{
    if (m_Open || !m_Panel || m_Rows.empty())
        return;
    m_Open = true;
    SetHidden(*this, false);
    m_Button.AddClass(kButtonOpenClass);
    m_Button.ShowMenuOpen(true);
    StartLooks();
    RefreshModel();
    RefreshRows();
    RefreshStateRow();
    for (size_t index = 0; index < m_Rows.size(); ++index)
        if (m_Rows[index].ProviderId == m_ChosenId)
            Highlight(index);
    if (UIManager* ui = GetOwnerManager())
        ui->FocusElement(m_List);
    Place();
}

void ProviderMenu::Close()
{
    if (!m_Open)
        return;
    m_Open = false;
    SetHidden(*this, true);
    m_Button.RemoveClass(kButtonOpenClass);
    m_Button.ShowMenuOpen(false);
    for (Row& row : m_Rows)
        row.Watch.reset();
    // The keyboard goes back to the button when it was in the menu; an outside press keeps its own focus.
    UIManager* ui = GetOwnerManager();
    if (!ui || ui->GetFocusedElementId().empty())
        return;
    if (FindById(HashStringId(ui->GetFocusedElementId())))
        ui->FocusElement(&m_Button);
}

void ProviderMenu::StartLooks()
{
    for (Row& row : m_Rows)
    {
        row.Watch.reset();
        // The chosen row reads the panel's state; Claude (API key) is never looked at while not chosen.
        if (row.ProviderId == m_ChosenId || !AgentSessionState::Get().SessionProvider(row.ProviderId))
            continue;
        row.Watch = std::make_unique<AgentSetupWatch>(m_Jobs, m_SearchRoots);
        row.Watch->Update(row.ProviderId);
    }
}

ProviderStateView ProviderMenu::RowState(const Row& row) const
{
    if (row.ProviderId == m_ChosenId)
        return m_ChosenState;
    if (row.Watch)
        return DescribeProviderState({.ProviderId = row.ProviderId,
                                      .Setup = row.Watch->GetState(),
                                      .Problem = row.Watch->GetProblemKind(),
                                      .ProblemText = row.Watch->Problem()});
    // A read of the provider's flag: making the provider reads no key and starts nothing.
    const std::shared_ptr<IAgentProvider> provider = AgentSessionState::Get().Provider(row.ProviderId);
    if (provider && provider->SetupChecked())
        return DescribeProviderState({.ProviderId = row.ProviderId, .Setup = AgentSetupWatch::State::Ready});
    if (!row.Seen.Word.empty())
        return row.Seen;
    return DescribeProviderState({.ProviderId = row.ProviderId, .Setup = AgentSetupWatch::State::NotChecked});
}

void ProviderMenu::RefreshRows()
{
    for (const Row& row : m_Rows)
    {
        const ProviderStateView state = RowState(row);
        row.Dot->SetState(state.Dot);
        row.Word->SetText(state.Word);
        row.Element->SetTooltip(state.Sentence);
        if (row.ProviderId == m_ChosenId)
            row.Mark->AddClass(kChosenMarkClass);
        else
            row.Mark->RemoveClass(kChosenMarkClass);
    }
}

void ProviderMenu::RefreshStateRow()
{
    m_StateDot->SetState(m_ChosenState.Dot);
    m_StateText->SetText(m_ChosenState.Sentence);
    m_Check->SetEnabled(m_ChosenState.Dot != EditorUI::StatusDot::State::Running);
}

void ProviderMenu::RefreshModel()
{
    m_ModelProvider = m_ChosenId;
    m_ModelGeneration = AiAssistantSettings::ModelGeneration();
    m_Refreshing = true;
    const bool listed = !AiAssistantSettings::ModelChoices(m_ModelProvider).empty();
    SetHidden(*m_ModelDropdown, !listed);
    SetHidden(*m_CodexModel, listed);
    if (listed)
        RefreshModelOptions();
    else
        m_CodexModel->SetValue(AiAssistantSettings::Model(m_ModelProvider));

    const std::span<const AiAssistantSettings::Choice> efforts = AiAssistantSettings::EffortChoices(m_ModelProvider);
    SetHidden(*m_EffortRow, efforts.empty());
    SetHidden(*m_EffortEnds, efforts.empty());
    m_ApplyCaption->SetText(efforts.empty() ? kModelApplies : kModelAndEffortApply);
    if (!efforts.empty())
    {
        m_EffortLowest->SetText(std::string(efforts.front().Label));
        m_EffortHighest->SetText(std::string(efforts.back().Label));
        std::vector<float> stops;
        for (size_t stop = 0; stop < efforts.size(); ++stop)
            stops.push_back(static_cast<float>(stop));
        m_EffortSlider->SetMax(stops.back());
        m_EffortSlider->SetTickMarks(std::move(stops));
        const AiAssistantSettings::Choice* effort = FindChoice(efforts, AiAssistantSettings::Effort(m_ModelProvider));
        const size_t stop = effort ? static_cast<size_t>(effort - efforts.data()) : 0;
        m_EffortSlider->SetValueWithoutNotify(static_cast<float>(stop));
        m_EffortValue->SetText(std::string(efforts[stop].Label));
    }
    m_Refreshing = false;
}

void ProviderMenu::RefreshModelOptions()
{
    const std::span<const AiAssistantSettings::Choice> models = AiAssistantSettings::ModelChoices(m_ModelProvider);
    std::vector<std::string> labels;
    for (const AiAssistantSettings::Choice& choice : models)
        labels.push_back(AiAssistantSettings::ModelLabel(m_ModelProvider, choice.Id));
    const AiAssistantSettings::Choice* model = FindChoice(models, AiAssistantSettings::Model(m_ModelProvider));
    const int selected = model ? static_cast<int>(model - models.data()) : 0;
    // The rows change only with the provider or a model that answered; a choice only moves the selection.
    if (labels == m_ModelLabels)
    {
        m_ModelDropdown->SetSelectedIndexWithoutNotify(selected);
        return;
    }
    std::vector<Dropdown::Option> options;
    for (size_t index = 0; index < models.size(); ++index)
        options.push_back({std::string(models[index].Id), labels[index], ""});
    m_ModelDropdown->SetOptions(options, selected);
    m_ModelLabels = std::move(labels);
}

void ProviderMenu::Highlight(size_t index)
{
    m_Highlighted = index;
    for (size_t row = 0; row < m_Rows.size(); ++row)
        if (row == index)
            m_Rows[row].Element->AddClass(kHighlightedClass);
        else
            m_Rows[row].Element->RemoveClass(kHighlightedClass);
}

// A press on a row, which takes no focus, would clear the focus; the keyboard stays on the providers,
// so Escape still gives it back to the button.
void ProviderMenu::PickByPointer(size_t index)
{
    Pick(index);
    if (UIManager* ui = GetOwnerManager())
        ui->FocusElement(m_List);
}

void ProviderMenu::Pick(size_t index)
{
    if (index >= m_Rows.size())
        return;
    Highlight(index);
    AiAssistantSettings::SetProvider(m_Rows[index].ProviderId);
}

// Up and Down move among the providers, wrapping at the ends, as the setup page's tiles do; Enter
// and Space pick the highlighted one.
void ProviderMenu::OnListKey(UIEvent& e)
{
    if (m_Rows.empty() || e.Mods != 0)
        return;
    const size_t count = m_Rows.size();
    if (e.Key == Input::kKeyCode_Up || e.Key == Input::kKeyCode_Down)
        Highlight(e.Key == Input::kKeyCode_Up ? (m_Highlighted + count - 1) % count : (m_Highlighted + 1) % count);
    else if (e.Key == Input::kKeyCode_Enter || e.Key == Input::kKeyCode_Space)
        Pick(m_Highlighted);
    else
        return;
    e.Stop();
}

void ProviderMenu::OnModelChosen(const std::string& modelId)
{
    if (m_Refreshing)
        return;
    AiAssistantSettings::SetModel(m_ModelProvider, modelId);
    RefreshModel();
}

void ProviderMenu::OnCodexModelCommitted()
{
    if (m_Refreshing)
        return;
    AiAssistantSettings::SetModel(m_ModelProvider, TrimWhitespace(m_CodexModel->GetValue()));
}

void ProviderMenu::OnEffortMoved(float stop, bool commit)
{
    if (m_Refreshing)
        return;
    const std::span<const AiAssistantSettings::Choice> efforts = AiAssistantSettings::EffortChoices(m_ModelProvider);
    if (efforts.empty())
        return;
    const size_t index = std::min(static_cast<size_t>(std::max(0l, std::lround(stop))), efforts.size() - 1);
    m_EffortValue->SetText(std::string(efforts[index].Label));
    // A drag shows each stop it passes and stores the one it ends on.
    if (!commit)
        return;
    AiAssistantSettings::SetEffort(m_ModelProvider, efforts[index].Id);
    RefreshModel();
}

void ProviderMenu::OpenSettings()
{
    Close();
    Editor::EditorSettingsRegistry::Get().ShowCategory(AiAssistantSettings::kCategoryId);
}

void ProviderMenu::Place()
{
    const UIElement* parent = GetParent();
    if (!parent)
        return;
    const float parentWidth = parent->GetLayoutWidth();
    const float parentHeight = parent->GetLayoutHeight();
    if (parentWidth <= 0.0f || parentHeight <= 0.0f)
        return;
    // Layout rectangles are window-absolute; the panel is placed in the parent's space.
    const float buttonCenterX = m_Button.GetLayoutX() + m_Button.GetLayoutWidth() * 0.5f - parent->GetLayoutX();
    const float buttonTop = m_Button.GetLayoutY() - parent->GetLayoutY();
    // Before its first layout the panel's width is its stylesheet's (.provider-menu-panel).
    const StyleLength styleWidth = m_Panel->GetResolvedStyle().Layout.Width;
    const float width = m_Panel->GetLayoutWidth() > 0.0f ? m_Panel->GetLayoutWidth()
                                                         : (styleWidth.IsPx() ? styleWidth.Value : 0.0f);
    const float height = m_Panel->GetLayoutHeight() > 0.0f ? m_Panel->GetLayoutHeight() : kPanelHeightEstimatePx;
    // Above the button, which sits on the panel's bottom line.
    const UI::Layout::PopupPosition placed =
        UI::Layout::ClampPopupToViewport({0.0f, 0.0f, parentWidth, parentHeight}, buttonCenterX - width * 0.5f,
                                         buttonTop - kAnchorGapPx - height, width, height, kEdgePaddingPx);
    if (!Moved(m_Panel->Style().Get(Style::PositionLeft), placed.X) &&
        !Moved(m_Panel->Style().Get(Style::PositionTop), placed.Y))
        return;
    m_Panel->Style()
        .Set(Style::PositionLeft, StyleLength::Px(placed.X))
        .Set(Style::PositionTop, StyleLength::Px(placed.Y));
    MarkDirty(UIElement::LayoutDirty | UIElement::VisualDirty);
}
} // namespace GameEngine
