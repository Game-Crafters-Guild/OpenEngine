#pragma once

#include "UI/ViewOverlay/ViewOverlay.h"

#include <vector>

namespace GameEngine::Editor
{

/// Puts a TerrainBrushBar on every Scene View viewport and shows it while that view's active tool is
/// the Terrain Brush, bound to that view's brush. Registered with the ViewOverlayHost, so the views
/// never name the brush.
class TerrainBrushBarOverlay final : public ViewOverlay
{
public:
    TerrainBrushBarOverlay();
    ~TerrainBrushBarOverlay() override;

    void Present(ViewOverlayView view, UIElement& layer, const ViewOverlayCamera& camera) override;
    void Update() override;

private:
    // One bar on one viewport, and what it shows.
    struct Placed;

    void UpdateBar(Placed& placed);

    std::vector<Placed> m_Bars;
};

} // namespace GameEngine::Editor
