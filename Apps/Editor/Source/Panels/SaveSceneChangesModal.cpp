#include "Panels/SaveSceneChangesModal.h"

#include "Input/KeyCodes.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/Controls/ScrollView.h"
#include "UI/StyleUtil.h"
#include "UI/UIEvents.h"

#include <array>
#include <initializer_list>
#include <memory>
#include <string_view>

namespace GameEngine
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/controls/SaveSceneChangesModal/SaveSceneChangesModal.uxml";
// The ids the constructor looks up. A layout that lacks one does not load.
constexpr std::array<std::string_view, 9> kRequiredIds = {
    "save-changes-window",
    "save-changes-title",
    "save-changes-scroll",
    "save-changes-content",
    "save-changes-message",
    "save-changes-markdown",
    "save-changes-cancel",
    "save-changes-dont-save",
    "save-changes-save",
};
constexpr const char* kHiddenClass = "hidden";
// Modal.css: the window's width step, "modal-window-<px>".
constexpr std::string_view kWindowWidthClassPrefix = "modal-window-";
} // namespace

SaveSceneChangesModal::SaveSceneChangesModal(std::string_view idPrefix)
{
    AddClass("modal-overlay");
    SetOverlayLayer(OverlayLayer::BlockingDialog);

    std::unique_ptr<UIElement> backdrop = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!backdrop)
        return;
    m_Backdrop = backdrop.get();
    m_Backdrop->SetFocusable(true);
    m_Backdrop->SetTabIndex(-1);
    m_Window = m_Backdrop->FindById("save-changes-window"_sid);
    m_Title = m_Backdrop->FindById("save-changes-title"_sid);
    m_ScrollView = dynamic_cast<ScrollView*>(m_Backdrop->FindById("save-changes-scroll"_sid));
    UIElement* content = m_Backdrop->FindById("save-changes-content"_sid);
    if (m_ScrollView && content)
        m_ScrollView->AddContent(m_ScrollView->TakeChild(content));
    m_Message = m_Backdrop->FindById("save-changes-message"_sid);
    m_Markdown = dynamic_cast<MarkdownText*>(m_Backdrop->FindById("save-changes-markdown"_sid));
    m_CancelButton = dynamic_cast<Button*>(m_Backdrop->FindById("save-changes-cancel"_sid));
    m_DontSaveButton = dynamic_cast<Button*>(m_Backdrop->FindById("save-changes-dont-save"_sid));
    m_SaveButton = dynamic_cast<Button*>(m_Backdrop->FindById("save-changes-save"_sid));
    for (UIElement* element : std::initializer_list<UIElement*>{m_Window, m_Title, m_ScrollView, content, m_Message,
                                                                m_Markdown, m_CancelButton, m_DontSaveButton,
                                                                m_SaveButton})
        if (element)
            element->SetId(std::string(idPrefix) + "-" + element->GetId());
    if (m_CancelButton)
        m_CancelButton->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnCancelClicked(); });
    if (m_DontSaveButton)
        m_DontSaveButton->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnDontSaveClicked(); });
    if (m_SaveButton)
        m_SaveButton->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnSaveClicked(); });

    m_Backdrop->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e)
    {
        if (!m_Visible)
            return;
        if (e.Key == Input::kKeyCode_Enter || e.Key == Input::kKeyCode_NumPadEnter)
        {
            e.Handled = true;
            if (m_EnterButton)
                m_EnterButton->TriggerClick(e.Mods);
        }
        else if (e.Key == Input::kKeyCode_Escape)
        {
            e.Handled = true;
            OnCancelClicked();
        }
    });

    AddChild(std::move(backdrop));
}

void SaveSceneChangesModal::Show(const std::string& title, const std::string& message,
                                 const SaveSceneChangesModalLabels& labels, MessageFormat format)
{
    if (!m_Backdrop)
        return;
    m_Visible = true;
    if (auto* titleLabel = dynamic_cast<Label*>(m_Title))
        titleLabel->SetText(title);
    UpdatePrompt(message, labels, format);
    if (m_ScrollView)
        m_ScrollView->SetScrollY(0.0f);
    AddClass("visible");
    // Each Animation window has a question with the same prefix, and Tab and a click give the focus by ID.
    for (UIElement* const element :
         std::initializer_list<UIElement*>{m_Markdown, m_CancelButton, m_DontSaveButton, m_SaveButton})
    {
        if (element)
            element->GiveIdOfItsOwn();
    }
    m_Backdrop->RequestFocus();
}

void SaveSceneChangesModal::UpdatePrompt(const std::string& message, const SaveSceneChangesModalLabels& labels,
                                         MessageFormat format)
{
    const bool useMarkdown = format == MessageFormat::Markdown && m_Markdown != nullptr;
    if (m_Markdown)
    {
        if (useMarkdown)
        {
            m_Markdown->SetMarkdown(message);
            m_Markdown->RemoveClass(kHiddenClass);
        }
        else
        {
            m_Markdown->SetMarkdown({});
            m_Markdown->AddClass(kHiddenClass);
        }
    }
    if (auto* messageLabel = dynamic_cast<Label*>(m_Message))
    {
        if (useMarkdown)
        {
            messageLabel->SetText({});
            messageLabel->AddClass(kHiddenClass);
        }
        else
        {
            messageLabel->SetText(message);
            messageLabel->RemoveClass(kHiddenClass);
        }
    }
    // The labels, the answer of Enter and the accent are set on each call, so none of them stays from the last prompt.
    m_EnterButton = labels.SaveLosesData ? m_CancelButton : m_SaveButton;
    for (Button* const button : {m_SaveButton, m_CancelButton})
        if (button)
            UIUtil::SetButtonAccent(*button, button == m_EnterButton);
    if (m_SaveButton)
        m_SaveButton->SetText(labels.Save);
    if (m_DontSaveButton)
        m_DontSaveButton->SetText(labels.DontSave);
    if (m_CancelButton)
        m_CancelButton->SetText(labels.Cancel);
}

void SaveSceneChangesModal::Hide()
{
    m_Visible = false;
    RemoveClass("visible");
}

void SaveSceneChangesModal::SetWindowWidthClass(std::string_view widthClass)
{
    if (m_Window && !widthClass.empty())
        UIUtil::ReplaceNumberedClass(*m_Window, kWindowWidthClassPrefix, std::string(widthClass));
}

void SaveSceneChangesModal::OnSaveClicked()
{
    Hide();
    // The answer can open the next question in this modal, which takes other callbacks.
    if (const std::function<void()> onSave = m_OnSave)
        onSave();
}

void SaveSceneChangesModal::OnDontSaveClicked()
{
    Hide();
    if (const std::function<void()> onDontSave = m_OnDontSave)
        onDontSave();
}

void SaveSceneChangesModal::OnCancelClicked()
{
    Hide();
    if (const std::function<void()> onCancel = m_OnCancel)
        onCancel();
}

} // namespace GameEngine
