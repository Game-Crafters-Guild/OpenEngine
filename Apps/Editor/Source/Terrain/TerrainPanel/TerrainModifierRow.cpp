#include "Terrain/TerrainPanel/TerrainModifierRow.h"

#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Hierarchy/HierarchyEnableState.h"
#include "TerrainECS/FlattenWall/FlattenWall.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "Types/StringId.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/EnableDot.h"
#include "UI/Controls/Label.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleUtil.h"
#include "UI/UIStyle.h"

#include <array>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
using TerrainECS::TerrainModifierStackKind;

constexpr const char* kLayoutAssetPath = "UI/panels/TerrainPanel/TerrainModifierRow.uxml";
constexpr const char* kStyleAssetPath = "UI/panels/TerrainPanel/TerrainModifierRow.css";
constexpr std::string_view kSwitchId = "TerrainModifierRowSwitch";
constexpr std::string_view kContentId = "TerrainModifierRowContent";
constexpr std::string_view kNameId = "TerrainModifierRowName";
constexpr std::string_view kWallMarkId = "TerrainModifierRowWallMark";
constexpr std::string_view kShapeIconId = "TerrainModifierRowShapeIcon";
constexpr std::string_view kShapeId = "TerrainModifierRowShape";
constexpr std::string_view kEffectsId = "TerrainModifierRowEffects";
constexpr std::array<std::string_view, 7> kRequiredIds = {kSwitchId, kContentId, kNameId,   kWallMarkId,
                                                          kShapeIconId, kShapeId, kEffectsId};
constexpr const char* kPartOffClass = "terrain-modifier-row-part-off";
constexpr const char* kSkippedIconClass = "terrain-modifier-row-skipped-icon";

constexpr const char* kSwitchTooltip =
    "Switch this modifier on or off. While it is off, the terrain is made without it and its settings stay.";
constexpr const char* kGlobalSwitchTooltip =
    "Switch this Global modifier on or off for every terrain it reaches, not only this terrain. Its settings stay.";
constexpr const char* kSwitchedOffReason = "Off: the terrain is made without it.";
constexpr const char* kSkippedWord = "Skipped";
constexpr const char* kBaseWord = "Base";
constexpr const char* kPaintedWord = "Painted";
constexpr const char* kEffectsOffWord = "Effects Off";
constexpr const char* kEffectsOffTooltip = "Every effect of this modifier is switched off. Switch one on in the Inspector.";
constexpr const char* kNoEffectWord = "No Effect";
constexpr const char* kNoEffectTooltip = "This modifier has no effects yet. Add one with Add Effect in the Inspector.";

// A part shows only while the name cell (the name and the wall mark) keeps this width beside it, in logical pixels.
constexpr float kNameWidthBesideParts = 96.0f;

// A volume's shape is the Inspector's name for it (TerrainVolumeShapeTitle). The base is not a modifier of the
// stack, so its shape column says what it is.
std::string ShapeText(const TerrainECS::TerrainModifierStackEntry& entry)
{
    if (entry.BaseRelief)
        return kBaseWord;
    if (entry.Kind != TerrainModifierStackKind::Volume)
        return kPaintedWord;
    return std::string(TerrainECS::TerrainVolumeShapeTitle(entry.Shape));
}

// The class of the shape's icon in theme/dropdown-option-icons.css. A shape this function does not know gets no
// class, which the panel's test catches.
const char* ShapeIconClass(const TerrainECS::TerrainModifierStackEntry& entry)
{
    if (entry.BaseRelief)
        return "dropdown-icon--terrain-shape-base";
    if (entry.Kind != TerrainModifierStackKind::Volume)
        return "dropdown-icon--terrain-shape-painted";
    switch (entry.Shape)
    {
    case Components::TerrainVolumeShape::Rectangle: return "dropdown-icon--terrain-shape-rectangle";
    case Components::TerrainVolumeShape::Circle: return "dropdown-icon--terrain-shape-circle";
    case Components::TerrainVolumeShape::SplinePath: return "dropdown-icon--terrain-shape-spline-path";
    case Components::TerrainVolumeShape::SplineArea: return "dropdown-icon--terrain-shape-spline-area";
    case Components::TerrainVolumeShape::Global: return "dropdown-icon--terrain-shape-global";
    }
    return "";
}

