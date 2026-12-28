#pragma once

namespace GameEngine
{
class UIElement;

/// Gives `row` the layout of a row of badges along the Asset View preview's bottom edge: as wide as
/// the preview, its badges centered, hidden until the panel shows it. The row takes no pointer
/// input, so a press or a wheel beside its badges reaches the preview under it. A badge that the
/// user operates sets `Style::PointerEvents` to true; any other badge inherits false and gives the
/// pointer to the preview.
void ApplyAssetViewBadgeRowStyle(UIElement& row);

} // namespace GameEngine
