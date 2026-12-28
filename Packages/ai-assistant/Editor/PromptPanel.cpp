#include "PromptPanel.h"
#include "AgentConversationController.h"
#include "AgentConversationRow.h"
#include "AgentConversationRowModel.h"
#include "AgentReplyActions.h"
#include "AgentSessionPicker.h"
#include "AgentSessionSearchProvider.h"
#include "AgentSessionState.h"
#include "AgentSetupNotice.h"
#include "AgentSetupWatch.h"
#include "AgentStatusMessages.h"
#include "AiAssistantSettings.h"
#include "AssistantMode.h"
#include "DictationText.h"
#include "PromptMicButton.h"
#include "AiAssistantPanelService.h"
#include "MarkupChips.h"
#include "MarkupContext.h"
#include "MarkupTokenPicker.h"
#include "PromptFiles/PromptFileDropZone.h"
#include "PromptFiles/PromptFileStrip.h"
#include "PromptTextArea.h"
#include "ModeControlFit.h"
#include "ProviderButton/ProviderButton.h"
#include "ProviderButton/ProviderMenu.h"
#include "Providers/CliSessionProvider.h"
#include "Providers/IAgentProvider.h"

#include "Core/Engine.h"
#include "Editor/CaptureOutputDirectory.h"
#include "Editor/EditorPaths.h"
#include "Editor/Registries/EditorMarkupRequests.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Logger/Logger.h"
#include "Platform/Clipboard.h"
#include "Platform/Shell.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/Controls/ItemSizeSlider.h"
#include "UI/Interaction/ContextMenuManipulator.h"
#include "UI/Interaction/ItemResizeGesture.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{
// Everything in the input pane that is not a line of text: the pane's own
// padding (4 top + 8 bottom), the field border (1 each side) and the text
// area's vertical padding (10 each side). Keep in sync with PromptPanel.css.
constexpr float kPromptInputPaneChromePx = 34.0f;
// Used until the font resolves and the text area can report a real advance.
constexpr float kPromptInputLineAdvanceFallbackPx = 18.0f;
// Past this the field stops growing and the text scrolls inside it.
constexpr int kPromptInputMaxAutoGrowLines = 8;
// The narrowest prompt field beside the controls: a pane that would leave the field
// less than this, after the visible controls take their width, puts the controls on a
// line of their own under the field. Wide enough to show the whole placeholder, which
// teaches Up for history: its 29 characters at the 14 px script face's 8.4 px advance
// (244 px, measured in the fold-4 h5 capture), its 12 px left inset and the 28 px it
// keeps clear of the clear button, plus 4 px.
constexpr float kMinPromptFieldPx = 288.0f;
// The input row's 1 px border on each side (.prompt-panel-input-row).
constexpr float kInputRowBorderPx = 2.0f;
// The controls' own line when they sit under the field. Keep in sync with
// .prompt-panel-input-controls-stacked in PromptPanel.css.
constexpr float kStackedControlsRowPx = 36.0f;
// The size slider's step, and the text size one notch of the Resize Items gesture moves by.
constexpr float kTextSizeStepPx = 1.0f;
// The history list narrower than this stacks each call row: the action, then the summary
// with the undo state and Details beside it when they fit (AgentCallRow::SetStacked). The
// list is the panel less its scrollbar.
// A row's summary needs about 360 px beside its action (~120 px) and an undo step's name
// (~200 px at most half the line) to keep its entity links and vectors on one line.
constexpr float kNarrowHistoryPx = 520.0f;
// The mode control's states while its provider cannot act.
constexpr const char* kCheckingState = "checking";
constexpr const char* kConversationOnlyState = "conversationOnly";

// The mode control's tooltip: what the control is, then what the chosen mode lets the
// assistant do. The other modes are read in the list itself.
std::string ModeTooltip(AssistantMode mode)
{
    const AssistantModeChoice& choice = DescribeAssistantMode(mode);
    return "What the assistant may do; new conversations start in the mode last chosen.\n" +
           std::string(choice.Label) + ": " + std::string(choice.Description);
}

std::shared_ptr<IAgentProvider> LookUpProvider(std::string_view providerId)
{
    return AgentSessionState::Get().Provider(providerId);
}

// What the provider `providerId` can do; nothing for a provider the editor does not have.
ProviderCapabilities CapabilitiesOf(std::string_view providerId)
{
    const std::shared_ptr<IAgentProvider> provider = LookUpProvider(providerId);
    return provider ? provider->Capabilities() : ProviderCapabilities{};
}

bool IsFinished(const ConversationMessage& message)
{
    return message.Status != MessageStatus::Queued && message.Status != MessageStatus::InProgress;
}

std::string LocalTimeOfDay(std::chrono::system_clock::time_point time)
{
    const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    std::ostringstream out;
    out << std::put_time(&local, "%H:%M");
    return out.str();
}

void AddSemanticClassToDescendants(UIElement& element, const char* sourceClass,
                                   const char* semanticClass)
{
    for (const auto& child : element.GetChildren())
    {
        if (child->HasClass(sourceClass))
            child->AddClass(semanticClass);
        AddSemanticClassToDescendants(*child, sourceClass, semanticClass);
    }
}

void ConfigurePromptScrollView(ScrollView& scroll, bool input)
{
    if (UIElement* horizontal = scroll.GetHorizontalScrollbar())
    {
        horizontal->AddClass("prompt-panel-horizontal-scrollbar");
        horizontal->AddClass("prompt-panel-scrollbar");
    }
    if (UIElement* vertical = scroll.GetVerticalScrollbar())
        vertical->AddClass("prompt-panel-scrollbar");
    if (input)
    {
        if (UIElement* viewport = scroll.GetClipViewport())
            viewport->AddClass("prompt-panel-input-scroll-viewport");
        if (UIElement* content = scroll.GetViewport())
            content->AddClass("prompt-panel-input-scroll-content");
    }
}

// Moves `child`, which the layout puts in `scroll` itself, into the part of `scroll` that scrolls.
void MoveIntoScrollContent(ScrollView& scroll, UIElement* child)
{
    if (!child || child->GetParent() != &scroll)
        return;
    std::unique_ptr<UIElement> owned = scroll.TakeChild(child);
    if (owned)
        scroll.AddContent(std::move(owned));
}

// The width `element`'s stylesheet lets it shrink to; 0 when it sets none in pixels.
float MinWidthPx(const UIElement& element)
{
    const StyleLength minimum = element.GetResolvedStyle().Layout.MinWidth;
    return minimum.IsPx() ? minimum.Value : 0.0f;
}

auto s_PromptTextAreaRegistration =
    UIRegistration::RegisterWithFactory<PromptTextArea>(
        "PromptTextArea", []() { return std::make_unique<PromptTextArea>(); });
auto s_PromptMicButtonRegistration =
    UIRegistration::RegisterWithFactory<PromptMicButton>(
        "PromptMicButton", []() { return std::make_unique<PromptMicButton>(); });

// The folder, in the editor's folder for this process, that takes the PNG file of each image pasted into the
// prompt, which the strip's item shows as its thumbnail.
constexpr const char* kPastedImageFolder = "PastedImages";

// The files the user picks for the prompt in the system dialog, which opens in the project folder.
std::vector<std::filesystem::path> PickPromptFiles()
{
    return Platform::SelectFiles(Editor::GetCurrentEditorProjectPaths().projectRoot, "All Files", "*.*");
}

// The ids of the registered reply actions a reply to `prompt` offers, in registration order.
std::vector<std::string> ReplyActionsFor(const ConversationMessage& prompt)
{
    std::vector<std::string> ids;
    for (const AgentReplyAction& action : AgentReplyActions::All())
    {
        if (!action.ShownFor || action.ShownFor(prompt))
            ids.push_back(action.Id);
    }
    return ids;
}
} // namespace

PromptPanel::PromptPanel()
    : AssetBoundDockPanel("AI Assistant", "ai-assistant", "Editor/UI/panels/PromptPanel.uxml",
                          "Editor/UI/panels/PromptPanel.css")
    , m_SetupNotice(std::make_unique<AgentSetupNotice>(
          [] { Editor::EditorSettingsRegistry::Get().ShowCategory(AiAssistantSettings::kCategoryId); },
          [this] { CheckSetup(); }))
{
    AddClass("prompt-panel-root");
}