// The shape's word, then what the word leaves out.
std::string ShapeTooltip(const TerrainECS::TerrainModifierStackEntry& entry, const std::string& shape)
{
    if (entry.BaseRelief)
        return shape + ": the ground of this terrain, applied before every other modifier.";
    if (entry.Kind != TerrainModifierStackKind::Volume)
        return shape + ": the area that the strokes of your Terrain Brush cover.";
    if (entry.Shape == Components::TerrainVolumeShape::Global)
        return shape + ": covers the whole terrain.";
    return shape;
}

// The shape Painted already says that the brush made the area, so a painted row's effect is the verb alone.
const char* HandEffectWord(TerrainModifierStackKind kind)
{
    switch (kind)
    {
    case TerrainModifierStackKind::HandSculpt: return "Sculpt";
    case TerrainModifierStackKind::HandPaint: return "Paint";
    case TerrainModifierStackKind::HandColor: return "Color";
    case TerrainModifierStackKind::Volume: break;
    }
    return "";
}

// The reason in the form of EntityActivityReason: a state, a colon and the cause. A noise that another replaces
// names the base (FindGeneratedNoiseVolume), which is the entity the user changes.
std::string SkipReasonText(ECS::World& world, TerrainECS::TerrainModifierSkip skip)
{
    using TerrainECS::TerrainModifierSkip;
    switch (skip)
    {
    case TerrainModifierSkip::BaseElsewhere:
    {
        const ECS::EntityHandle base =
            TerrainECS::FindGeneratedNoiseVolume(world, TerrainECS::GeneratedNoiseCandidates::SwitchedOn);
        return "Skipped: \"" + EntityDisplayName(world, base) + "\" is the base. Only one Global Noise is used.";
    }
    case TerrainModifierSkip::BaseUnused: return "Skipped: a Generated noise makes only the base of a Flat terrain.";
    case TerrainModifierSkip::SplineOff: return "Skipped: its spline is off.";
    case TerrainModifierSkip::StampOnWholeTerrain: return "Skipped: a Stamp needs a Circle or Rectangle shape.";
    case TerrainModifierSkip::NoEffect: return "Skipped: it has no effect that is switched on.";
    case TerrainModifierSkip::None: break;
    }
    return {};
}

std::string_view EffectTitle(ECS::ComponentTypeId type)
{
    const TerrainECS::TerrainEffectTypeInfo* info = TerrainECS::FindTerrainEffectType(type);
    return info ? info->Title : std::string_view("Effect");
}

// The effects that are switched on, as the stack lists them. A volume whose effects are all off says so, and only a
// volume with no effect component says No Effect.
void DescribeEffects(const ECS::World& world, const TerrainECS::TerrainModifierStackEntry& entry,
                     TerrainModifierRowText& text)
{
    if (entry.Kind != TerrainModifierStackKind::Volume)
    {
        text.Effects = HandEffectWord(entry.Kind);
        text.EffectsTooltip = text.Effects;
        return;
    }
    if (entry.Effects.empty())
    {
        const bool effectsOff = TerrainECS::HasTerrainEffect(world, entry.Entity);
        text.Effects = effectsOff ? kEffectsOffWord : kNoEffectWord;
        text.EffectsTooltip = effectsOff ? kEffectsOffTooltip : kNoEffectTooltip;
        return;
    }
    if (entry.Effects.size() == 1)
        text.Effects = EffectTitle(entry.Effects.front());
    else
        text.Effects = std::to_string(entry.Effects.size()) + " Effects";
    for (ECS::ComponentTypeId type : entry.Effects)
    {
        if (!text.EffectsTooltip.empty())
            text.EffectsTooltip += "\n";
        text.EffectsTooltip += EffectTitle(type);
    }
}

