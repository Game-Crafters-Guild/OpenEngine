#include "Panels/AssetView/AssetViewBadgeRow.h"

#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

namespace GameEngine
{
namespace
{
// The row's distance above the preview's bottom edge, in pixels.
constexpr float kBadgeRowBottomInsetPx = 12.0f;
} // namespace

void ApplyAssetViewBadgeRowStyle(UIElement& row)
{
    row.Style()
        .Set(Style::Position, PositionType::Absolute)
        .Set(Style::PositionLeft, StyleLength::Px(0.0f))
        .Set(Style::PositionRight, StyleLength::Px(0.0f))
        .Set(Style::PositionBottom, StyleLength::Px(kBadgeRowBottomInsetPx))
        .Set(Style::Display, DisplayMode::None)
        .Set(Style::FlexDir, FlexDirection::Row)
        .Set(Style::AlignItems, AlignItems::Center)
        .Set(Style::JustifyContent, JustifyContent::Center)
        .Set(Style::PointerEvents, false);
}

} // namespace GameEngine
