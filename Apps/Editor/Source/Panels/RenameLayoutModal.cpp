#include "Panels/RenameLayoutModal.h"

#include "Input/KeyCodes.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIEvents.h"

#include <array>
#include <memory>
#include <string_view>

namespace GameEngine
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/controls/RenameLayoutModal/RenameLayoutModal.uxml";
constexpr const char* kStyleAssetPath = "UI/controls/RenameLayoutModal/RenameLayoutModal.css";
// The ids the constructor looks up. A layout that lacks one does not load.
constexpr std::array<std::string_view, 4> kRequiredIds = {
    "rename-layout-title",
    "rename-layout-name",
    "rename-layout-cancel",
    "rename-layout-rename",
};
} // namespace

RenameLayoutModal::RenameLayoutModal()
{
    AddClass("modal-overlay");
    SetOverlayLayer(OverlayLayer::BlockingDialog);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");

    std::unique_ptr<UIElement> backdrop = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!backdrop)
        return;
    m_Backdrop = backdrop.get();
    m_Title = dynamic_cast<Label*>(m_Backdrop->FindById("rename-layout-title"_sid));
    m_NameField = dynamic_cast<TextField*>(m_Backdrop->FindById("rename-layout-name"_sid));
    if (m_NameField)
        m_NameField->SetOnEnter([this]() { OnCommitClicked(); });
    m_CancelButton = m_Backdrop->FindById("rename-layout-cancel"_sid);
    if (m_CancelButton)
        m_CancelButton->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnCancelClicked(); });
    m_RenameButton = m_Backdrop->FindById("rename-layout-rename"_sid);
    if (m_RenameButton)
        m_RenameButton->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnCommitClicked(); });

    // Escape alone: the name and each button take Enter themselves.
    m_Backdrop->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e)
    {
        if (m_Visible && e.Key == Input::kKeyCode_Escape)
        {
            e.Handled = true;
            OnCancelClicked();
        }
    });

    AddChild(std::move(backdrop));
}

void RenameLayoutModal::Show(const std::string& title, const std::string& initialValue)
{
    if (!m_Backdrop)
        return;
    m_Visible = true;
    if (m_Title)
        m_Title->SetText(title);
    if (m_NameField)
        m_NameField->SetValue(initialValue);

    AddClass("visible");
    // A window can have several of these dialogs, and Tab and a click give the focus by ID.
    for (UIElement* element : {static_cast<UIElement*>(m_NameField), m_CancelButton, m_RenameButton})
    {
        if (element)
            element->GiveIdOfItsOwn();
    }

    if (m_NameField)
    {
        if (GetOwnerManager())
        {
            m_NameField->RequestFocus();
            m_NameField->PostSafeAction([field = m_NameField]() { field->SelectAll(); });
        }
        else
        {
            m_NameField->SelectAll();
        }
    }
}

void RenameLayoutModal::Hide()
{
    m_Visible = false;
    RemoveClass("visible");
}

void RenameLayoutModal::OnCommitClicked()
{
    if (!m_NameField || !m_Visible)
        return;
    const std::string value = m_NameField->GetValue();
    Hide();
    if (m_OnCommit)
        m_OnCommit(value);
}

void RenameLayoutModal::OnCancelClicked()
{
    Hide();
    if (m_OnCancel)
        m_OnCancel();
}

} // namespace GameEngine