// Writes only what differs, so a row that shows the same modifier again asks for no new layout. A row whose layout
// did not load has no label: the loader logged the error that names the file.
void ShowLabel(Label* label, const std::string& text, const std::string& tooltip)
{
    if (!label)
        return;
    if (label->GetText() != text)
        label->SetText(text);
    if (label->GetTooltip() != tooltip)
        label->SetTooltip(tooltip);
}

// The width in logical pixels that a sheet gives `part`; 0 when it gives none.
float SheetWidth(const UIElement& part)
{
    const StyleLength& width = part.GetResolvedStyle().Layout.Width;
    return width.IsPx() ? width.Value : 0.0f;
}
} // namespace

TerrainModifierRowText TerrainModifierRow::Describe(ECS::World& world, const TerrainECS::TerrainModifierStackEntry& entry)
{
    TerrainModifierRowText text;
    text.Name = EntityDisplayName(world, entry.Entity);
    text.Shape = ShapeText(entry);
    text.ShapeIconClass = ShapeIconClass(entry);
    text.ShapeTooltip = ShapeTooltip(entry, text.Shape);
    DescribeEffects(world, entry, text);
    const bool global =
        entry.Kind == TerrainModifierStackKind::Volume && entry.Shape == Components::TerrainVolumeShape::Global;
    text.SwitchTooltip = global ? kGlobalSwitchTooltip : kSwitchTooltip;
    text.InactiveReason = EntityActivityReason(world, DescribeEntityActivity(world, entry.Entity));
    text.SkipReason = SkipReasonText(world, entry.Skip);
    if (entry.Kind == TerrainModifierStackKind::Volume)
        if (const std::optional<TerrainECS::FlattenWall> wall = TerrainECS::FindFlattenWall(world, entry.Entity))
            text.WallWarning = TerrainECS::DescribeFlattenWall(*wall);
    text.Enabled = entry.Enabled;
    return text;
}

TerrainModifierRow::TerrainModifierRow(std::function<void(const TerrainModifierRow& row, bool enabled)> onSwitch)
{
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    if (std::unique_ptr<UIElement> layout = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds))
    {
        // The row takes the layout root's place: its classes and its parts.
        for (const std::string& name : layout->GetClasses())
            AddClass(name);
        m_Switch = dynamic_cast<EnableDot*>(layout->FindById(HashStringId(kSwitchId)));
        m_Content = layout->FindById(HashStringId(kContentId));
        m_Name = dynamic_cast<Label*>(layout->FindById(HashStringId(kNameId)));
        m_WallMark = layout->FindById(HashStringId(kWallMarkId));
        m_ShapeIcon = layout->FindById(HashStringId(kShapeIconId));
        m_Shape = dynamic_cast<Label*>(layout->FindById(HashStringId(kShapeId)));
        m_Effects = dynamic_cast<Label*>(layout->FindById(HashStringId(kEffectsId)));
        while (!layout->GetChildren().empty())
            AddChild(layout->TakeChild(layout->GetChildren().front().get()));
    }
    if (m_Switch)
        m_Switch->SetOnValueChanged(
            [this, onSwitch = std::move(onSwitch)](const bool& enabled) { onSwitch(*this, enabled); });
}

