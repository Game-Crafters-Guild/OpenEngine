#include "PlayMode/PlayModeFullscreen.h"

#include "Core/DeferredActionQueue.h"
#include "EditorDockNodeJson.h"
#include "EditorPanelIds.h"
#include "PlayMode/PlayModeManager.h"
#include "UI/Controls/DockspaceElement.h"
#include "UI/Layout/Docking.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr int kViewportFocusAttempts = 8;
constexpr int kViewportFocusFrames = 12;
constexpr const char* kPlayFullscreenClass = "play-fullscreen-gameview";
constexpr const char* kEnterActionKey = "editor.enter-play-fullscreen";

// An empty focus callback moves only the UI focus and leaves the operating-system focus where it is.
void ScheduleGameViewViewportFocus(UIManager* ui, const std::function<void()>& focusWindow, int remainingAttempts)
{
    if (!ui || remainingAttempts <= 0)
        return;

    if (focusWindow)
        focusWindow();

    if (UIElement* rootElement = ui->GetRootElement())
    {
        if (rootElement->FindById(HashStringId(EditorPanelIds::GameViewViewport)))
            ui->SetFocusById(EditorPanelIds::GameViewViewport);

        rootElement->PostAction([ui, focusWindow, remainingAttempts]()
        {
            ScheduleGameViewViewportFocus(ui, focusWindow, remainingAttempts - 1);
        });
    }
}

} // namespace

PlayModeFullscreen::PlayModeFullscreen(Host host)
    : m_Host(std::move(host))
{
}

PlayModeFullscreen::~PlayModeFullscreen() = default;

void PlayModeFullscreen::SetEnabledOnEnter(bool enabled)
{
    m_EnabledOnEnter = enabled;
}

bool PlayModeFullscreen::IsEnabledOnEnter() const
{
    return m_EnabledOnEnter;
}

bool PlayModeFullscreen::IsActive() const
{
    return m_Active;
}

const DockNode* PlayModeFullscreen::GetSavedDockLayout() const
{
    return m_SavedDockLayout.get();
}

bool PlayModeFullscreen::HasWindow() const
{
    return m_Host.HasWindow && m_Host.HasWindow();
}

bool PlayModeFullscreen::CanEnter() const
{
    return m_EnabledOnEnter && !m_Active && HasWindow();
}

void PlayModeFullscreen::Enter()
{
    if (!HasWindow())
        return;
    DockingManager* docking = m_Host.GetDocking ? m_Host.GetDocking() : nullptr;
    UIManager* ui = m_Host.GetUi ? m_Host.GetUi() : nullptr;

    if (docking && docking->GetRoot() && !m_SavedDockLayout)
        m_SavedDockLayout = CloneDockNode(docking->GetRoot());
    if (docking)
    {
        auto root = DockNode::MakeLeaf();
        root->AddTab(EditorPanelIds::GameView);
        docking->SetRoot(std::move(root));
        (void)docking->ActivateTab(EditorPanelIds::GameView);
        if (ui)
        {
            if (UIElement* rootElement = ui->GetRootElement())
            {
                if (auto* dockspace = dynamic_cast<DockspaceElement*>(rootElement->FindById("dock"_sid)))
                    dockspace->RequestRebuildFromModel();
                rootElement->AddClass(kPlayFullscreenClass);
            }
        }
    }
    if (m_Host.SetWindowFullscreen)
        m_Host.SetWindowFullscreen(true);
    if (m_Host.FocusWindowIfAllowed)
        m_Host.FocusWindowIfAllowed();
    if (ui)
        ScheduleGameViewViewportFocus(ui, m_Host.FocusWindowIfAllowed, kViewportFocusAttempts);
    m_Active = true;
    m_FocusFrames = kViewportFocusFrames;
}

void PlayModeFullscreen::Exit()
{
    if (!m_Active || !HasWindow())
        return;
    DockingManager* docking = m_Host.GetDocking ? m_Host.GetDocking() : nullptr;
    UIManager* ui = m_Host.GetUi ? m_Host.GetUi() : nullptr;

    if (m_Host.SetWindowFullscreen)
        m_Host.SetWindowFullscreen(false);
    if (docking && m_SavedDockLayout)
    {
        docking->SetRoot(CloneDockNode(m_SavedDockLayout.get()));
        if (ui)
        {
            if (UIElement* rootElement = ui->GetRootElement())
            {
                if (auto* dockspace = dynamic_cast<DockspaceElement*>(rootElement->FindById("dock"_sid)))
                    dockspace->RequestRebuildFromModel();
                rootElement->RemoveClass(kPlayFullscreenClass);
            }
        }
        m_SavedDockLayout.reset();
    }
    m_Active = false;
    m_FocusFrames = 0;
}

bool PlayModeFullscreen::HoldOnEntryGate(PlayModeManager& playMode, DeferredActionQueue& preUiActions)
{
    return playMode.GetEntryGate().Hold(
        [this, &playMode, &preUiActions]() { RequestEnterAndPlay(playMode, preUiActions); });
}

void PlayModeFullscreen::RequestEnterAndPlay(PlayModeManager& playMode, DeferredActionQueue& preUiActions)
{
    if (playMode.GetState() != PlayModeState::Edit || !CanEnter())
        return;
    // Hold here so the entry gate retries fullscreen play after a script build finishes.
    if (HoldOnEntryGate(playMode, preUiActions))
        return;
    preUiActions.EnqueueUnique(
        kEnterActionKey,
        [this, &playMode, &preUiActions]() { ExecuteDeferredEnterAndPlay(playMode, preUiActions); });
}

void PlayModeFullscreen::ExecuteDeferredEnterAndPlay(PlayModeManager& playMode, DeferredActionQueue& preUiActions)
{
    if (playMode.GetState() != PlayModeState::Edit || !HasWindow())
        return;
    // Re-check the gate so a build started while queued still retries fullscreen play when done.
    if (CanEnter() && HoldOnEntryGate(playMode, preUiActions))
        return;
    playMode.EnterPlayMode();
    if (playMode.IsPlayingOrPaused() && CanEnter())
        Enter();
}

void PlayModeFullscreen::TickFocus()
{
    if (m_FocusFrames <= 0 || !m_Active || !HasWindow())
        return;
    UIManager* ui = m_Host.GetUi ? m_Host.GetUi() : nullptr;
    if (ui)
    {
        if (m_Host.FocusWindowIfAllowed)
            m_Host.FocusWindowIfAllowed();
        ui->SetFocusById(EditorPanelIds::GameViewViewport);
    }
    --m_FocusFrames;
}

} // namespace GameEngine::Editor
