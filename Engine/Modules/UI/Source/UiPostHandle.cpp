#include "UI/UiPostHandle.h"

#include "UI/HandlerFaultGuard.h"
#include "UI/UiDispatcher.h"

#include <utility>

namespace GameEngine::UI
{

std::function<void()> UiPostHandle::RunWhileElementLives(std::shared_ptr<UiPostLink> link,
                                                         std::function<void()> action)
{
    // The drain runs on the UI thread, where ElementAlive is written, so reading it there is safe.
    // The guard names the action's own code, so each posted action is a handler of its own.
    return [link = std::move(link), action = std::move(action)]() {
        if (link->ElementAlive)
            InvokeHandlerGuarded(HandlerSite{"posted action"}, action);
    };
}

bool UiPostHandle::Post(std::function<void()> action) const
{
    if (!m_Link)
        return false;
    const UiPostTarget::Route route = m_Link->Route.Load();
    if (!route.Dispatcher)
        return false;
    return route.Dispatcher->Post(RunWhileElementLives(m_Link, std::move(action)));
}

} // namespace GameEngine::UI
