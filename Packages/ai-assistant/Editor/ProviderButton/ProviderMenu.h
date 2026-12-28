#pragma once

#include "AiAssistantSettings.h"
#include "ProviderButton/ProviderButtonState.h"
#include "Providers/CliSessionProvider.h"

#include "UI/Interaction/DismissablePopup.h"
#include "UI/UIElement.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{
class AgentSetupWatch;
class Button;
class Dropdown;
class Label;
class ProviderButton;
class Slider;
class TextField;
struct UIEvent;
namespace EditorUI
{
class StatusDot;
}

/// The provider button's menu (ProviderMenu.uxml). Opening it starts no program and sends no request:
/// a CLI provider that is not chosen gets a file and PATH look, and the API-key provider shows Ready
/// only after a check or a turn of this run passed. Add it to the panel, then Build().
class ProviderMenu final : public UIElement, public DismissablePopup
{
public:
    /// `jobs` and `searchRoots` run the looks of the providers that are not chosen; `checkSetup`
    /// runs the panel's Check setup.
    ProviderMenu(ProviderButton& button, JobSystem::WorkStealingThreadPool& jobs, CliSessionProvider::SearchRoots searchRoots,
                 std::function<void()> checkSetup);
    ~ProviderMenu() override;

    /// Instantiates the menu's layout and one row per provider; false, with the reason in the log,
    /// when the package's layouts are missing.
    bool Build(UIManager& ui);

    void OnOwnerManagerChanged(UIManager* owner) override { UpdatePopupRegistration(owner); }
    bool IsPopupOpen() const override { return m_Open; }
    void DismissPopup() override { Close(); }

    /// The chosen provider and its state as the button shows them: its row and the state row read them.
    void ShowState(const std::string& providerId, const ProviderStateView& state);
    /// Once per frame while open: takes the looks' results, follows a model or an effort chosen on
    /// the settings page, and keeps the menu above the button when the panel's layout moved it.
    void Update();
    /// Opens the menu with the keyboard on the chosen provider's row.
    void Open();

private:
    struct Row;

    void Close();
    void AddRow(UIManager& ui, const AiAssistantSettings::ProviderChoice& choice);
    void StartLooks();
    ProviderStateView RowState(const Row& row) const;
    void RefreshRows();
    void RefreshStateRow();
    void RefreshModel();
    void RefreshModelOptions();
    void Highlight(size_t index);
    void Pick(size_t index);
    void PickByPointer(size_t index);
    void OnListKey(UIEvent& e);
    void OnModelChosen(const std::string& modelId);
    void OnCodexModelCommitted();
    void OnEffortMoved(float stop, bool commit);
    void OpenSettings();
    void Place();

    ProviderButton& m_Button;
    JobSystem::WorkStealingThreadPool& m_Jobs;
    CliSessionProvider::SearchRoots m_SearchRoots;
    std::function<void()> m_CheckSetup;
    bool m_Open = false;
    std::string m_ChosenId;
    ProviderStateView m_ChosenState;
    std::vector<Row> m_Rows;
    // The row Up and Down move to and Enter picks.
    size_t m_Highlighted = 0;
    // The provider the model and effort rows show, and AiAssistantSettings::ModelGeneration() they showed.
    std::string m_ModelProvider;
    uint64_t m_ModelGeneration = UINT64_MAX;
    // Set while RefreshModel() writes the controls, whose callbacks then report a change the user did not make.
    bool m_Refreshing = false;
    // The labels m_ModelDropdown's options show; its rows are rebuilt only when they change.
    std::vector<std::string> m_ModelLabels;
    UIElement* m_Panel = nullptr;
    UIElement* m_List = nullptr;
    Dropdown* m_ModelDropdown = nullptr;
    TextField* m_CodexModel = nullptr;
    UIElement* m_EffortRow = nullptr;
    Slider* m_EffortSlider = nullptr;
    Label* m_EffortValue = nullptr;
    // The row naming the slider's two ends, under its track.
    UIElement* m_EffortEnds = nullptr;
    Label* m_EffortLowest = nullptr;
    Label* m_EffortHighest = nullptr;
    // When a change applies; it names the Effort row only while the menu shows it.
    Label* m_ApplyCaption = nullptr;
    EditorUI::StatusDot* m_StateDot = nullptr;
    Label* m_StateText = nullptr;
    Button* m_Check = nullptr;
};
} // namespace GameEngine
