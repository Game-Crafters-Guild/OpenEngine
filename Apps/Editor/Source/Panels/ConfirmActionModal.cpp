#include "Panels/ConfirmActionModal.h"

#include "Input/KeyCodes.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/Controls/ScrollView.h"
#include "UI/StyleUtil.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <array>
#include <format>
#include <memory>
#include <string_view>

namespace GameEngine
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/controls/ConfirmActionModal/ConfirmActionModal.uxml";
// The ids the constructor looks up. A layout that lacks one does not load.
constexpr std::array<std::string_view, 10> kRequiredIds = {
    "confirm-action-window",
    "confirm-action-title",
    "confirm-action-scroll",
    "confirm-action-content",
    "confirm-action-message",
    "confirm-action-markdown",
    "confirm-action-detail",
    "confirm-action-closing",
    "confirm-action-cancel",
    "confirm-action-confirm",
};
// The editor's generic hide class (theme/core.css `.hidden.hidden`, specificity
// 0,2,0, which outranks Button.css's `.button { display: flex }`). Takes the
// Cancel button out of layout while the modal is a notice, and a notice-only
// text block while it is empty or the modal is a confirmation.
constexpr const char* kHiddenClass = "hidden";
// Modal.css: keeps the caller's line breaks and does not wrap. Show's messages
// are laid out by their callers; a notice's message wraps instead.
constexpr const char* kPreformattedMessageClass = "modal-message-pre";
// Modal.css: lets a wrapped message break inside a word, so a file path with
// no spaces wraps at the window edge instead of running past it.
constexpr const char* kBreakableMessageClass = "modal-message-breakable";
// Modal.css: the secondary line of a notice (a location, a detail), in
// --ui_color_text_dim, which is darker than the message text.
constexpr const char* kDetailMessageClass = "modal-message-detail";
// Modal.css: the window's width step, "modal-window-<px>".
constexpr std::string_view kWindowWidthClassPrefix = "modal-window-";

// Shows `text` in `block`, or takes the block out of layout when there is none.
void SetOptionalText(UIElement* block, const std::string& text)
{
    auto* label = dynamic_cast<Label*>(block);
    if (!label)
        return;
    label->SetText(text);
    if (text.empty())
        label->AddClass(kHiddenClass);
    else
        label->RemoveClass(kHiddenClass);
}
} // namespace

ConfirmActionModal::ConfirmActionModal()
{
    AddClass("modal-overlay");
    SetOverlayLayer(OverlayLayer::BlockingDialog);

    std::unique_ptr<UIElement> backdrop = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!backdrop)
        return;
    m_Backdrop = backdrop.get();
    m_Backdrop->SetFocusable(true);
    m_Backdrop->SetTabIndex(-1);
    m_Window = m_Backdrop->FindById("confirm-action-window"_sid);
    m_Title = m_Backdrop->FindById("confirm-action-title"_sid);
    m_ScrollView = dynamic_cast<ScrollView*>(m_Backdrop->FindById("confirm-action-scroll"_sid));
    if (UIElement* content = m_Backdrop->FindById("confirm-action-content"_sid); m_ScrollView && content)
        m_ScrollView->AddContent(m_ScrollView->TakeChild(content));
    m_Message = m_Backdrop->FindById("confirm-action-message"_sid);
    m_Markdown = dynamic_cast<MarkdownText*>(m_Backdrop->FindById("confirm-action-markdown"_sid));
    m_Detail = m_Backdrop->FindById("confirm-action-detail"_sid);
    m_Closing = m_Backdrop->FindById("confirm-action-closing"_sid);
    m_CancelBtn = dynamic_cast<Button*>(m_Backdrop->FindById("confirm-action-cancel"_sid));
    m_ConfirmBtn = dynamic_cast<Button*>(m_Backdrop->FindById("confirm-action-confirm"_sid));
    if (m_CancelBtn)
        m_CancelBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnCancelClicked(); });
    if (m_ConfirmBtn)
        m_ConfirmBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnConfirmClicked(); });

    // Keys reach this handler from the backdrop (Show focuses it) and bubble up from the buttons (ShowNotice
    // focuses the dismiss button, which handles Enter itself). Escape cancels. A notice dismisses on Enter and
    // NumPadEnter; a confirmation consumes both and does nothing, so neither key confirms.
    m_Backdrop->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e)
    {
        if (!m_Visible) return;
        if (e.Key == Input::kKeyCode_Enter || e.Key == Input::kKeyCode_NumPadEnter)
        {
            e.Handled = true;
            if (m_IsNotice)
                OnConfirmClicked();
        }
        else if (e.Key == Input::kKeyCode_Escape)
        {
            e.Handled = true;
            OnCancelClicked();
        }
    });

    AddChild(std::move(backdrop));
}

