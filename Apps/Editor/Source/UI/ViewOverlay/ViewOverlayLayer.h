#pragma once

#include "UI/UIElement.h"

#include <functional>

namespace GameEngine::Editor
{

/// The overlay layer the ViewOverlayHost adds to a published viewport: a column along the viewport's top edge
/// (UI/controls/ViewOverlay/ViewOverlayLayer.css). After each layout it hands itself to the host, which fits the
/// overlays on it with the widths of that layout. A press, a move or a release on an overlay never reaches the view.
class ViewOverlayLayer final : public UIElement
{
  public:
    explicit ViewOverlayLayer(std::function<void(ViewOverlayLayer&)> onLaidOut);

    void OnPostLayout() override;

  private:
    std::function<void(ViewOverlayLayer&)> m_OnLaidOut;
};

} // namespace GameEngine::Editor
