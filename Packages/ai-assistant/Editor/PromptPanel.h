#pragma once

#include "AgentConversationController.h"
#include "AgentSetupWatch.h"
#include "AssistantActionLedger.h"
#include "ProviderButton/ProviderButtonState.h"

#include "Platform/SpeechInput.h"
#include "UI/AssetBoundDockPanel.h"
#include "UI/UIManagerRef.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{

class AgentConversationController;
class AgentConversationRow;
class AgentSetupNotice;
class AgentSessionPicker;
class MarkupTokenPicker;
class Button;
class Dropdown;
class Label;
class ScrollView;
class PromptFileStrip;
class PromptMicButton;
class PromptTextArea;
class ProviderButton;
class ProviderMenu;
namespace EditorUI
{
class ItemSizeSlider;
}
struct AgentConversationRowModel;
struct AgentReplyAction;
struct AgentSessionChoice;
struct ConversationMessage;
struct UIEvent;
class UIElement;

/// The AI Assistant panel: the view of one conversation, which an AgentConversationController owns.
/// It sends what the user types, shows one AgentConversationRow per message and follows the chosen
/// provider.
class PromptPanel final : public Editor::AssetBoundDockPanel
{
public:
    PromptPanel();
    ~PromptPanel() override;

    void OnPostLayout() override;

private:
    void OnLayoutBound() override;
    /// m_Controller and m_SetupWatch, made on first use: a host without the engine's job system can still
    /// make the panel.
    AgentConversationController& Controller();
    AgentSetupWatch& SetupWatch();

    void SubmitPrompt();
    void StopTurns();
    void RetryTurn(size_t messageIndex);
    void ClearSession();
    void OnSessionChosen(const AgentSessionChoice& choice);
    void FollowProvider(const std::string& providerId);
    /// The provider button, its menu and the status line follow the chosen provider's state
    /// (m_ProviderState); they are rebuilt only when what decides it changed.
    void RefreshProviderButton();
    /// Check setup in the menu and the notice: the program, its login and the editor's tools, or
    /// the key's request, with a program installed since found.
    void CheckSetup();
    void SyncModeControl();
    void FitModeControl();
    /// Gives m_ModeDropdown m_ModeOptions with their whole or compact labels (m_ModeCompact),
    /// `selected` chosen, without reporting a change.
    void ShowModeLabels(int selected);
    void RefreshContinuedRow();
    // Runs `action` on the reply at `messageIndex`; whether it acted (AgentReplyOutcome::Acted).
    bool RunReplyAction(const AgentReplyAction& action, size_t messageIndex);
    /// Adds the text AiAssistantPanelService holds to the end of the prompt and focuses it.
    void TakePrefill();
    void AnswerCall(uint64_t requestId, AssistantAnswer answer);
    bool FocusWaitingAnswer();
    AgentConversationRowModel RowModelAt(size_t messageIndex);
    void UpdateConversation();
    void SyncRows();
    void RemoveRows();
    /// The status line and the setup notice, both from the current state.
    void UpdateStatus();
    void RefreshHistoryTextVisuals();
    void OnHistoryKeyDown(UIEvent& e);
    void SelectRowByOffset(int offset);
    void SelectRow(size_t rowIndex);
    void BuildTextSizeSlider(UIElement* host);
    void BindMicButton(PromptMicButton* button);
    void StartDictation();
    void StopDictationFromMic();
    void ApplyDictation(const std::string& transcript);
    void RestartDictationText();
    void AbandonDictation();
    void ShowDictationState(bool listening, const std::string& message);
    void BindSpeechLevels(UIElement* left, UIElement* right);
    void BindFiles(UIElement* strip, UIElement* stripScroll, UIElement* stripDropArea, UIElement* inputRow,
                   Button* attach);
    void ShowSpeechLevels(const Platform::SpeechInput::LevelArray& levels);
    void StepTextSize(float scrollY);
    void ApplyTextSize(float px);
    void ScrollRowIntoView(size_t rowIndex);
    bool NavigatePromptRecall(int direction);
    void UpdatePromptPlaceholderVisibility(const std::string& value);
    void SetStatus(const std::string& text);
    float PromptInputLineAdvancePx() const;
    int PromptInputVisualLineCount() const;
    float PromptInputPaneHeightForLines(int lines) const;
    void AutoSizePromptInputPane();
    void UpdateInputStacking();
    void UpdateHistoryNarrow();
    void ApplyPromptInputPaneHeight(float heightPx);

    /// Read through Controller().
    std::unique_ptr<AgentConversationController> m_Controller;
    /// The provider's setup, looked at when the panel opens and when it changes. Read through SetupWatch().
    std::unique_ptr<AgentSetupWatch> m_SetupWatch;
    /// The notice above the prompt; UpdateStatus() shows it from SetupWatch()'s state.
    std::unique_ptr<AgentSetupNotice> m_SetupNotice;

