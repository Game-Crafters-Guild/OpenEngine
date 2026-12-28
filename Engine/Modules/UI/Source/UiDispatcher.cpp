#include "UI/UiDispatcher.h"

#include "UI/HandlerFaultGuard.h"

// No global dispatcher; UiContext (TLS) + each element's post route (UI::UiPostTarget) cover routing.

namespace GameEngine::UI
{

void UiDispatcher::Drain()
{
    // Capture the owner thread on the first Drain and enforce it thereafter.
#if GE_DEBUG_INSTRUMENTATION
    if (!m_OwnerCaptured)
    {
        m_OwnerThread = std::this_thread::get_id();
        m_OwnerCaptured = true;
    }
    else
    {
        assert(std::this_thread::get_id() == m_OwnerThread &&
               "UiDispatcher::Drain must be called from the same thread that first drained (UI thread)");
    }
#endif

    // Enforce the documented no-reentry contract. Drain is UI-thread-only, so a simple
    // bool guard suffices. A nested Drain (e.g. a posted lambda re-enters UIManager
    // which calls Drain again) becomes a no-op; any work posted during this pass is
    // picked up by the next Drain, which is exactly what the UIManager::Update
    // convergence loop expects.
    if (m_Draining)
        return;
    m_Draining = true;

    // Swap the queue into a persistent drain buffer so both m_Queue and m_DrainBuf
    // retain their capacity across calls (avoids per-drain heap allocation).
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_DrainBuf.swap(m_Queue);
    }
    // The guard keeps a throwing action from leaving the drain half done: m_Draining would
    // stay set, and no posted action would run again.
    for (std::function<void()>& fn : m_DrainBuf)
    {
        if (fn)
            InvokeHandlerGuarded(HandlerSite{"posted action"}, fn);
    }
    m_DrainBuf.clear();

    m_Draining = false;
}

} // namespace GameEngine::UI
