#include "ViewOverlayLayer.h"

#include "UI/UIEvents.h"

#include <utility>

namespace GameEngine::Editor
{

ViewOverlayLayer::ViewOverlayLayer(std::function<void(ViewOverlayLayer&)> onLaidOut)
    : m_OnLaidOut(std::move(onLaidOut))
{
    // A press, a move or a release on an overlay that takes pointer input stays on it: in the view under it, each
    // would act on the view's tool behind the overlay. The Scene View captures its press, so that release skips here.
    RegisterEventHandler(kEventMouseDown, [](UIEvent& event) { event.Stop(); });
    RegisterEventHandler(kEventMouseMove, [](UIEvent& event) { event.Stop(); });
    RegisterEventHandler(kEventMouseUp, [](UIEvent& event) { event.Stop(); });
}

void ViewOverlayLayer::OnPostLayout()
{
    if (m_OnLaidOut)
        m_OnLaidOut(*this);
}

} // namespace GameEngine::Editor