AgentConversationController& PromptPanel::Controller()
{
    if (!m_Controller)
        m_Controller =
            std::make_unique<AgentConversationController>(LookUpProvider, EngineCore::GetInstance().GetJobSystem());
    return *m_Controller;
}

AgentSetupWatch& PromptPanel::SetupWatch()
{
    if (!m_SetupWatch)
        m_SetupWatch = std::make_unique<AgentSetupWatch>(EngineCore::GetInstance().GetJobSystem(),
                                                         CliSessionProvider::SearchRoots::FromProcess());
    return *m_SetupWatch;
}

PromptPanel::~PromptPanel()
{
    if (m_SpeechInput)
        m_SpeechInput->Cancel();
    if (UIManager* manager = m_RefreshManager.Get(); manager && m_RefreshToken != 0)
        manager->UnregisterPeriodicRefresh(m_RefreshToken);
}

void PromptPanel::OnLayoutBound()
{
    auto findElement = [this](StringId id) { return FindById(id); };
    auto findButton = [this](StringId id) { return dynamic_cast<Button*>(FindById(id)); };
    auto findDropdown = [this](StringId id) { return dynamic_cast<Dropdown*>(FindById(id)); };

    UIElement* providerSettings = findElement("PromptProviderSettings"_sid);
    m_ProviderButton = dynamic_cast<ProviderButton*>(findElement("PromptProviderButton"_sid));
    m_ModeDropdown = findDropdown("PromptModeDropdown"_sid);

    m_HistoryScroll = dynamic_cast<ScrollView*>(findElement("PromptHistoryScroll"_sid));
    m_HistoryList = findElement("PromptHistoryList"_sid);
    m_HistoryEmpty = dynamic_cast<Label*>(findElement("PromptHistoryEmpty"_sid));
    m_InputPane = findElement("PromptInputPane"_sid);
    m_InputRow = findElement("PromptInputRow"_sid);
    m_InputControls = findElement("PromptInputControls"_sid);
    m_PromptInputScroll = dynamic_cast<ScrollView*>(findElement("PromptInputScroll"_sid));
    m_PromptText = dynamic_cast<PromptTextArea*>(findElement("PromptInputText"_sid));
    m_ClearPromptButton = findButton("PromptInputClear"_sid);
    m_PromptPlaceholder = dynamic_cast<Label*>(findElement("PromptInputPlaceholder"_sid));
    m_SendButton = findButton("PromptSendButton"_sid);
    m_StatusLabel = dynamic_cast<Label*>(findElement("PromptStatusLabel"_sid));
    m_SessionButton = findButton("PromptSessionButton"_sid);
    m_ContinuedRow = dynamic_cast<Label*>(findElement("PromptContinuedSession"_sid));
    UIElement* setupNoticeHost = findElement("PromptSetupNoticeHost"_sid);
    auto* setupNotice = dynamic_cast<EditorUI::InspectorNotice*>(findElement("PromptSetupNotice"_sid));

    const bool hasRequiredControls = providerSettings && m_ProviderButton && m_HistoryScroll &&
        m_HistoryList && m_HistoryEmpty && m_InputPane && m_InputRow && m_InputControls && m_PromptInputScroll &&
        m_PromptText &&
        m_ClearPromptButton && m_SendButton && m_StatusLabel && m_SessionButton && m_ContinuedRow &&
        m_ModeDropdown && setupNoticeHost && setupNotice;
    if (!hasRequiredControls)
    {
        Logger::Log::Error("AI Assistant panel layout is missing one or more required controls");
        m_SetupNotice->Unbind();
        return;
    }

    MoveIntoScrollContent(*m_HistoryScroll, m_HistoryList);
    MoveIntoScrollContent(*m_PromptInputScroll, m_PromptText);
    ConfigurePromptScrollView(*m_HistoryScroll, false);
    ConfigurePromptScrollView(*m_PromptInputScroll, true);

    m_SetupNotice->Bind(*setupNoticeHost, *setupNotice);
    auto providerMenu = std::make_unique<ProviderMenu>(*m_ProviderButton, EngineCore::GetInstance().GetJobSystem(),
                                                       CliSessionProvider::SearchRoots::FromProcess(),
                                                       [this] { CheckSetup(); });
    m_ProviderMenu = providerMenu.get();
    AddChild(std::move(providerMenu));
    if (UIManager* ui = GetOwnerManager())
        m_ProviderMenu->Build(*ui);
    m_ProviderButton->SetOnClick([this](UIEvent&) { m_ProviderMenu->Open(); });
    m_ProviderGeneration = AiAssistantSettings::ProviderGeneration();
    // A state taken before the layout bound is shown again on the new button and menu.
    m_ProviderStateKey = {};
    m_SessionPicker = std::make_unique<AgentSessionPicker>(
        *m_SessionButton, Controller(), [this](const AgentSessionChoice& choice) { OnSessionChosen(choice); },
        [this](const std::string& text) { SetStatus(text); });
    FollowProvider(AiAssistantSettings::Provider());
    m_ModeDropdown->SetOnValueChanged([this](const std::string& modeId)
    {
        if (m_SyncingModeControl)
            return;
        if (const std::optional<AssistantMode> mode = ParseAssistantMode(modeId))
            Controller().SetMode(*mode);
    });
    if (UIElement* header = m_ModeDropdown->GetHeaderContainer())
        header->AddClass("prompt-panel-input-task-header");
    AddSemanticClassToDescendants(*m_ModeDropdown, "dropdown-chevron", "prompt-panel-input-task-chevron");
    AddSemanticClassToDescendants(*m_ModeDropdown, "dropdown-header-label", "prompt-panel-input-task-label");
    // Below, over the panel's neighbour: to the right it would cover Session…, the
    // provider and Send; above, the open list.
    m_ModeDropdown->SetTooltipPlacement(UIElement::TooltipPlacement::Below);
    SyncModeControl();

    if (Button* settings = findButton("PromptSettingsToggle"_sid))
    {
        settings->SetTooltip("Prompt settings");
        settings->SetOnClick([providerSettings](UIEvent&)
        {
            if (providerSettings->HasClass("hidden"))
                providerSettings->RemoveClass("hidden");
            else
                providerSettings->AddClass("hidden");
        });
    }
    if (Button* clearSession = findButton("PromptClearSession"_sid))
    {
        clearSession->SetTooltip("Start a new conversation");
        clearSession->SetOnClick([this](UIEvent&) { ClearSession(); });
    }

    m_HistoryScroll->SetOnScrollChanged([this](float, float) { RefreshHistoryTextVisuals(); });
    m_HistoryScroll->RegisterEventHandler(kEventScroll, [this](UIEvent&) { RefreshHistoryTextVisuals(); });
    m_HistoryScroll->RegisterEventHandler(kEventMouseDown, [this](UIEvent& event)
    {
        if (event.Button == 0)
            if (UIManager* ui = GetOwnerManager())
                ui->FocusElement(m_HistoryList);
    });
    m_HistoryList->SetFocusable(true);
    m_HistoryList->RegisterEventHandler(kEventKeyDown, [this](UIEvent& event) { OnHistoryKeyDown(event); });
    // The Resize Items gesture over the conversation sizes its text, as over the slider. The list
    // sees the wheel before the scroll view does, so a matching wheel never scrolls.
    m_HistoryList->RegisterEventHandler(kEventScroll, [this](UIEvent& event)
    {
        if (event.ScrollY == 0.0f || !UI::MatchesItemResizeGesture(event.Mods))
            return;
        StepTextSize(event.ScrollY);
        event.Stop();
    });
    BuildTextSizeSlider(findElement("PromptTextSizeHost"_sid));

    UIElement* splitter = findElement("PromptPanelInputSplitter"_sid);
    if (splitter)
    {
        splitter->RegisterEventHandler(kEventMouseDown, [this, splitter](UIEvent& event)
        {
            m_InputResizeDragging = true;
            m_InputResizeStartMouseY = event.Y;
            m_InputResizeStartHeightPx = m_InputPaneHeightPx;
            event.Capture(splitter);
            event.Stop();
        });
        splitter->RegisterEventHandler(kEventMouseMove, [this](UIEvent& event)
        {
            if (!m_InputResizeDragging)
                return;
            ApplyPromptInputPaneHeight(m_InputResizeStartHeightPx + (m_InputResizeStartMouseY - event.Y));
            m_InputPaneManualHeightPx = m_InputPaneHeightPx;
            event.Stop();
        });
        splitter->RegisterEventHandler(kEventMouseUp, [this](UIEvent& event)
        {
            if (!m_InputResizeDragging)
                return;
            m_InputResizeDragging = false;
            event.Stop();
        });
        splitter->RegisterEventHandler(kEventMouseCancel, [this](UIEvent&)
        {
            m_InputResizeDragging = false;
        });
        splitter->RegisterEventHandler(kEventKeyDown, [this](UIEvent& event)
        {
            if (event.Mods != 0 ||
                (event.Key != Input::kKeyCode_Up && event.Key != Input::kKeyCode_Down))
                return;

            constexpr float kKeyboardResizeStepPx = 8.0f;
            const float direction = event.Key == Input::kKeyCode_Up ? 1.0f : -1.0f;
            ApplyPromptInputPaneHeight(m_InputPaneHeightPx + direction * kKeyboardResizeStepPx);
            m_InputPaneManualHeightPx = m_InputPaneHeightPx;
            event.Stop();
        });
    }

    m_PromptText->SetFocusable(true);
    auto updatePromptInputScroll = [this]()
    {
        if (!m_PromptInputScroll || !m_PromptText)
            return;
        const float textHeight = static_cast<float>(PromptInputVisualLineCount()) * PromptInputLineAdvancePx();
        const float contentHeight = std::max(m_PromptInputScroll->GetViewportHeight(), textHeight + 20.0f);
        m_PromptInputScroll->SetContentSize(std::max(0.0f, m_PromptInputScroll->GetViewportWidth()), contentHeight);
        m_PromptInputScroll->SetScrollY(m_PromptInputScroll->GetContentHeight());
        m_PromptText->MarkDirty(VisualDirty | LayoutDirty);
    };
    m_PromptText->SetOnValueChanged([this, updatePromptInputScroll](const std::string& value)
    {
        AutoSizePromptInputPane();
        updatePromptInputScroll();
        UpdatePromptPlaceholderVisibility(value);
        // Typing takes the field back from dictation.
        if (!m_SettingPromptText)
            AbandonDictation();
        if (m_MarkupPicker)
            m_MarkupPicker->OnPromptChanged(value);
    });
    m_MarkupPicker =
        std::make_unique<MarkupTokenPicker>(*m_PromptText, [this](const std::string& text) { SetStatus(text); });
    m_PromptText->SetKeyFilter([this](UIEvent& event)
    {
        if (event.Key == Input::kKeyCode_Escape)
        {
            if (!Controller().IsBusy())
                return false;
            StopTurns();
            return true;
        }
        // Ctrl+Enter takes the keyboard to a call waiting for the user's answer.
        if (event.Key == Input::kKeyCode_Enter && (event.Mods & Input::kModControl) != 0)
            return FocusWaitingAnswer();
        if (event.Key == Input::kKeyCode_Up)
            return NavigatePromptRecall(-1);
        if (event.Key == Input::kKeyCode_Down)
            return NavigatePromptRecall(1);
        return false;
    });
    // Enter sends, Shift+Enter breaks the line: the text area's own submit mode.
    m_PromptText->SetOnSubmit([this]() { SubmitPrompt(); });

    m_ClearPromptButton->SetFocusable(false);
    m_ClearPromptButton->SetTooltip("Clear prompt");
    m_ClearPromptButton->SetOnClick([this, updatePromptInputScroll](UIEvent&)
    {
        if (!m_PromptText || m_PromptText->GetValue().empty())
            return;
        m_SettingPromptText = true;
        m_PromptText->SetValue("");
        m_PromptText->SetSelection(0, 0);
        m_SettingPromptText = false;
        RestartDictationText();
        m_PromptRecallCursor = -1;
        m_PromptRecallDraft.clear();
        AutoSizePromptInputPane();
        updatePromptInputScroll();
        UpdatePromptPlaceholderVisibility("");
        if (UIManager* ui = GetOwnerManager())
            ui->FocusElement(m_PromptText);
    });
    m_SendButton->SetTooltip("Send prompt (Enter); a prompt sent while a reply runs waits its turn");
    m_SendButton->SetOnClick([this](UIEvent&) { SubmitPrompt(); });
    BindMicButton(dynamic_cast<PromptMicButton*>(findElement("PromptMicButton"_sid)));
    BindSpeechLevels(findElement("PromptSpeechLevelsLeft"_sid), findElement("PromptSpeechLevelsRight"_sid));
    BindFiles(findElement("PromptFileStrip"_sid), findElement("PromptFileScroll"_sid),
              findElement("PromptFileDropArea"_sid), m_InputRow, findButton("PromptAttachButton"_sid));

    ApplyPromptInputPaneHeight(PromptInputPaneHeightForLines(1));
    updatePromptInputScroll();
    UpdatePromptPlaceholderVisibility(m_PromptText->GetValue());
    SyncRows();

    if (m_RefreshToken == 0)
    {
        if (UIManager* manager = GetOwnerManager())
        {
            m_RefreshManager = UIManagerRef(manager);
            m_RefreshToken = manager->RegisterPeriodicRefresh([this]() { UpdateConversation(); });
        }
    }
}