void TerrainModifierRow::Show(const TerrainModifierRowText& text)
{
    const bool inactive = !text.InactiveReason.empty();
    const bool skipped = !text.SkipReason.empty();
    // One look for "has no effect now": the switch is off, the entity is, or the bake skips the modifier. Each part
    // fades on its own, so the skip mark keeps full opacity, as the switch does.
    const bool off = !text.Enabled || inactive || skipped;
    for (Label* part : {m_Name, m_Shape, m_Effects})
        if (part)
            UIUtil::SetClassPresent(*part, kPartOffClass, off);
    if (m_ShapeIcon)
        UIUtil::SetClassPresent(*m_ShapeIcon, kPartOffClass, off && !skipped);
    std::string reason = text.SkipReason;
    if (inactive)
        reason = text.InactiveReason;
    else if (!text.Enabled)
        reason = kSwitchedOffReason;
    // The shape is always in the tooltip: a narrow row shows only its icon, and a skipped row shows its state.
    std::string rowTooltip = text.ShapeTooltip;
    if (!reason.empty())
        rowTooltip += "\n" + reason;
    if (!text.WallWarning.empty())
        rowTooltip += "\n" + text.WallWarning;
    if (GetTooltip() != rowTooltip)
        SetTooltip(rowTooltip);
    if (m_WallMark)
    {
        UIUtil::SetShown(*m_WallMark, !text.WallWarning.empty());
        if (m_WallMark->GetTooltip() != text.WallWarning)
            m_WallMark->SetTooltip(text.WallWarning);
    }
    if (m_Switch)
    {
        if (m_Switch->GetValue() != text.Enabled)
            m_Switch->SetValueWithoutNotify(text.Enabled);
        if (m_Switch->IsInactive() != inactive)
            m_Switch->SetInactive(inactive);
        if (m_Switch->GetTooltip() != text.SwitchTooltip)
            m_Switch->SetTooltip(text.SwitchTooltip);
    }
    ShowLabel(m_Name, text.Name, {});
    // A skipped row shows its state where the shape is, so no shape's icon stands beside the word Skipped. The
    // word has no tooltip of its own: the pointer on it shows the row's tooltip, which keeps the shape.
    const std::string iconClass = skipped ? std::string(kSkippedIconClass) : text.ShapeIconClass;
    if (m_ShapeIcon && iconClass != m_ShapeIconClass)
    {
        if (!m_ShapeIconClass.empty())
            m_ShapeIcon->RemoveClass(m_ShapeIconClass);
        if (!iconClass.empty())
            m_ShapeIcon->AddClass(iconClass);
        m_ShapeIconClass = iconClass;
    }
    ShowLabel(m_Shape, skipped ? std::string(kSkippedWord) : text.Shape, {});
    ShowLabel(m_Effects, text.Effects, text.EffectsTooltip);
}

void TerrainModifierRow::OnPostLayout()
{
    UIElement::OnPostLayout();
    if (!m_Switch || !m_Content || !m_ShapeIcon || !m_Shape || !m_Effects)
        return;
    const LayoutInputs& row = GetResolvedStyle().Layout;
    const float contentGap = m_Content->GetResolvedStyle().Layout.ColumnGap;
    const float shapeColumnWidth = SheetWidth(*m_ShapeIcon) +
                                   m_Shape->GetParent()->GetResolvedStyle().Layout.ColumnGap + SheetWidth(*m_Shape);
    // The narrowest row that shows the shape's word, and the narrowest that also shows the effects. They do not read
    // the wall mark, which takes its width from the name, so every row hides the same parts at one width.
    const float shapeWordRowWidth = row.Padding.Left + row.Padding.Right + SheetWidth(*m_Switch) + row.ColumnGap +
                                    kNameWidthBesideParts + contentGap + shapeColumnWidth;
    const float effectsRowWidth = shapeWordRowWidth + contentGap + SheetWidth(*m_Effects);

    const float width = GetLayoutWidth();
    const bool effectsShown = width >= effectsRowWidth;
    const bool shapeWordShown = width >= shapeWordRowWidth;
    if (effectsShown == m_EffectsShown && shapeWordShown == m_ShapeWordShown)
        return;
    m_EffectsShown = effectsShown;
    m_ShapeWordShown = shapeWordShown;
    UIUtil::SetShown(*m_Effects, effectsShown);
    UIUtil::SetShown(*m_Shape, shapeWordShown);
}

} // namespace GameEngine::Editor