    ProviderButton* m_ProviderButton = nullptr;
    // The provider button's menu, a child of the panel.
    ProviderMenu* m_ProviderMenu = nullptr;
    // What decides the chosen provider's state, as m_ProviderState last showed it.
    struct ProviderStateKey
    {
        std::string ProviderId;
        AgentSetupWatch::State Setup = AgentSetupWatch::State::Checking;
        AgentSetupWatch::ProblemKind Problem = AgentSetupWatch::ProblemKind::None;
        std::string ProblemText;
        std::string ActingRefusal;
        bool ActingCheckRunning = false;
        uint64_t ModelGeneration = UINT64_MAX;
    };
    ProviderStateKey m_ProviderStateKey;
    ProviderStateView m_ProviderState;
    // What the conversation's assistant may do; hidden for a provider without tools.
    Dropdown* m_ModeDropdown = nullptr;
    // The connection can call the editor's tools (ProviderCapabilities::CanActWithTools).
    bool m_ProviderActs = false;
    // What m_ModeDropdown shows: a mode id, or the reason the connection cannot act;
    // the control is rebuilt only when it changes.
    std::string m_ModeControlState;
    // One choice m_ModeDropdown offers now.
    struct ModeOption
    {
        std::string Value;
        std::string Label;
        std::string CompactLabel;
    };
    // The choices m_ModeDropdown offers now; FitModeControl() keeps the widest label whole, or
    // the widest compact label on a line too narrow for it.
    std::vector<ModeOption> m_ModeOptions;
    // m_ModeDropdown shows the compact labels.
    bool m_ModeCompact = false;
    // Set while ShowModeLabels() rebuilds the control, whose selection then reports a
    // change the user did not make.
    bool m_SyncingModeControl = false;
    Button* m_SessionButton = nullptr;
    std::unique_ptr<AgentSessionPicker> m_SessionPicker;
    std::unique_ptr<MarkupTokenPicker> m_MarkupPicker;
    // The first row of a conversation that continues a chosen session; hidden otherwise.
    Label* m_ContinuedRow = nullptr;
    // The session m_ContinuedRow describes and the text it shows; both empty while
    // it is hidden.
    std::string m_ContinuedId;
    std::string m_ContinuedText;
    // AiAssistantSettings::ProviderGeneration() the panel last followed.
    uint64_t m_ProviderGeneration = 0;
    PromptTextArea* m_PromptText = nullptr;
    ScrollView* m_HistoryScroll = nullptr;
    ScrollView* m_PromptInputScroll = nullptr;
    UIElement* m_HistoryList = nullptr;
    Label* m_HistoryEmpty = nullptr;
    UIElement* m_InputPane = nullptr;
    UIElement* m_InputRow = nullptr;
    UIElement* m_InputControls = nullptr;
    // The pane is too narrow for a kMinPromptFieldPx field beside the visible controls,
    // so the controls sit on a line of their own under the field.
    bool m_InputStacked = false;
    // The history list is narrower than kNarrowHistoryPx: call rows stack their parts.
    bool m_HistoryNarrow = false;
    Label* m_PromptPlaceholder = nullptr;
    Label* m_StatusLabel = nullptr;
    EditorUI::ItemSizeSlider* m_TextSizeSlider = nullptr;
    // The --prompt_text_scale the panel last set (PromptPanel.css); 0 before the first.
    float m_TextScale = 0.0f;
    PromptMicButton* m_MicButton = nullptr;
    // The level meter's two halves and its bars, left half first, in the order the
    // speech input reports its time slices.
    std::array<UIElement*, 2> m_SpeechLevelGroups{};
    std::array<UIElement*, Platform::SpeechInput::kLevelCount> m_SpeechLevelBars{};
    // Set when the user stops the microphone with Send when the microphone stops on.
    bool m_SendWhenDictationEnds = false;
    // Present only where the platform offers speech input.
    std::unique_ptr<Platform::SpeechInput> m_SpeechInput;
    // The prompt text that dictated words follow, and how many leading words of the session's
    // cumulative transcript belong to text the user has since cleared.
    std::string m_DictationBase;
    size_t m_DictationSkippedWords = 0;
    std::string m_LastDictation;
    // True while the panel itself writes the prompt, so the change is not read as typing.
    bool m_SettingPromptText = false;
    Button* m_SendButton = nullptr;
    Button* m_ClearPromptButton = nullptr;
    // The files for the next prompt, picked with + or dropped on the input row; null when the
    // layout lacks the strip.
    PromptFileStrip* m_FileStrip = nullptr;

    // One row per conversation message, same index.
    std::vector<AgentConversationRow*> m_Rows;
    // Rows before this index show a finished message and never change again.
    size_t m_FirstLiveRow = 0;
    // The conversation revision the rows show.
    uint64_t m_RowsRevision = 0;
    // The calls' revision (AgentConversationController::ActionsRevision) the rows show.
    AgentActionsRevision m_ActionsRevision;
    // What each row's calls showed when it was last refreshed (TurnRevision), same index.
    std::vector<AgentActionsRevision> m_RowRevisions;
    // The row Up/Down selected in the history; SIZE_MAX for none.
    size_t m_SelectedRow = SIZE_MAX;

    std::vector<std::string> m_PromptRecall;
    int m_PromptRecallCursor = -1;
    std::string m_PromptRecallDraft;

    bool m_ScrollHistoryToBottomPending = false;
    UIManagerRef m_RefreshManager;
    uint64_t m_RefreshToken = 0;
    float m_InputPaneHeightPx = 64.0f;
    float m_InputResizeStartMouseY = 0.0f;
    float m_InputResizeStartHeightPx = 64.0f;
    bool m_InputResizeDragging = false;
    // Height the user dragged the splitter to; 0 until they do. Auto-grow treats
    // it as a floor so typing never undoes a manual resize.
    float m_InputPaneManualHeightPx = 0.0f;
};

} // namespace GameEngine