float PromptPanel::PromptInputLineAdvancePx() const
{
    const float advance = m_PromptText ? m_PromptText->GetResolvedLineAdvancePx() : 0.0f;
    return advance > 0.0f ? advance : kPromptInputLineAdvanceFallbackPx;
}

int PromptPanel::PromptInputVisualLineCount() const
{
    // Visual, not logical: a single long prompt wraps onto several rows, and the
    // field has to grow for those too.
    return m_PromptText ? static_cast<int>(m_PromptText->GetVisualLineCount()) : 1;
}

float PromptPanel::PromptInputPaneHeightForLines(int lines) const
{
    const int clamped = std::clamp(lines, 1, kPromptInputMaxAutoGrowLines);
    const float controls = m_InputStacked ? kStackedControlsRowPx : 0.0f;
    return kPromptInputPaneChromePx + controls + static_cast<float>(clamped) * PromptInputLineAdvancePx();
}

void PromptPanel::AutoSizePromptInputPane()
{
    // Dragging the splitter is a request, not a suggestion: keep it as a floor
    // so the next keystroke does not undo the resize. Content still grows the
    // field past that floor when the prompt needs more room.
    const float contentHeight = PromptInputPaneHeightForLines(PromptInputVisualLineCount());
    ApplyPromptInputPaneHeight(std::max(contentHeight, m_InputPaneManualHeightPx));
}

void PromptPanel::UpdateInputStacking()
{
    if (!m_InputPane || !m_InputRow || !m_InputControls)
        return;
    // The controls group never shrinks beside the field, so its width is that of the
    // controls the connection shows (Claude (API key) hides the mode control and Session…);
    // under the field it shrinks only once the pane is narrower than that width, which
    // leaves no room for the field anyway.
    const float rowWidth = m_InputRow->GetLayoutWidth();
    if (rowWidth <= 0.0f)
        return;
    const float fieldWidth = rowWidth - kInputRowBorderPx - m_InputControls->GetLayoutWidth();
    const bool stacked = fieldWidth < kMinPromptFieldPx;
    if (stacked == m_InputStacked)
        return;
    m_InputStacked = stacked;
    if (stacked)
    {
        m_InputRow->AddClass("prompt-panel-input-row-stacked");
        m_InputControls->AddClass("prompt-panel-input-controls-stacked");
    }
    else
    {
        m_InputRow->RemoveClass("prompt-panel-input-row-stacked");
        m_InputControls->RemoveClass("prompt-panel-input-controls-stacked");
    }
}

