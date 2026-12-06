#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{
class UIElement;
struct InspectorContext;

// A row of the sky's clock (Time of Day, Day time stop, Day cycle, Auto Sun/Moon, the hand-set sun's
// direction) and the tooltips its labels were built with.
struct SkyClockRow
{
    UIElement* Row = nullptr;
    std::vector<std::pair<UIElement*, std::string>> LabelTooltips;
};

// The clock rows the Sun Light card turns off while the sky follows a light (AddSkySunLightCard).
struct SkyClockRows
{
    std::vector<SkyClockRow> Rows;
};

// Adds the inspector row `rowOrControl` is, or the row that holds it, to `rows`.
void AddSkyClockRow(SkyClockRows& rows, UIElement* rowOrControl);

// The card under the Sun Light field while the sky does not drive a linked directional light. While the
// sky follows a light, `clockRows` read as turned off. Each refresh sets them, so rows may join after the card.
void AddSkySunLightCard(UIElement* parent, const InspectorContext& ctx, std::shared_ptr<const SkyClockRows> clockRows);

} // namespace GameEngine
