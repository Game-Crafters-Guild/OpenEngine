#include "Panels/SettingsDialogs/ShortcutConflictModal.h"

#include "Input/KeyCodes.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/UIEvents.h"

#include <array>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/controls/SettingsDialogs/ShortcutConflictModal.uxml";
constexpr const char* kStyleAssetPath = "UI/controls/SettingsDialogs/SettingsDialog.css";
// The ids the constructor looks up. A layout that lacks one does not load.
constexpr std::array<std::string_view, 6> kRequiredIds = {
    "shortcut-conflict-title",
    "shortcut-conflict-message",
    "shortcut-conflict-cancel",
    "shortcut-conflict-swap",
    "shortcut-conflict-add",
    "shortcut-conflict-reassign",
};
// The editor's generic hide class (theme/core.css).
constexpr const char* kHiddenClass = "hidden";
} // namespace

ShortcutConflictModal::ShortcutConflictModal(Question question) : m_Question(std::move(question))
{
    std::unique_ptr<UIElement> window = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!window)
        return;
    AddClass("settings-dialog");
    SetOverlayLayer(OverlayLayer::BlockingDialog);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    // Its Escape and Enter need the focus. It is no stop of Tab.
    SetFocusable(true);
    SetTabIndex(-1);
    AddChild(std::move(window));

    if (auto* const title = dynamic_cast<Label*>(FindById("shortcut-conflict-title"_sid)))
        title->SetText(m_Question.Title);
    if (auto* const message = dynamic_cast<Label*>(FindById("shortcut-conflict-message"_sid)))
        message->SetText(m_Question.Message);
    if (auto* const reassign = dynamic_cast<Button*>(FindById("shortcut-conflict-reassign"_sid)))
        reassign->SetText(m_Question.ReassignLabel);
    BindButton("shortcut-conflict-cancel"_sid, m_Question.Cancel);
    BindButton("shortcut-conflict-swap"_sid, m_Question.Swap);
    BindButton("shortcut-conflict-add"_sid, m_Question.AddAlternate);
    BindButton("shortcut-conflict-reassign"_sid, m_Question.Reassign);

    RegisterEventHandler(kEventKeyDown, [this](UIEvent& e)
    {
        const bool isEnter = e.Key == Input::kKeyCode_Enter || e.Key == Input::kKeyCode_NumPadEnter;
        if (!isEnter && e.Key != Input::kKeyCode_Escape)
            return;
        e.Handled = true;
        Give(isEnter ? m_Question.Reassign : m_Question.Cancel);
    });
}

void ShortcutConflictModal::OnOwnerManagerChanged(UIManager* owner)
{
    if (owner)
        RequestFocus();
}

void ShortcutConflictModal::BindButton(StringId button, const std::function<void()>& answer)
{
    UIElement* const element = FindById(button);
    if (answer)
        element->RegisterEventHandler(kEventButtonClick, [this, &answer](UIEvent&) { Give(answer); });
    else
        element->AddClass(kHiddenClass);
}

void ShortcutConflictModal::Give(const std::function<void()>& answer)
{
    if (std::exchange(m_IsAnswered, true))
        return;
    if (answer)
        answer();
    if (UIElement* const parent = GetParent())
        parent->RemoveChild(this);
}

} // namespace GameEngine