void PromptPanel::UpdateHistoryNarrow()
{
    if (!m_HistoryList)
        return;
    const float width = m_HistoryList->GetLayoutWidth();
    if (width <= 0.0f)
        return;
    const bool narrow = width < kNarrowHistoryPx;
    if (narrow == m_HistoryNarrow)
        return;
    m_HistoryNarrow = narrow;
    for (AgentConversationRow* row : m_Rows)
        row->SetCallsStacked(narrow);
}

void PromptPanel::ApplyPromptInputPaneHeight(float heightPx)
{
    m_InputPaneHeightPx = std::clamp(heightPx,
                                     PromptInputPaneHeightForLines(1),
                                     PromptInputPaneHeightForLines(kPromptInputMaxAutoGrowLines));
    if (!m_InputPane)
        return;

    m_InputPane->Style()
        .Set(Style::Height, StyleLength::Px(m_InputPaneHeightPx))
        .Set(Style::MinHeight, StyleLength::Px(m_InputPaneHeightPx))
        .Set(Style::MaxHeight, StyleLength::Px(m_InputPaneHeightPx))
        .Set(Style::FlexBasis, StyleLength::Px(m_InputPaneHeightPx));
    m_InputPane->RequestRelayout();
}

void PromptPanel::UpdateConversation()
{
    // The menu or the settings page changed the provider while the panel was open.
    const uint64_t providerGeneration = AiAssistantSettings::ProviderGeneration();
    if (m_ProviderButton && providerGeneration != m_ProviderGeneration)
    {
        m_ProviderGeneration = providerGeneration;
        FollowProvider(AiAssistantSettings::Provider());
    }

    TakePrefill();
    // The watch's result can arrive before the layout binds; OnLayoutBound's UpdateStatus shows it then.
    if (SetupWatch().Update(AiAssistantSettings::Provider()))
        UpdateStatus();
    Controller().Update();
    RefreshProviderButton();
    SyncModeControl();
    if (m_SessionPicker)
        m_SessionPicker->Update();
    if (m_ProviderButton)
        m_ProviderButton->Update();
    if (m_ProviderMenu)
        m_ProviderMenu->Update();
    RefreshContinuedRow();
    if (Controller().GetConversation().Revision() != m_RowsRevision ||
        Controller().ActionsRevision() != m_ActionsRevision)
        SyncRows();
}

void PromptPanel::FollowProvider(const std::string& providerId)
{
    Controller().SetProvider(providerId);
    // The watch looks again for the new provider at once: the notice and the status line leave the old state.
    if (SetupWatch().Update(providerId))
        UpdateStatus();
    RefreshProviderButton();
    const ProviderCapabilities capabilities = CapabilitiesOf(providerId);
    m_ProviderActs = capabilities.CanActWithTools;
    // A folder item shows at once whether this provider can look in it.
    if (m_FileStrip)
        m_FileStrip->FollowConnection(capabilities);
    SyncModeControl();
    // Only a local session keeps sessions to pick from.
    if (m_SessionPicker)
        m_SessionPicker->SetAvailable(AgentSessionState::Get().SessionProvider(providerId) != nullptr);
}

void PromptPanel::RefreshProviderButton()
{
    const std::string providerId = AiAssistantSettings::Provider();
    ProviderStateKey& shown = m_ProviderStateKey;
    if (shown.ProviderId == providerId && shown.Setup == SetupWatch().GetState() &&
        shown.Problem == SetupWatch().GetProblemKind() && shown.ProblemText == SetupWatch().Problem() &&
        shown.ActingRefusal == Controller().ActingRefusal() &&
        shown.ActingCheckRunning == Controller().ActingCheckRunning() &&
        shown.ModelGeneration == AiAssistantSettings::ModelGeneration())
        return;
    shown = {.ProviderId = providerId,
             .Setup = SetupWatch().GetState(),
             .Problem = SetupWatch().GetProblemKind(),
             .ProblemText = SetupWatch().Problem(),
             .ActingRefusal = Controller().ActingRefusal(),
             .ActingCheckRunning = Controller().ActingCheckRunning(),
             .ModelGeneration = AiAssistantSettings::ModelGeneration()};
    m_ProviderState = DescribeProviderState({.ProviderId = shown.ProviderId,
                                             .Setup = shown.Setup,
                                             .Problem = shown.Problem,
                                             .ProblemText = shown.ProblemText,
                                             .ActingRefusal = shown.ActingRefusal,
                                             .ActingCheckRunning = shown.ActingCheckRunning});
    if (m_ProviderButton)
        m_ProviderButton->Show(providerId, m_ProviderState);
    if (m_ProviderMenu)
        m_ProviderMenu->ShowState(providerId, m_ProviderState);
    UpdateStatus();
}

void PromptPanel::CheckSetup()
{
    CheckProviderSetup(SetupWatch(), Controller());
    RefreshProviderButton();
}

void PromptPanel::SyncModeControl()
{
    if (!m_ModeDropdown)
        return;
    if (!m_ProviderActs)
    {
        m_ModeDropdown->AddClass("hidden");
        m_ModeControlState.clear();
        return;
    }
    m_ModeDropdown->RemoveClass("hidden");

    const std::string& refusal = Controller().ActingRefusal();
    std::string state;
    if (!refusal.empty())
        state = kConversationOnlyState;
    else if (Controller().ActingCheckRunning())
        state = kCheckingState;
    else
        state = DescribeAssistantMode(Controller().Mode()).Id;
    const std::string stateKey = state + "|" + refusal;
    if (stateKey == m_ModeControlState)
        return;
    m_ModeControlState = stateKey;
    // A state the user cannot change is a value to read: the disabled dropdown drops the
    // chevron and the hover plate, and opens nothing (Dropdown.css).
    m_ModeDropdown->SetEnabled(state != kConversationOnlyState && state != kCheckingState);

    m_ModeOptions.clear();
    int selected = 0;
    if (state == kConversationOnlyState)
    {
        m_ModeOptions.push_back({kConversationOnlyState, "Conversation only", "Chat"});
        m_ModeDropdown->SetTooltip("This provider answers without the editor's tools. " + refusal);
    }
    else if (state == kCheckingState)
    {
        m_ModeOptions.push_back({kCheckingState, "Checking tools...", "Checking..."});
        m_ModeDropdown->SetTooltip("Checking whether this provider can use the editor's tools.");
    }
    else
    {
        for (const AssistantModeChoice& choice : AssistantModeChoices())
        {
            if (choice.Mode == Controller().Mode())
                selected = static_cast<int>(m_ModeOptions.size());
            m_ModeOptions.push_back(
                {std::string(choice.Id), std::string(choice.Label), std::string(choice.CompactLabel)});
        }
        m_ModeDropdown->SetTooltip(ModeTooltip(Controller().Mode()));
    }
    ShowModeLabels(selected);
}

void PromptPanel::ShowModeLabels(int selected)
{
    std::vector<Dropdown::Option> options;
    options.reserve(m_ModeOptions.size());
    for (const ModeOption& option : m_ModeOptions)
        options.push_back({option.Value, m_ModeCompact ? option.CompactLabel : option.Label, ""});
    m_SyncingModeControl = true;
    m_ModeDropdown->SetOptions(options, selected);
    m_SyncingModeControl = false;
}

