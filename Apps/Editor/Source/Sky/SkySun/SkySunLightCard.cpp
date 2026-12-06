#include "Sky/SkySun/SkySunLightCard.h"

#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunIlluminance.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Sky/SkySun/SkySunReadoutText.h"
#include "UI/Controls/CollapsibleInfoCard.h"
#include "UI/StyleUtil.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace GameEngine
{
namespace
{
namespace SunIlluminance = Components::SkySunIlluminance;

// The tooltip of a clock row while the sky follows a light.
constexpr const char* kFollowedClockRowTooltip =
    "The sky follows a directional light, so this does not move the sun. The card under Sun Light says how to "
    "move the sun with Time of Day.";

// What the Sun Light card and the clock rows show, read once per inspector refresh. The card's text is
// empty while the sky drives a linked directional light.
struct SunLightCardState
{
    std::string Text;
    bool FollowsALight = false;

    bool operator==(const SunLightCardState&) const = default;
};

SunLightCardState ReadSunLightCardState(ECS::World& world, const Components::SkyEnvironment& sky)
{
    const ECS::EntityHandle followed = SunIlluminance::FollowedSunLight(world, sky);
    SunLightCardState state;
    state.FollowsALight = followed.IsValid();
    const bool linkedDirectional = SunIlluminance::EditableSunLight(world, sky).IsValid();
    if (linkedDirectional && !state.FollowsALight)
        return state;
    SkySunLightLink link;
    link.FollowsTheLink = linkedDirectional;
    if (world.IsValid(sky.SunLight) && !linkedDirectional)
        link.NotDirectionalName = Editor::EntityDisplayName(world, sky.SunLight);
    if (state.FollowsALight)
        link.FollowedName = Editor::EntityDisplayName(world, followed);
    if (!linkedDirectional)
        link.DirectionalLights = SunIlluminance::SunCandidateCount(world);
    link.HandSetSun = !sky.AutoSunMoon;
    state.Text = SkySunLightCardLine(link);
    return state;
}

// The card shows `text`, or hides when it is empty.
void ShowSunLightCard(EditorUI::CollapsibleInfoCard& note, const std::string& text)
{
    if (!text.empty() && note.GetFullText() != text)
        note.SetText(text);
    UIUtil::SetShown(note, !text.empty());
}

// Turns the clock rows off while the sky follows a light, each with the tooltip that says why, and back on
// with the tooltips they were built with.
void SetSkyClockRowsFollowed(const SkyClockRows& rows, bool followed)
{
    for (const SkyClockRow& row : rows.Rows)
    {
        InspectorUI::SetSubtreeEnabled(row.Row, !followed);
        for (const auto& [label, tooltip] : row.LabelTooltips)
            label->SetTooltip(followed ? std::string(kFollowedClockRowTooltip) : tooltip);
    }
}

// Keeps the card and the clock rows on the scene's lights, which can change, appear or go away. It runs
// inside the inspector's refresh, so it changes its own elements only: a rebuild of the inspector here
// would free the refresh list while it runs.
void FollowSkySunLightCard(const std::function<ECS::World*()>& getWorld, ECS::EntityHandle skyEntity,
                           EditorUI::CollapsibleInfoCard& note, const SkyClockRows& clockRows,
                           std::optional<SunLightCardState>& last)
{
    ECS::World* world = getWorld ? getWorld() : nullptr;
    const auto* sky = world && world->IsValid(skyEntity) ? world->GetComponent<Components::SkyEnvironment>(skyEntity)
                                                          : nullptr;
    if (!sky)
        return;
    SunLightCardState now = ReadSunLightCardState(*world, *sky);
    if (last && now == *last)
        return;
    if (!last || now.Text != last->Text)
        ShowSunLightCard(note, now.Text);
    if (!last || now.FollowsALight != last->FollowsALight)
        SetSkyClockRowsFollowed(clockRows, now.FollowsALight);
    last = std::move(now);
}

void CollectLabelTooltips(UIElement& node, SkyClockRow& row)
{
    for (const auto& child : node.GetChildren())
    {
        if (child->HasClass("inspector-label"))
            row.LabelTooltips.emplace_back(child.get(), child->GetTooltip());
        CollectLabelTooltips(*child, row);
    }
}
} // namespace

void AddSkyClockRow(SkyClockRows& rows, UIElement* rowOrControl)
{
    if (!rowOrControl)
        return;
    UIElement* row = rowOrControl->HasClass("inspector-row") ? rowOrControl : InspectorUI::RowOfControl(rowOrControl);
    if (!row)
        return;
    SkyClockRow entry;
    entry.Row = row;
    CollectLabelTooltips(*row, entry);
    rows.Rows.push_back(std::move(entry));
}

void AddSkySunLightCard(UIElement* parent, const InspectorContext& ctx, std::shared_ptr<const SkyClockRows> clockRows)
{
    ECS::World* w = ctx.World;
    const auto* sky = w ? w->GetComponent<Components::SkyEnvironment>(ctx.Entity) : nullptr;
    if (!parent || !sky || !clockRows)
        return;

    EditorUI::CollapsibleInfoCard* note = InspectorUI::AddInfoCard(parent, ReadSunLightCardState(*w, *sky).Text);
    ShowSunLightCard(*note, note->GetFullText());
    if (!ctx.SimulationRefreshCallbacks)
        return;
    // The first refresh sets the clock rows, which the inspector finishes adding after the card.
    auto last = std::make_shared<std::optional<SunLightCardState>>();
    ctx.SimulationRefreshCallbacks->push_back([getWorld = ctx.GetWorld, e = ctx.Entity, note, clockRows, last]()
                                              { FollowSkySunLightCard(getWorld, e, *note, *clockRows, *last); });
}

} // namespace GameEngine
