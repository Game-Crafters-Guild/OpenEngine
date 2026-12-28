#pragma once

#include "ECS/ECS.h"
#include "UI/UIElement.h"

#include <functional>
#include <string>

namespace GameEngine
{
class EnableDot;
class Label;
namespace ECS
{
class World;
}
namespace TerrainECS
{
struct TerrainModifierStackEntry;
}
} // namespace GameEngine

namespace GameEngine::Editor
{

/// What a row of a terrain's modifier stack shows (TerrainModifierRow::Describe).
struct TerrainModifierRowText
{
    /// The entity's name.
    std::string Name;
    /// The shape as the Inspector names it (TerrainVolumeShapeTitle), Painted for an area painted with the Terrain
    /// Brush, or Base for the base.
    std::string Shape;
    /// The class that gives the shape's icon its image (theme/dropdown-option-icons.css). Every shape has one.
    std::string ShapeIconClass;
    /// The first line of the row's tooltip: the shape, and what its word leaves out (a Global shape covers the
    /// whole terrain, a Painted area comes from the brush, the base applies before every other modifier).
    std::string ShapeTooltip;
    /// The name of the effect that is switched on, or the number of them when there are more. Effects Off when every
    /// effect is off, No Effect when the volume has none, or what the brush strokes do (Sculpt, Paint, Color).
    std::string Effects;
    /// Every effect that is switched on, one a line, in the order the volume applies them. With Effects Off or No
    /// Effect, the step in the Inspector that gives the volume an effect.
    std::string EffectsTooltip;
    /// The tooltip of the switch.
    std::string SwitchTooltip;
    /// Why the entity has no effect while the switch is on ("Off", "Inactive: Roads is off"); empty when active.
    std::string InactiveReason;
    /// Why the bake skips the modifier while its switch is on ("Skipped: its spline is off."); empty when it applies.
    std::string SkipReason;
    /// The wall that the modifier's flatten makes when it is too steep for the terrain, with the fix
    /// (TerrainECS::DescribeFlattenWall); empty when there is none.
    std::string WallWarning;
    /// The switch of the modifier's volume or zone.
    bool Enabled = true;
};

/// A row of the Terrain panel's ListView: the switch, the name, the shape's icon and word, and the effects of one
/// stack entry. A row that has no effect now is dim, and its tooltip names the shape and the reason. A row whose
/// flatten makes too steep a wall shows a warning mark after the name. Layout and style:
/// UI/panels/TerrainPanel/TerrainModifierRow.uxml and .css.
class TerrainModifierRow final : public UIElement
{
  public:
    /// What the row of `entry` shows. `entry` comes from TerrainECS::CollectTerrainModifierStack on `world`.
    static TerrainModifierRowText Describe(ECS::World& world, const TerrainECS::TerrainModifierStackEntry& entry);

    /// `onSwitch` runs with this row and the new state on a click of the switch.
    explicit TerrainModifierRow(std::function<void(const TerrainModifierRow& row, bool enabled)> onSwitch);

    /// Shows `text` in the row: the texts, the tooltips and the switch. Writes only what differs, so a row the list
    /// binds again to the same modifier asks for no new layout.
    void Show(const TerrainModifierRowText& text);

    /// Hides whole parts as the row gets narrow: the effects first, then the shape's word. The icon, the name and the
    /// wall mark stay. A part shows only while the name cell keeps its width beside it, by the widths the row's sheet
    /// gives the parts, so every row hides the same parts at one width whether it shows the wall mark or not.
    void OnPostLayout() override;

  private:
    EnableDot* m_Switch = nullptr;
    UIElement* m_Content = nullptr;
    Label* m_Name = nullptr;
    UIElement* m_WallMark = nullptr;
    UIElement* m_ShapeIcon = nullptr;
    Label* m_Shape = nullptr;
    Label* m_Effects = nullptr;
    bool m_EffectsShown = true;
    bool m_ShapeWordShown = true;
    std::string m_ShapeIconClass;
};

} // namespace GameEngine::Editor