void PromptPanel::FitModeControl()
{
    if (!m_ModeDropdown || !m_ProviderButton || m_ModeDropdown->HasClass("hidden") || m_ModeOptions.empty())
        return;
    const StyleLength width = m_ModeDropdown->GetResolvedStyle().Layout.Width;
    if (!width.IsPx())
        return;
    // The widest label and compact label the control offers now, measured, never past its
    // stylesheet width.
    float widest = 0.0f;
    float widestCompact = 0.0f;
    for (const ModeOption& option : m_ModeOptions)
    {
        widest = std::max(widest, m_ModeDropdown->WidthForLabel(option.Label));
        widestCompact = std::max(widestCompact, m_ModeDropdown->WidthForLabel(option.CompactLabel));
    }
    // 0 until the controls have been laid out as text.
    if (widest <= 0.0f)
        return;

    // What the line holds besides the two controls that shrink: Session…, Send and the
    // margins between them, measured from where the visible controls start and end.
    float left = std::numeric_limits<float>::max();
    float right = 0.0f;
    for (const auto& child : m_InputControls->GetChildren())
    {
        if (child->HasClass("hidden") || child->GetLayoutWidth() <= 0.0f)
            continue;
        left = std::min(left, child->GetLayoutX());
        right = std::max(right, child->GetLayoutX() + child->GetLayoutWidth() +
                                    child->GetResolvedStyle().Layout.Margin.Right);
    }
    const ResolvedStyle& line = m_InputControls->GetResolvedStyle();
    ModeControlFit fit;
    fit.WholeLabelPx = std::min(std::ceil(widest), width.Value);
    fit.CompactLabelPx = std::min(std::ceil(widestCompact), width.Value);
    fit.OthersPx = right - left - m_ModeDropdown->GetLayoutWidth() - m_ProviderButton->GetLayoutWidth();
    fit.AvailablePx = m_InputControls->GetLayoutWidth() - line.Layout.Padding.Left - line.Layout.Padding.Right;
    fit.ProviderMinimumPx = MinWidthPx(*m_ProviderButton);
    fit.Stacked = m_InputStacked;

    const ModeControlLayout layout = ModeControlLayoutFor(fit);
    if (layout.Compact != m_ModeCompact)
    {
        m_ModeCompact = layout.Compact;
        ShowModeLabels(m_ModeDropdown->GetSelectedIndex());
    }
    const std::optional<float>& minimum = layout.MinimumPx;
    const auto current = m_ModeDropdown->Style().Get(Style::MinWidth);
    if (minimum)
    {
        if (current && current->IsPx() && std::fabs(current->Value - *minimum) <= 0.5f)
            return;
        m_ModeDropdown->Style().Set(Style::MinWidth, StyleLength::Px(*minimum));
    }
    else
    {
        // Back to the stylesheet's minimum.
        if (!current)
            return;
        m_ModeDropdown->Style().Reset(Style::MinWidth);
    }
    m_ModeDropdown->MarkDirty(UIElement::StyleDirty | UIElement::LayoutDirty);
}

void PromptPanel::RefreshContinuedRow()
{
    if (!m_ContinuedRow || !m_HistoryEmpty)
        return;
    // Checked every frame; the row's text is built only when the session changes.
    const auto& continued = Controller().ContinuedSession();
    const std::string_view continuedId = continued ? std::string_view(continued->Id) : std::string_view();
    if (continuedId == m_ContinuedId)
        return;
    m_ContinuedId = continuedId;
    m_ContinuedText = continued ? ContinuedSessionText(*continued) : std::string();
    m_ContinuedRow->SetText(m_ContinuedText);
    if (m_ContinuedText.empty())
        m_ContinuedRow->AddClass("hidden");
    else
        m_ContinuedRow->RemoveClass("hidden");
    // A continued conversation is not empty, so the empty-conversation hint goes.
    if (m_ContinuedText.empty() && Controller().GetConversation().Messages().empty())
        m_HistoryEmpty->RemoveClass("hidden");
    else
        m_HistoryEmpty->AddClass("hidden");
}

bool PromptPanel::NavigatePromptRecall(int direction)
{
    if (!m_PromptText || m_PromptRecall.empty() || direction == 0)
        return false;

    if (m_PromptRecallCursor < 0)
    {
        m_PromptRecallDraft = m_PromptText->GetValue();
        m_PromptRecallCursor = static_cast<int>(m_PromptRecall.size());
    }

    m_PromptRecallCursor = std::clamp(m_PromptRecallCursor + direction, 0, static_cast<int>(m_PromptRecall.size()));
    if (m_PromptRecallCursor == static_cast<int>(m_PromptRecall.size()))
        m_PromptText->SetValue(m_PromptRecallDraft);
    else
        m_PromptText->SetValue(m_PromptRecall[static_cast<std::size_t>(m_PromptRecallCursor)]);

    return true;
}

void PromptPanel::SubmitPrompt()
{
    if (!m_PromptText)
        return;
    // Sending ends dictation: the prompt goes as it stands.
    if (m_SpeechInput && m_SpeechInput->IsRunning())
    {
        m_SendWhenDictationEnds = false;
        m_SpeechInput->Cancel();
        ShowDictationState(false, "Dictation stopped");
    }

    const std::string prompt = TrimWhitespace(m_PromptText->GetValue());
    if (prompt.empty())
    {
        SetStatus("Enter a prompt first");
        return;
    }

    const std::string providerId = AiAssistantSettings::Provider();
    FollowProvider(providerId);
    // A prompt that must wait for its files, or whose files the connection cannot send, stays
    // with its files.
    if (const std::string refusal = m_FileStrip ? m_FileStrip->SendRefusal() : ""; !refusal.empty())
    {
        SetStatus(refusal);
        return;
    }
    std::vector<PromptFile> files = m_FileStrip ? m_FileStrip->Files() : std::vector<PromptFile>();
    // The mark-ups the prompt names are read now, as they are when it is sent.
    MarkupTurnContext markups = MarkupContext::ForPrompt(prompt, Editor::EditorMarkupRequests::Get());
    // A prompt over the cap is refused whole and stays in the field to be shortened.
    if (!Controller().Send(prompt, SentMarkups{std::move(markups.Text), std::move(markups.Mentions)},
                           std::move(files), AiAssistantSettings::Model(providerId),
                           AiAssistantSettings::Effort(providerId)))
    {
        SetStatus(PromptTooLongStatus(prompt.size()));
        return;
    }
    if (!markups.Notice.empty())
        SetStatus(markups.Notice);

    if (m_PromptRecall.empty() || m_PromptRecall.back() != prompt)
        m_PromptRecall.push_back(prompt);
    m_PromptRecallCursor = -1;
    m_PromptRecallDraft.clear();
    m_PromptText->SetValue("");
    if (m_FileStrip)
        m_FileStrip->Clear();
    UpdateConversation();
}

void PromptPanel::StopTurns()
{
    Controller().Stop();
    UpdateConversation();
}

void PromptPanel::RetryTurn(size_t messageIndex)
{
    Controller().Retry(messageIndex);
    // SyncRows refreshes only rows whose message can still change; a retried reply
    // is finished but now reads "Retried below".
    const auto messages = Controller().GetConversation().Messages();
    if (messageIndex < m_Rows.size() && messageIndex < messages.size())
        m_Rows[messageIndex]->Show(RowModelAt(messageIndex), LocalTimeOfDay(messages[messageIndex].Time));
    UpdateConversation();
}

void PromptPanel::AnswerCall(uint64_t requestId, AssistantAnswer answer)
{
    // The call runs, or is declined, at the editor's next update; its row follows.
    Controller().Answer(requestId, answer);
}

bool PromptPanel::FocusWaitingAnswer()
{
    UIManager* ui = GetOwnerManager();
    if (!ui)
        return false;
    for (auto row = m_Rows.rbegin(); row != m_Rows.rend(); ++row)
    {
        if (UIElement* allow = (*row)->AnswerFocus())
        {
            ui->FocusElement(allow);
            return true;
        }
    }
    return false;
}

AgentConversationRowModel PromptPanel::RowModelAt(size_t messageIndex)
{
    const Conversation& conversation = Controller().GetConversation();
    const std::span<const ConversationMessage> messages = conversation.Messages();
    AgentConversationRowModel row = AgentConversationRowModel::From(
        messages[messageIndex], Controller().Actions(), conversation.TurnOf(messageIndex), Controller().UndoHistory());
    // A reply offers the actions shown for the prompt it answers.
    if (messageIndex > 0 && row.ShowsReplyActions)
        row.ReplyActions = ReplyActionsFor(messages[messageIndex - 1]);
    return row;
}

void PromptPanel::ClearSession()
{
    m_InputPaneManualHeightPx = 0.0f;
    Controller().NewConversation();
    // The next turn of each local session starts a new conversation.
    AgentSessionState::Get().ForgetSessions();
    UpdateConversation();
    SetStatus("New conversation");
}

void PromptPanel::OnSessionChosen(const AgentSessionChoice& choice)
{
    if (choice.Choice == AgentSessionChoice::Kind::NewSession)
    {
        ClearSession();
        return;
    }
    m_InputPaneManualHeightPx = 0.0f;
    Controller().ContinueSession(choice.Session);
    UpdateConversation();
}

