#include "Inspectors/FarRepresentation/ModelImpostor/ModelImpostorList.h"

#include "AssetCore/GUID.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "FarRepresentation/FarRefusal.h"
#include "FarRepresentation/FarRepresentationBakeService.h"
#include "Inspectors/FarRepresentation/FarForm/FarFormStatusView.h"
#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <format>
#include <optional>
#include <string_view>

namespace GameEngine::Editor
{

namespace
{

using Engine::Renderer::FarBakeState;
using Engine::Renderer::FarFormPlacements;
using Engine::Renderer::FarModelPlacements;
using Engine::Renderer::FarPlacementResult;
using Engine::Renderer::FarPlacementResults;
using Engine::Renderer::kMaxFarFormsPerModel;

constexpr const char* kSelectTooltip = "Select the first placement that this line counts.";
constexpr const char* kWaitingNotice = "This impostor has no file yet. It bakes when one of its placements comes near "
                                       "its switch size in a Scene or Game view, and when a build needs it.";

uint32 PlacementsOfFarForm(const FarModelPlacements* placements, uint64 identity)
{
    if (!placements)
        return 0u;
    for (const FarFormPlacements& farForm : placements->PlacementsPerFarForm)
        if (farForm.Identity == identity)
            return farForm.Count;
    return 0u;
}

// FormatCount with a no-break space after the number, so a narrow panel never puts "128" and "placements" on two
// lines. The digits hold no space, so the first space is the one after them.
std::string CountOnOneLine(std::size_t count, std::string_view singular, std::string_view plural)
{
    std::string text = FormatCount(count, singular, plural);
    text.replace(text.find(' '), 1, kNoBreakSpace);
    return text;
}

// The last sentence of a row's tooltip: what a click shows of an impostor in its state. Empty when the click shows
// nothing new: the row is selected, the impostor has no atlas yet, or a line of the list states its failure.
const char* SelectHint(FarBakeState state, bool selected, uint32 placements)
{
    if (selected)
        return "";
    switch (state)
    {
    case FarBakeState::Baked: return "Select to see its atlas below.";
    case FarBakeState::Failed: return placements != 0u ? "" : "Select to see the cause.";
    case FarBakeState::WaitingToBeSeenFar: return "Select it, then click Bake now below.";
    default: return "";
    }
}

FarFormRow::Content RowOf(const FarFormSummary& farForm, const FarModelPlacements* placements, bool selected)
{
    FarFormRow::Content row;
    row.Materials = ImpostorMaterialNames(farForm.Combination);
    const uint32 count = PlacementsOfFarForm(placements, ComputeFarIdentityHash(farForm.Model, farForm.Combination));
    Vector<std::string> sentences;
    for (const FarFormStatusView::MaterialRow& material : FarFormStatusView::RowsOf(farForm.Model, farForm.Combination))
        sentences.push_back(std::format("{}: {}.", material.Submesh, material.Material));
    if (farForm.State == FarBakeState::WaitingToBeSeenFar)
        sentences.push_back("It bakes when one of its placements comes near its switch size in a Scene or Game view, "
                            "and when a build needs it.");
    if (std::string switchTooltip = FarFormStatusView::SwitchTooltip(farForm); !switchTooltip.empty())
        sentences.push_back(std::move(switchTooltip));
    if (const std::string hint = SelectHint(farForm.State, selected, count); !hint.empty())
        sentences.push_back(hint);
    row.Tooltip = Join(sentences, " ");
    row.Detail = CountOnOneLine(count, "placement", "placements");
    // The file on disk: the current file once baked, else the last baked file, which stays while the impostor bakes
    // again and after its bake failed.
    if (farForm.FileBytes != 0u)
        row.Detail = std::format("{}, {}", row.Detail, FormatByteSize(farForm.FileBytes));
    row.Switch = FarFormStatusView::SwitchText(farForm);
    row.State = FarFormStatusView::StateText(farForm);
    row.StateVariant = FarFormStatusView::StateVariant(farForm);
    return row;
}

// The first line: the count of impostors and the limit, then the size of their files on disk (a current file, or the
// file of the last good bake), which is the sum of the sizes the rows show, so the two never round apart. No size before
// an impostor has a file; while only some have one, the line says how many the size counts.
std::string CountLine(std::span<const FarFormSummary> farForms)
{
    uint64 totalBytes = 0;
    std::size_t baked = 0;
    for (const FarFormSummary& farForm : farForms)
        if (farForm.FileBytes != 0u)
        {
            totalBytes += ShownByteSize(farForm.FileBytes);
            ++baked;
        }
    const std::string count =
        std::format("{} ({} at most)", CountOnOneLine(farForms.size(), "impostor", "impostors"), kMaxFarFormsPerModel);
    if (baked == 0u)
        return count;
    if (baked == farForms.size())
        return std::format("{}, {}", count, FormatByteSize(totalBytes));
    return std::format("{}, {} baked, {}", count, baked, FormatByteSize(totalBytes));
}

// The button that selects the first of `count` placements.
std::string SelectLabel(std::size_t count)
{
    return count == 1 ? std::string("Select the placement") : std::format("Select the first of {}", count);
}

// The placements that one reason stops, in the order the placement results keep them.
struct RefusalGroup
{
    FarRefusal Refusal;
    Vector<ECS::EntityHandle> Roots;
};

void AddToGroup(Vector<RefusalGroup>& groups, const FarRefusal& refusal, ECS::EntityHandle root)
{
    for (RefusalGroup& group : groups)
        if (group.Refusal == refusal)
        {
            group.Roots.push_back(root);
            return;
        }
    groups.push_back({refusal, {root}});
}

bool GroupBefore(const RefusalGroup& first, const RefusalGroup& second)
{
    if (first.Refusal.Reason != second.Refusal.Reason)
        return first.Refusal.Reason < second.Refusal.Reason;
    return first.Refusal.Submesh < second.Refusal.Submesh;
}

Vector<RefusalGroup> GroupRefusals(const FarModelPlacements& placements, const FarPlacementResults& results)
{
    Vector<RefusalGroup> groups;
    for (ECS::EntityHandle root : placements.CannotBake)
        if (const FarPlacementResult* result = results.Find(root))
            if (const std::optional<FarRefusal> refusal = RefusalOf(*result))
                AddToGroup(groups, *refusal, root);
    for (ECS::EntityHandle root : placements.Refused)
        AddToGroup(groups, FarRefusal{}, root);
    std::sort(groups.begin(), groups.end(), GroupBefore);
    return groups;
}

void AddLine(ModelImpostorList& list, std::string text, ECS::EntityHandle target, std::size_t count,
             EditorUI::InspectorNotice::Kind kind)
{
    list.Content.Notices.push_back({std::move(text), SelectLabel(count), kSelectTooltip, kind});
    list.NoticeTargets.push_back(target);
}

void AddRefusalLines(ModelImpostorList& list, const GUID& model, const FarModelPlacements& placements,
                     const FarPlacementResults& results, std::span<const FarFormSummary> farForms)
{
    for (const RefusalGroup& group : GroupRefusals(placements, results))
    {
        Vector<std::string> sentences{std::format("{} cannot make an impostor: {}",
                                                  CountOnOneLine(group.Roots.size(), "placement", "placements"),
                                                  FarRefusalReason(model, group.Refusal))};
        if (group.Refusal.Reason == FarRefusal::Kind::OverTheLimit)
        {
            if (std::string failed = FarFormStatusView::FailedCountSentence(farForms); !failed.empty())
                sentences.push_back(std::move(failed));
            if (placements.RankProvisional)
                sentences.push_back("The order of the limit is provisional until the build's scenes are read.");
        }
        AddLine(list, Join(sentences, " "), group.Roots.front(), group.Roots.size(),
                EditorUI::InspectorNotice::Kind::Warning);
    }
}

void AddFailedLines(ModelImpostorList& list, const FarModelPlacements& placements, std::span<const FarFormSummary> farForms)
{
    for (const FarFormSummary& farForm : farForms)
    {
        if (farForm.State != FarBakeState::Failed)
            continue;
        const uint64 identity = ComputeFarIdentityHash(farForm.Model, farForm.Combination);
        for (const FarFormPlacements& formed : placements.PlacementsPerFarForm)
            if (formed.Identity == identity)
                AddLine(list,
                        std::format("{} cannot make an impostor: {}",
                                    CountOnOneLine(formed.Count, "placement", "placements"),
                                    FarFormStatusView::FailedNotice(farForm.Failure)),
                        formed.First, formed.Count, EditorUI::InspectorNotice::Kind::Error);
    }
}

// The caption of the impostor's atlas: for its current file, the file's views and size and how the view size follows the
// switch; for an earlier file (a new bake runs or failed, or its preview is not made yet), that file's views and size
// under "Last good bake". Empty when the impostor shows no atlas.
std::string AtlasCaption(const FarFormSummary& farForm)
{
    if (farForm.PreviewIsEarlier)
        return std::format("Last good bake of {}: {}", ImpostorMaterialNames(farForm.Combination),
                           FarFormStatusView::FileCaption(farForm.Preview));
    if (farForm.State != FarBakeState::Baked)
        return {};
    return std::format("{}: {}", ImpostorMaterialNames(farForm.Combination),
                       FarFormStatusView::PreviewCaption(farForm.Switch, farForm.FileBytes));
}

std::string OutsideLine(uint32 parts)
{
    return std::format("{} this model outside a placed model, so {} mesh levels. To use an impostor, drag the model "
                       "into the scene again.",
                       FormatCount(parts, "part draws", "parts draw"), parts == 1u ? "it draws its" : "they draw their");
}

} // namespace

std::string ImpostorMaterialNames(const FarCombination& combination)
{
    Vector<std::string> names;
    for (const GUID& material : combination.Materials)
        if (!material.IsNull())
            names.push_back(FarFormStatusView::MaterialName(material));
    return Join(names, ", ");
}

ModelImpostorList BuildModelImpostorList(const GUID& model, bool impostorOn, std::span<const FarFormSummary> farForms,
                                         const FarPlacementResults* results, std::optional<uint64> selected)
{
    ModelImpostorList list;
    if (!impostorOn)
    {
        list.Content.Count = "Impostor is off for this model.";
        return list;
    }
    list.Content.CountTooltip =
        std::format("A model has at most {} impostors, one for each set of materials that its placements use. A "
                    "place frees only when no placement uses its materials; a failed impostor counts toward the "
                    "model's {} until its cause is fixed.",
                    kMaxFarFormsPerModel, kMaxFarFormsPerModel);
    const FarModelPlacements* placements = results ? results->PlacementsOf(model) : nullptr;
    const uint32 outside = placements ? placements->PartsOutside : 0u;
    if (placements)
    {
        AddRefusalLines(list, model, *placements, *results, farForms);
        AddFailedLines(list, *placements, farForms);
    }
    const bool anyPlacement = placements && placements->Placements != 0u;
    if (!farForms.empty())
    {
        for (std::size_t index = 0; selected && index < farForms.size(); ++index)
            if (ComputeFarIdentityHash(model, farForms[index].Combination) == *selected)
                list.Content.Selected = index;
        for (std::size_t index = 0; index < farForms.size(); ++index)
            list.Content.Rows.push_back(RowOf(farForms[index], placements, index == list.Content.Selected));
        list.Content.Count = CountLine(farForms);
        // A failed impostor that a placement uses has a line with its cause, so its notice would read twice.
        const FarFormSummary& shown = farForms[list.Content.Selected];
        if (shown.State == FarBakeState::Failed &&
            PlacementsOfFarForm(placements, ComputeFarIdentityHash(model, shown.Combination)) == 0u)
            list.SelectedNotice = FarFormStatusView::FailedNotice(shown.Failure);
        else if (shown.State == FarBakeState::Baked)
        {
            FarFormStatusView::MatchNoticeText notice = FarFormStatusView::MatchNotice(shown);
            list.SelectedNotice = std::move(notice.Text);
            list.SelectedNoticeKind = notice.Kind;
        }
        else if (shown.State == FarBakeState::WaitingToBeSeenFar)
        {
            list.SelectedNotice = kWaitingNotice;
            list.SelectedNoticeKind = EditorUI::InspectorNotice::Kind::Information;
            list.SelectedBakesOnRequest = true;
        }
        list.SelectedCaption = AtlasCaption(shown);
    }
    else if (anyPlacement)
        list.Content.Count = "No impostor yet.";
    else if (outside == 0u)
        list.Content.Count = "No placement of this model is in the open scene.";
    else
    {
        list.Content.Count = OutsideLine(outside);
        return list;
    }
    if (outside != 0u)
    {
        list.Content.Notices.push_back({OutsideLine(outside), {}, {}, EditorUI::InspectorNotice::Kind::Information});
        list.NoticeTargets.push_back({});
    }
    return list;
}

} // namespace GameEngine::Editor
