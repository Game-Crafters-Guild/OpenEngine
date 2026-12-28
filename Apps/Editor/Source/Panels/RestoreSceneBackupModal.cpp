#include "Panels/RestoreSceneBackupModal.h"

#include "Input/KeyCodes.h"
#include "Logger/Logger.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/StyleUtil.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <array>
#include <memory>
#include <string_view>

namespace GameEngine
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/controls/RestoreSceneBackupModal/RestoreSceneBackupModal.uxml";
// The ids the constructor looks up. A layout that lacks one does not load.
constexpr std::array<std::string_view, 4> kRequiredIds = {
    "restore-backup-title",
    "restore-backup-message",
    "restore-backup-discard",
    "restore-backup-restore",
};
} // namespace

RestoreSceneBackupModal::RestoreSceneBackupModal()
{
    AddClass("modal-overlay");
    SetOverlayLayer(OverlayLayer::BlockingDialog);

    std::unique_ptr<UIElement> backdrop = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!backdrop)
        return;
    m_Backdrop = backdrop.get();
    m_Backdrop->SetFocusable(true);
    m_Backdrop->SetTabIndex(-1);
    m_Title = m_Backdrop->FindById("restore-backup-title"_sid);
    m_Message = m_Backdrop->FindById("restore-backup-message"_sid);
    if (auto* discard = dynamic_cast<Button*>(m_Backdrop->FindById("restore-backup-discard"_sid)))
        discard->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnDiscardClicked(); });
    m_Restore = m_Backdrop->FindById("restore-backup-restore"_sid);
    if (auto* restore = dynamic_cast<Button*>(m_Restore))
        restore->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnRestoreClicked(); });

    // Enter restores (the safe choice, unless Show says that there is none). Deliberately no Escape binding:
    // Discard deletes the autosaved work and must be an explicit click.
    m_Backdrop->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e)
    {
        if (!m_Visible || !m_EnterRestores)
            return;
        if (e.Key == Input::kKeyCode_Enter || e.Key == Input::kKeyCode_NumPadEnter)
        {
            e.Handled = true;
            OnRestoreClicked();
        }
    });

    AddChild(std::move(backdrop));
}

bool RestoreSceneBackupModal::Show(const std::string& title, const std::string& message, bool enterRestores)
{
    if (!m_Backdrop)
    {
        Logger::Log::Error("RestoreSceneBackupModal: the \"{}\" dialog cannot show, because its layout '{}' did not "
                           "load. Check that the file is staged under the editor asset mount.",
                           title, kLayoutAssetPath);
        return false;
    }
    m_Visible = true;
    m_EnterRestores = enterRestores;
    UIUtil::SetButtonAccent(*m_Restore, enterRestores);
    if (auto* t = dynamic_cast<Label*>(m_Title))
        t->SetText(title);
    if (auto* m = dynamic_cast<Label*>(m_Message))
        m->SetText(message);
    AddClass("visible");
    if (GetOwnerManager())
    {
        UIElement* backdrop = m_Backdrop;
        backdrop->PostSafeAction([backdrop]()
        {
            if (UIManager* manager = backdrop->GetOwnerManager())
                manager->FocusElement(backdrop);
        });
    }
    return true;
}

void RestoreSceneBackupModal::Hide()
{
    m_Visible = false;
    RemoveClass("visible");
    m_OnRestore = nullptr;
    m_OnDiscard = nullptr;
}

void RestoreSceneBackupModal::OnRestoreClicked()
{
    if (!m_Visible)
        return;
    const std::function<void()> answer = std::move(m_OnRestore);
    Hide();
    if (answer)
        answer();
}

void RestoreSceneBackupModal::OnDiscardClicked()
{
    if (!m_Visible)
        return;
    const std::function<void()> answer = std::move(m_OnDiscard);
    Hide();
    if (answer)
        answer();
}

} // namespace GameEngine