bool PromptPanel::RunReplyAction(const AgentReplyAction& action, size_t messageIndex)
{
    const auto messages = Controller().GetConversation().Messages();
    if (messageIndex >= messages.size())
        return false;
    if (messageIndex == 0)
        return false;
    const AgentReplyOutcome outcome = action.Run(messages[messageIndex], messages[messageIndex - 1]);
    if (!outcome.Status.empty())
        SetStatus(outcome.Status);
    return outcome.Acted;
}

void PromptPanel::TakePrefill()
{
    // Left waiting until the layout is bound: a panel the action opens is laid out before then.
    if (!m_PromptText)
        return;
    const std::string text = AiAssistantPanelService::TakePrefill();
    if (text.empty())
        return;
    std::string value = m_PromptText->GetValue();
    if (!value.empty() && !std::isspace(static_cast<unsigned char>(value.back())))
        value += ' ';
    value += text;
    m_PromptText->SetValue(value);
    const int caret = static_cast<int>(value.size());
    m_PromptText->SetSelection(caret, caret);
    if (UIManager* ui = GetOwnerManager())
        ui->FocusElement(m_PromptText);
}

void PromptPanel::RemoveRows()
{
    for (AgentConversationRow* row : m_Rows)
        m_HistoryList->RemoveChild(row);
    m_Rows.clear();
    m_RowRevisions.clear();
    m_FirstLiveRow = 0;
    m_SelectedRow = SIZE_MAX;
}

// One row per message: new messages append a row, and only rows whose message can
// still change (queued or streaming) are refreshed.
void PromptPanel::SyncRows()
{
    UIManager* ui = GetOwnerManager();
    if (!m_HistoryList || !ui)
        return;
    if (UIElement::IsInEventDispatch())
    {
        PostSafeAction([this]() { SyncRows(); });
        return;
    }

    const Conversation& conversation = Controller().GetConversation();
    const auto messages = conversation.Messages();
    if (messages.size() < m_Rows.size())
        RemoveRows();

    const size_t previousRowCount = m_Rows.size();
    while (m_Rows.size() < messages.size())
    {
        const size_t index = m_Rows.size();
        auto row = std::make_unique<AgentConversationRow>(
            index, [this] { StopTurns(); }, [this, index] { RetryTurn(index); },
            [this, index](const AgentReplyAction& action) { return RunReplyAction(action, index); },
            [this](uint64_t requestId, AssistantAnswer answer) { AnswerCall(requestId, answer); },
            [this, index] { Controller().UndoTurn(Controller().GetConversation().TurnOf(index)); },
            [this](const std::string& token) { SetStatus(FrameMarkupChip(token)); });
        if (!row->Build(*ui))
            break;
        row->SetCallsStacked(m_HistoryNarrow);
        row->RegisterEventHandler(kEventMouseDown, [this, index](UIEvent& event)
        {
            if (event.Button == 0)
                SelectRow(index);
        });
        m_Rows.push_back(row.get());
        m_HistoryList->AddChild(std::move(row));
    }

    // A finished reply's calls can still change (a waiting call cancelled by Stop, a step
    // undone), so a change of the calls refreshes the rows whose turn's records or undo
    // steps moved; a live row refreshes every time.
    m_ActionsRevision = Controller().ActionsRevision();
    m_RowRevisions.resize(m_Rows.size());
    for (size_t index = 0; index < m_Rows.size(); ++index)
    {
        const AgentActionsRevision revision = Controller().TurnRevision(conversation.TurnOf(index));
        if (index < m_FirstLiveRow && revision == m_RowRevisions[index])
            continue;
        m_RowRevisions[index] = revision;
        m_Rows[index]->Show(RowModelAt(index), LocalTimeOfDay(messages[index].Time));
    }
    while (m_FirstLiveRow < m_Rows.size() && IsFinished(messages[m_FirstLiveRow]))
        ++m_FirstLiveRow;

    if (messages.empty() && m_ContinuedText.empty())
        m_HistoryEmpty->RemoveClass("hidden");
    else
        m_HistoryEmpty->AddClass("hidden");
    m_RowsRevision = conversation.Revision();

    // Follow a new message, and a streaming reply while the view is at the end;
    // a user who scrolled up to read stays where they are.
    const bool atEnd = m_HistoryScroll && m_HistoryScroll->GetScrollY() + m_HistoryScroll->GetViewportHeight() >=
                                              m_HistoryScroll->GetContentHeight() - 2.0f;
    if (m_Rows.size() != previousRowCount || atEnd)
        m_ScrollHistoryToBottomPending = true;
    UpdateStatus();
}

void PromptPanel::UpdateStatus()
{
    m_SetupNotice->Show(SetupWatch().GetState(), SetupWatch().Problem(), SetupWatch().CheckSetupLeads());
    const auto messages = Controller().GetConversation().Messages();
    // Only a local session runs a check before its first turn; a message API answers at once.
    const std::shared_ptr<CliSessionProvider> session =
        AgentSessionState::Get().SessionProvider(AiAssistantSettings::Provider());
    const bool setupChecked = !session || session->SetupChecked();
    if (m_StatusLabel)
        m_StatusLabel->SetTooltip(messages.empty() && m_ProviderState.Dot == EditorUI::StatusDot::State::Idle
                                      ? kNotCheckedTooltip
                                      : "");
    // The provider and its state, in the words of the settings page.
    if (messages.empty())
    {
        SetStatus(m_ProviderState.StatusLine);
        return;
    }
    const auto actions = Controller().Actions();
    const bool asks = std::any_of(actions.begin(), actions.end(), [](const AssistantAction& action) {
        return action.State == AssistantActionState::Waiting && action.WaitingFor == AssistantWaitReason::Answer;
    });
    if (asks)
    {
        SetStatus("Waiting for your answer (Ctrl+Enter goes to it)");
        return;
    }
    const auto queued = std::count_if(messages.begin(), messages.end(),
                                      [](const ConversationMessage& message)
                                      { return message.Status == MessageStatus::Queued; });
    const ConversationMessage* running = nullptr;
    for (const ConversationMessage& message : messages)
        if (message.Status == MessageStatus::InProgress)
            running = &message;
    // A running turn checks a local session first; a queued one waits for the tools answer.
    if ((running && !setupChecked) || (!running && queued > 0 && Controller().ActingCheckRunning()))
    {
        SetStatus(kCheckingSetupStatus);
        return;
    }
    if (running)
    {
        SetStatus(queued > 0 ? "Generating... (" + std::to_string(queued) + " queued; Esc stops all)"
                             : "Generating... (Esc stops)");
        return;
    }
    switch (messages.back().Status)
    {
    case MessageStatus::Complete:
        SetStatus(messages.back().Truncated ? "Reply complete (truncated at 64 KB)" : "Reply complete");
        break;
    case MessageStatus::Failed:
        SetStatus(FailedReplyStatus(messages.back(), Controller().SessionWasLost()));
        break;
    case MessageStatus::Stopped:
    case MessageStatus::Cancelled:
        SetStatus("Stopped");
        break;
    case MessageStatus::Queued:
    case MessageStatus::InProgress:
        SetStatus("Generating...");
        break;
    }
}

