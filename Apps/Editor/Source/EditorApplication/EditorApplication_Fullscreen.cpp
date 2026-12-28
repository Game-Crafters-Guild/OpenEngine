#include "EditorApplication/EditorApplication.h"
#include "Platform/Window.h"
#include "PlayMode/PlayModeFullscreen.h"
#include "PlayMode/PlayModeManager.h"

#include <memory>
#include <utility>

namespace GameEngine
{

void EditorApplication::InitializePlayModeFullscreen()
{
    Editor::PlayModeFullscreen::Host host;
    host.HasWindow = [this]()
    {
        return !m_Windows.empty() && m_Windows[0] && m_Windows[0]->window != nullptr;
    };
    host.GetDocking = [this]() { return m_Docking.get(); };
    host.GetUi = [this]()
    {
        return (!m_Windows.empty() && m_Windows[0]) ? m_Windows[0]->ui.get() : nullptr;
    };
    host.SetWindowFullscreen = [this](bool fullscreen)
    {
        if (!m_Windows.empty() && m_Windows[0] && m_Windows[0]->window)
            m_Windows[0]->window->SetFullscreen(fullscreen);
    };
    host.FocusWindowIfAllowed = [this]()
    {
        if (!m_Windows.empty() && m_Windows[0] && m_Windows[0]->window && MayAskForForeground())
            m_Windows[0]->window->Focus();
    };
    m_PlayFullscreen = std::make_unique<Editor::PlayModeFullscreen>(std::move(host));
}

bool EditorApplication::CanEnterPlayFullscreen() const
{
    return m_PlayFullscreen->CanEnter();
}

void EditorApplication::EnterPlayFullscreen()
{
    m_PlayFullscreen->Enter();
}

void EditorApplication::ExitPlayFullscreen()
{
    m_PlayFullscreen->Exit();
}

void EditorApplication::RequestEnterPlayFullscreenAndPlay()
{
    if (m_PlayMode)
        m_PlayFullscreen->RequestEnterAndPlay(*m_PlayMode, m_DeferredPreUiActions);
}

void EditorApplication::DeferToggleWindowFullscreen()
{
    if (m_Windows.empty())
        return;
    if (!m_Windows[0]->window)
        return;
    m_DeferredPreUiActions.EnqueueUnique("editor.toggle-window-fullscreen", [this]() {
        if (m_Windows.empty() || !m_Windows[0]->window)
            return;
        auto* win = m_Windows[0]->window.get();
        win->SetFullscreen(!win->IsFullscreen());
    });
}

void EditorApplication::TickPlayFullscreenFocus()
{
    m_PlayFullscreen->TickFocus();
}

void EditorApplication::BindPlayFullscreenChangedHandler(Platform::Window& window)
{
    // Browser Esc exits fullscreen without consulting the engine, so play-fullscreen
    // chrome unwinds on that transition, not only on the editor's own toggle.
    // Deferred: the callback arrives from the DOM event loop, potentially mid-frame.
    window.SetFullscreenChangedHandler([this](bool isFullscreen)
    {
        if (isFullscreen || !m_PlayFullscreen->IsActive())
            return;
        m_DeferredPreUiActions.EnqueueUnique("editor.exit-play-fullscreen", [this]() {
            if (m_PlayFullscreen->IsActive())
                ExitPlayFullscreen();
        });
    });
}

} // namespace GameEngine
