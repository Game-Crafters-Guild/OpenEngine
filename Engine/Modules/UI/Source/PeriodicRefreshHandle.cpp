#include "UI/PeriodicRefreshHandle.h"

#include "UI/UIManager.h"

#include <utility>

namespace GameEngine
{

void PeriodicRefreshHandle::Attach(UIManager* manager, std::function<void()> callback)
{
    if (UIManager* previous = m_Manager.Get())
        previous->UnregisterPeriodicRefresh(m_Token);
    m_Manager = UIManagerRef(manager);
    m_Token = manager ? manager->RegisterPeriodicRefresh(std::move(callback)) : 0;
}

} // namespace GameEngine