void PromptPanel::OnPostLayout()
{
    AssetBoundDockPanel::OnPostLayout();
    UpdateConversation();
    FitModeControl();
    // Before the height reconcile below, which counts the controls' own line when stacked.
    UpdateInputStacking();
    UpdateHistoryNarrow();

    // Center the complete text block when the user has made the input taller
    // than its content. Pin its height too: TextArea otherwise retains the
    // height of an earlier, longer prompt after that prompt is cleared.
    if (m_PromptText && m_PromptInputScroll)
    {
        // The layout binds before font metrics are available. Reconcile the
        // initial pane height once layout resolves them, just as typing does.
        const float paneHeight = std::max(PromptInputPaneHeightForLines(PromptInputVisualLineCount()),
                                          m_InputPaneManualHeightPx);
        if (!m_InputResizeDragging && std::fabs(m_InputPaneHeightPx - paneHeight) > 0.5f)
            ApplyPromptInputPaneHeight(paneHeight);

        const float viewport = m_PromptInputScroll->GetViewportHeight();
        const float textHeight = static_cast<float>(PromptInputVisualLineCount()) * PromptInputLineAdvancePx();
        if (viewport > 0.0f)
        {
            const float padding = std::max(10.0f, (viewport - textHeight) * 0.5f);
            const auto oldPadding = m_PromptText->Style().Get(Style::PaddingTop);
            if (!oldPadding || !oldPadding->IsPx() || std::fabs(oldPadding->Value - padding) > 0.25f)
            {
                m_PromptText->Style()
                    .Set(Style::PaddingTop, StyleLength::Px(padding))
                    .Set(Style::PaddingBottom, StyleLength::Px(padding));
                m_PromptText->MarkDirty(StyleDirty | LayoutDirty | VisualDirty);
            }
            const float contentHeight = textHeight + 2.0f * padding;
            PinHeightPx(*m_PromptText, contentHeight);
            m_PromptInputScroll->SetContentSize(m_PromptInputScroll->GetViewportWidth(), contentHeight);
        }
        UpdatePromptPlaceholderVisibility(m_PromptText->GetValue());
    }

    if (!m_HistoryScroll)
        return;

    // TextArea::OnPostLayout grows its own height override to fit wrapped text
    // and never shrinks, so leaving a row's text to self-size makes the row chase
    // it upward every pass. Each row pins its text to the height its wrapped line
    // count implies, which is what stops the growth; every row, because a panel
    // resize rewraps finished messages too.
    bool settling = false;
    for (AgentConversationRow* row : m_Rows)
        settling = row->FitHeight() || settling;

    // Scrolling mid-settle clamps short of the end, so wait for the heights to
    // stop moving before jumping to the newest message.
    if (!settling && m_ScrollHistoryToBottomPending)
    {
        m_ScrollHistoryToBottomPending = false;
        m_HistoryScroll->SetScrollY(m_HistoryScroll->GetContentHeight());
        RefreshHistoryTextVisuals();
    }
}

// The microphone beside Send, where the platform offers speech input (Platform::SpeechInput);
// elsewhere it stays hidden. A click starts dictation into the prompt and a second click stops it,
// or, with Hold the microphone to speak, a press starts and the release stops. Its right-click
// menu holds the two dictation settings.
void PromptPanel::BindMicButton(PromptMicButton* button)
{
    m_MicButton = button;
    if (!m_MicButton || !Platform::SpeechInput::IsAvailable())
        return;
    m_SpeechInput = std::make_unique<Platform::SpeechInput>();
    m_MicButton->RemoveClass("hidden");
    m_MicButton->SetTooltip("Dictate the prompt. Right-click for hold to speak and send when it stops.");
    m_MicButton->SetOnClick([this](UIEvent&)
    {
        if (m_SpeechInput->IsRunning())
            StopDictationFromMic();
        else
            StartDictation();
    });
    m_MicButton->SetHold([] { return AiAssistantSettings::HoldToSpeak(); }, [this] { StartDictation(); },
                         [this] { StopDictationFromMic(); });
    m_MicButton->AddManipulator(ContextMenuManipulator::Create({
        {.Path = "Hold to speak",
         .OnActivate = [] { AiAssistantSettings::SetHoldToSpeak(!AiAssistantSettings::HoldToSpeak()); },
         .State = [] { return ContextMenuManipulator::ItemState{.Checked = AiAssistantSettings::HoldToSpeak()}; }},
        {.Path = "Send when the microphone stops",
         .OnActivate = [] { AiAssistantSettings::SetSendWhenMicStops(!AiAssistantSettings::SendWhenMicStops()); },
         .State = [] { return ContextMenuManipulator::ItemState{.Checked = AiAssistantSettings::SendWhenMicStops()}; }},
    }));
}

// The microphone stopped by the user: with Send when the microphone stops, the prompt goes once
// the last words arrive (ShowDictationState).
void PromptPanel::StopDictationFromMic()
{
    if (!m_SpeechInput || !m_SpeechInput->IsRunning())
        return;
    m_SendWhenDictationEnds = AiAssistantSettings::SendWhenMicStops();
    m_SpeechInput->Finish();
}

void PromptPanel::StartDictation()
{
    if (!m_SpeechInput || !m_PromptText || m_SpeechInput->IsRunning())
        return;
    m_SendWhenDictationEnds = false;
    // The dictated words follow whatever the prompt already holds.
    m_DictationBase = m_PromptText->GetValue();
    if (!m_DictationBase.empty() && m_DictationBase.back() != ' ' && m_DictationBase.back() != '\n')
        m_DictationBase += ' ';
    m_DictationSkippedWords = 0;
    m_LastDictation.clear();
    Platform::SpeechInput::Callbacks callbacks;
    callbacks.Transcript = [this](const std::string& transcript) { ApplyDictation(transcript); };
    callbacks.State = [this](bool listening, const std::string& message) { ShowDictationState(listening, message); };
    callbacks.Levels = [this](const Platform::SpeechInput::LevelArray& levels) { ShowSpeechLevels(levels); };
    m_SpeechInput->Start(std::move(callbacks));
}

// The transcript is the whole session so far; words of text cleared since are skipped.
void PromptPanel::ApplyDictation(const std::string& transcript)
{
    if (!m_PromptText)
        return;
    m_LastDictation = transcript;
    const std::string text = m_DictationBase + DictationTextAfterWords(transcript, m_DictationSkippedWords);
    m_SettingPromptText = true;
    m_PromptText->SetValue(text);
    const int caret = static_cast<int>(text.size());
    m_PromptText->SetSelection(caret, caret);
    m_SettingPromptText = false;
}

// The prompt was cleared while dictation listens: keep listening, and let only the words
// spoken from now on reach the empty field.
void PromptPanel::RestartDictationText()
{
    if (!m_SpeechInput || !m_SpeechInput->IsRunning())
        return;
    m_DictationBase.clear();
    m_DictationSkippedWords = CountDictationWords(m_LastDictation);
}

// The user typed while dictation listens: the field is theirs again, so the session ends at
// once with no late transcript, and the microphone shows it stopped.
void PromptPanel::AbandonDictation()
{
    if (!m_SpeechInput || !m_SpeechInput->IsRunning())
        return;
    m_SendWhenDictationEnds = false;
    m_SpeechInput->Cancel();
    ShowDictationState(false, "Dictation stopped: you typed in the prompt");
}

void PromptPanel::ShowDictationState(bool listening, const std::string& message)
{
    if (m_MicButton)
    {
        if (listening)
            m_MicButton->AddClass("listening");
        else
            m_MicButton->RemoveClass("listening");
    }
    for (UIElement* group : m_SpeechLevelGroups)
    {
        if (!group)
            continue;
        if (listening)
            group->RemoveClass("idle");
        else
            group->AddClass("idle");
    }
    if (!listening)
        ShowSpeechLevels({});
    SetStatus(message);
    if (listening || !m_SendWhenDictationEnds)
        return;
    m_SendWhenDictationEnds = false;
    SubmitPrompt();
}

void PromptPanel::BindFiles(UIElement* strip, UIElement* stripScroll, UIElement* stripDropArea, UIElement* inputRow,
                            Button* attach)
{
    m_FileStrip = dynamic_cast<PromptFileStrip*>(strip);
    auto* scroll = dynamic_cast<ScrollView*>(stripScroll);
    auto* stripZone = dynamic_cast<PromptFileDropZone*>(stripDropArea);
    auto* inputZone = dynamic_cast<PromptFileDropZone*>(inputRow);
    if (!m_FileStrip || !scroll || !stripZone || !inputZone || !attach)
    {
        m_FileStrip = nullptr;
        Logger::Log::Error("AI Assistant panel layout is missing its file strip, its scroller, one of its two drop "
                           "zones or its + button");
        return;
    }
    // A strip taller than its scroller's maximum height scrolls.
    MoveIntoScrollContent(*scroll, m_FileStrip);
    ConfigurePromptScrollView(*scroll, false);
    m_FileStrip->Bind(*scroll, EngineCore::GetInstance().GetJobSystem(),
                      Editor::GetCurrentEditorProjectPaths().projectRoot,
                      Editor::CaptureOutputDirectory() / kPastedImageFolder, PickPromptFiles,
                      Platform::ReadClipboardImage, [this](const std::string& text) { SetStatus(text); });
    m_FileStrip->FollowConnection(CapabilitiesOf(AiAssistantSettings::Provider()));
    PromptFileDropZone::JoinDropArea(*inputZone, *stripZone, *m_FileStrip);
    if (m_PromptText)
        m_PromptText->SetOnPasteWithoutText([this]() { return m_FileStrip->PasteImage(); });
    attach->SetTooltip("Add files to the prompt: images the model sees, and text files it reads");
    // The system dialog opens once the click is handled, not inside it.
    attach->SetOnClick([this](UIEvent&) { PostSafeAction([this]() { m_FileStrip->Pick(); }); });
}