void ConfirmActionModal::Show(const std::string& title, const std::string& message,
                              const std::string& confirmLabel, const std::string& cancelLabel)
{
    m_IsNotice = false;
    if (m_CancelBtn)
    {
        m_CancelBtn->SetText(cancelLabel);
        m_CancelBtn->RemoveClass(kHiddenClass);
    }
    if (m_Markdown)
    {
        m_Markdown->SetMarkdown({});
        m_Markdown->AddClass(kHiddenClass);
    }
    if (m_Message)
    {
        m_Message->RemoveClass(kHiddenClass);
        m_Message->RemoveClass(kBreakableMessageClass);
        m_Message->AddClass(kPreformattedMessageClass);
    }
    SetOptionalText(m_Detail, {});
    SetOptionalText(m_Closing, {});
    Present(title, message, confirmLabel, m_Backdrop);
}

void ConfirmActionModal::ShowNotice(const Notice& notice)
{
    m_IsNotice = true;
    if (m_CancelBtn)
        m_CancelBtn->AddClass(kHiddenClass);
    const bool useMarkdown = !notice.MessageMarkdown.empty() && m_Markdown != nullptr;
    if (m_Markdown)
    {
        if (useMarkdown)
        {
            m_Markdown->SetMarkdown(notice.MessageMarkdown);
            m_Markdown->RemoveClass(kHiddenClass);
        }
        else
        {
            m_Markdown->SetMarkdown({});
            m_Markdown->AddClass(kHiddenClass);
        }
    }
    if (m_Message)
    {
        m_Message->RemoveClass(kPreformattedMessageClass);
        m_Message->AddClass(kBreakableMessageClass);
        if (useMarkdown)
            m_Message->AddClass(kHiddenClass);
        else
            m_Message->RemoveClass(kHiddenClass);
    }
    SetOptionalText(m_Detail, notice.Detail);
    SetOptionalText(m_Closing, notice.Closing);
    Present(notice.Title, useMarkdown ? std::string() : notice.Message, notice.DismissLabel, m_ConfirmBtn);
}

void ConfirmActionModal::Present(const std::string& title, const std::string& message,
                                 const std::string& confirmLabel, UIElement* focusTarget)
{
    if (!m_Backdrop)
        return;
    m_Visible = true;
    if (auto* titleLabel = dynamic_cast<Label*>(m_Title))
        titleLabel->SetText(title);
    if (auto* messageLabel = dynamic_cast<Label*>(m_Message))
        messageLabel->SetText(message);
    if (m_ConfirmBtn)
        m_ConfirmBtn->SetText(confirmLabel);
    if (m_ScrollView)
        m_ScrollView->SetScrollY(0.0f);
    AddClass("visible");
    for (UIElement* const element : {static_cast<UIElement*>(m_CancelBtn), static_cast<UIElement*>(m_ConfirmBtn),
                                     static_cast<UIElement*>(m_Markdown)})
        GiveIdOfItsOwn(element);
    if (GetOwnerManager() && focusTarget)
    {
        focusTarget->PostSafeAction([focusTarget]()
        {
            if (UIManager* manager = focusTarget->GetOwnerManager())
                manager->FocusElement(focusTarget);
        });
    }
}

void ConfirmActionModal::GiveIdOfItsOwn(UIElement* element) const
{
    UIElement* const root = GetOwnerManager() ? GetOwnerManager()->GetRootElement() : nullptr;
    if (!root || !element || root->FindById(HashStringId(element->GetId())) == element)
        return;
    static int nextNumber = 2;
    element->SetId(std::format("{}-{}", element->GetId(), nextNumber++));
}

void ConfirmActionModal::Hide()
{
    m_Visible = false;
    RemoveClass("visible");
}

void ConfirmActionModal::SetWindowWidthClass(std::string_view widthClass)
{
    if (m_Window && !widthClass.empty())
        UIUtil::ReplaceNumberedClass(*m_Window, kWindowWidthClassPrefix, std::string(widthClass));
}

void ConfirmActionModal::OnConfirmClicked()
{
    Hide();
    if (m_OnConfirm)
        m_OnConfirm();
}

void ConfirmActionModal::OnCancelClicked()
{
    Hide();
    if (m_OnCancel)
        m_OnCancel();
}

} // namespace GameEngine
