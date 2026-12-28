#pragma once

#include "UI/UIElement.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace GameEngine
{

class Button;
class MarkdownText;
class ScrollView;

// Wording for the three buttons. The ACTIONS are fixed — confirm, alternative, cancel — and only
// their labels vary, so a prompt like "Save Anyway / Save As... / Cancel" reuses this modal rather
// than growing a near-identical second one. Omitted labels keep the unsaved-changes defaults.
struct SaveSceneChangesModalLabels
{
    std::string Save = "Save";
    std::string DontSave = "Don't Save";
    std::string Cancel = "Cancel";
    /// Save loses something that no undo brings back. Enter then answers Cancel, not Save, and the accent is there.
    bool SaveLosesData = false;
};

// Simple modal prompt: Save / Don't Save / Cancel.
class SaveSceneChangesModal final : public UIElement
{
  public:
    /// `idPrefix` names the owner. The prompt's ids are "<idPrefix>-save-changes-save" and so on. When another
    /// prompt in the window has the same prefix, Show gives the parts that can have the focus ids of their own.
    explicit SaveSceneChangesModal(std::string_view idPrefix);

    enum class MessageFormat : uint8_t
    {
        Plain,
        Markdown,
    };

    void Show(const std::string& title, const std::string& message,
              const SaveSceneChangesModalLabels& labels = {},
              MessageFormat format = MessageFormat::Plain);
    // Refreshes the message and button labels in place without moving keyboard focus or scroll offset.
    void UpdatePrompt(const std::string& message, const SaveSceneChangesModalLabels& labels = {},
                      MessageFormat format = MessageFormat::Plain);
    void Hide();
    bool IsVisible() const { return m_Visible; }
    // Replaces the modal window's width class from its layout template on this instance only.
    void SetWindowWidthClass(std::string_view widthClass);

    void SetOnSave(std::function<void()> cb) { m_OnSave = std::move(cb); }
    void SetOnDontSave(std::function<void()> cb) { m_OnDontSave = std::move(cb); }
    void SetOnCancel(std::function<void()> cb) { m_OnCancel = std::move(cb); }

    // Programmatic equivalents of the buttons (debug-server respond_modal).
    void ChooseSave() { OnSaveClicked(); }
    void ChooseDontSave() { OnDontSaveClicked(); }
    void ChooseCancel() { OnCancelClicked(); }

  private:
    void OnSaveClicked();
    void OnDontSaveClicked();
    void OnCancelClicked();

    UIElement* m_Backdrop = nullptr;
    UIElement* m_Window = nullptr;
    UIElement* m_Title = nullptr;
    ScrollView* m_ScrollView = nullptr;
    UIElement* m_Message = nullptr;
    MarkdownText* m_Markdown = nullptr;
    Button* m_SaveButton = nullptr;
    Button* m_DontSaveButton = nullptr;
    Button* m_CancelButton = nullptr;
    // The button that Enter presses. It has the accent, and no other button has it.
    Button* m_EnterButton = nullptr;

    bool m_Visible = false;

    std::function<void()> m_OnSave;
    std::function<void()> m_OnDontSave;
    std::function<void()> m_OnCancel;
};

} // namespace GameEngine