// The level meter's two halves sit beside the microphone and exist only where it does: idle
// (space kept, nothing drawn) until a dictation session reports that it listens.
void PromptPanel::BindSpeechLevels(UIElement* left, UIElement* right)
{
    m_SpeechLevelGroups = {left, right};
    if (!m_SpeechInput)
        return;
    size_t bar = 0;
    for (UIElement* group : m_SpeechLevelGroups)
    {
        if (!group)
            continue;
        group->RemoveClass("hidden");
        group->AddClass("idle");
        for (const auto& child : group->GetChildren())
            if (bar < m_SpeechLevelBars.size())
                m_SpeechLevelBars[bar++] = child.get();
    }
}

// Bar height from a level in [0, 1]: kSpeechBarMinPx at silence, up to a peak that grows
// toward the microphone, so the bars beside it rise highest.
void PromptPanel::ShowSpeechLevels(const Platform::SpeechInput::LevelArray& levels)
{
    constexpr float kSpeechBarMinPx = 2.0f;
    constexpr float kSpeechBarPeakPx = 14.0f;
    constexpr float kSpeechBarPeakStepPx = 2.0f;
    const size_t half = m_SpeechLevelBars.size() / 2;
    for (size_t i = 0; i < m_SpeechLevelBars.size(); ++i)
    {
        UIElement* bar = m_SpeechLevelBars[i];
        if (!bar)
            continue;
        const size_t towardMic = i < half ? i : m_SpeechLevelBars.size() - 1 - i;
        const float peak = kSpeechBarPeakPx + kSpeechBarPeakStepPx * static_cast<float>(towardMic);
        const float height = kSpeechBarMinPx + (peak - kSpeechBarMinPx) * levels[i];
        PinHeightPx(*bar, height);
    }
}

// The size slider at the end of the status line: the conversation's text size in px.
void PromptPanel::BuildTextSizeSlider(UIElement* host)
{
    if (!host)
        return;
    auto slider = std::make_unique<EditorUI::ItemSizeSlider>(
        EditorUI::ItemSizeSlider::Subject{"Text size", "the conversation", "changes its text size"});
    m_TextSizeSlider = slider.get();
    m_TextSizeSlider->SetMin(AiAssistantSettings::kDefaultTextSizePx);
    m_TextSizeSlider->SetMax(AiAssistantSettings::kMaxTextSizePx);
    m_TextSizeSlider->SetStep(kTextSizeStepPx);
    m_TextSizeSlider->SetValueWithoutNotify(AiAssistantSettings::TextSize());
    m_TextSizeSlider->SetOnValueChanging([this](const float& px) { ApplyTextSize(px); });
    m_TextSizeSlider->SetOnValueChanged([this](const float& px)
    {
        ApplyTextSize(px);
        AiAssistantSettings::SetTextSize(px);
    });
    m_TextSizeSlider->SetOnResizeGesture([this](float scrollY) { StepTextSize(scrollY); });
    host->AddChild(std::move(slider));
    ApplyTextSize(AiAssistantSettings::TextSize());
}

// One slider step per wheel notch; wheel up (a negative scrollY) makes the text bigger.
void PromptPanel::StepTextSize(float scrollY)
{
    if (!m_TextSizeSlider)
        return;
    const float step = scrollY < 0.0f ? kTextSizeStepPx : -kTextSizeStepPx;
    const float px = std::clamp(m_TextSizeSlider->GetValue() + step, AiAssistantSettings::kDefaultTextSizePx,
                                AiAssistantSettings::kMaxTextSizePx);
    m_TextSizeSlider->SetValueWithoutNotify(px);
    ApplyTextSize(px);
    AiAssistantSettings::SetTextSize(px);
}

// The conversation's text scale over its default size, the custom property every conversation
// font size in PromptPanel.css multiplies by.
void PromptPanel::ApplyTextSize(float px)
{
    const float scale = px / AiAssistantSettings::kDefaultTextSizePx;
    if (scale == m_TextScale)
        return;
    m_TextScale = scale;
    Style().SetCustomNumber("--prompt_text_scale"_sid, scale);
    MarkDirtySubtree(StyleDirty | LayoutDirty | VisualDirty);
}

void PromptPanel::RefreshHistoryTextVisuals()
{
    for (AgentConversationRow* row : m_Rows)
        row->RefreshTextVisuals();
}

void PromptPanel::OnHistoryKeyDown(UIEvent& e)
{
    if (m_Rows.empty())
        return;
    if (e.Key == Input::kKeyCode_Up)
    {
        SelectRowByOffset(-1);
        e.Stop();
    }
    else if (e.Key == Input::kKeyCode_Down)
    {
        SelectRowByOffset(1);
        e.Stop();
    }
}

void PromptPanel::SelectRowByOffset(int offset)
{
    if (m_Rows.empty() || offset == 0)
        return;
    const int last = static_cast<int>(m_Rows.size()) - 1;
    const int target = m_SelectedRow >= m_Rows.size()
        ? (offset < 0 ? last : 0)
        : std::clamp(static_cast<int>(m_SelectedRow) + offset, 0, last);
    SelectRow(static_cast<size_t>(target));
    ScrollRowIntoView(m_SelectedRow);
}

// The selected row (a click, or Up and Down in the history) is the one row drawn with the
// accent outline.
void PromptPanel::SelectRow(size_t rowIndex)
{
    if (m_SelectedRow < m_Rows.size())
        m_Rows[m_SelectedRow]->RemoveClass("selected");
    m_SelectedRow = rowIndex;
    if (m_SelectedRow < m_Rows.size())
        m_Rows[m_SelectedRow]->AddClass("selected");
}

void PromptPanel::ScrollRowIntoView(size_t rowIndex)
{
    if (!m_HistoryScroll || !m_HistoryList || rowIndex >= m_Rows.size())
        return;
    const AgentConversationRow* row = m_Rows[rowIndex];
    const float rowTop = row->GetLayoutY() - m_HistoryList->GetLayoutY();
    const float rowBottom = rowTop + row->GetLayoutHeight();
    const float viewTop = m_HistoryScroll->GetScrollY();
    const float viewHeight = m_HistoryScroll->GetViewportHeight();
    if (rowTop < viewTop)
        m_HistoryScroll->SetScrollY(rowTop);
    else if (rowBottom > viewTop + viewHeight)
        m_HistoryScroll->SetScrollY(rowBottom - viewHeight);
}

void PromptPanel::UpdatePromptPlaceholderVisibility(const std::string& value)
{
    if (m_PromptPlaceholder)
    {
        if (value.empty())
            m_PromptPlaceholder->RemoveClass("prompt-panel-placeholder-hidden");
        else
            m_PromptPlaceholder->AddClass("prompt-panel-placeholder-hidden");
    }
    if (m_ClearPromptButton)
    {
        if (value.empty())
            m_ClearPromptButton->AddClass("prompt-panel-input-clear-hidden");
        else
            m_ClearPromptButton->RemoveClass("prompt-panel-input-clear-hidden");
    }
}

// A status that explains itself has no tooltip; the one state that needs it sets it after this.
void PromptPanel::SetStatus(const std::string& text)
{
    if (!m_StatusLabel)
        return;
    m_StatusLabel->SetText(text);
    m_StatusLabel->SetTooltip({});
}

} // namespace GameEngine
