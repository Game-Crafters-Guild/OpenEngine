#include "Terrain/TerrainRule/TerrainRuleRows.h"

#include "InspectorRegistry.h"

#include "Components/Terrain/Terrain.h"
#include "Mathematics/Interpolation.h"
#include "Terrain/TerrainTypes.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "ECS/World.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Terrain/TerrainRule/TerrainRuleAddPicker.h"
#include "Terrain/TerrainRule/TerrainRuleEdit.h"
#include "Terrain/TerrainRule/TerrainRuleNotices.h"
#include "Terrain/TerrainInteractiveModifierEdit.h"
#include "Terrain/TerrainRoleMaterials.h"
#include "Terrain/TerrainRule/TerrainRuleConditionVocabulary.h"
#include "Terrain/TerrainRule/TerrainRuleWeightProfileStrip.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ReorderableSectionList.h"
#include "UI/EditorIcons.h"
#include "UI/Controls/CollapsibleInfoCard.h"
#include "UI/InfoCard.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/StyleProperties.h"
#include "UndoRedo/UndoRedoService.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"

#include <algorithm>
#include <array>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{

using namespace Components;
using namespace InspectorDrag;
namespace Vocab = Editor::TerrainRuleVocabulary;

using RulesEffect = TerrainSurfaceRulesEffect;
using Kind = TerrainRuleConditionKind;
using Curve = TerrainRuleFalloffCurve;

constexpr const char* kRulesStyleAssetPath = "UI/inspectors/TerrainSurfaceRules/TerrainSurfaceRules.css";

// The albedo thumbnail beside the result-material picker. Sized to the picker's
// own row rather than to the image: it identifies the material at a glance and
// the library inspector's cards are where a texture is actually inspected.
constexpr float kMaterialThumbnailSizePx = 16.0f;
constexpr float kMaterialThumbnailGapPx = 6.0f;
// Asked of the thumbnail service in pixels. Below its cache's long edge, so the
// request is answered rather than declined to the full-resolution source.
constexpr int kMaterialThumbnailRequestPx = 32;

// The feather slider spans a quarter of the condition's domain. A feather wider
// than that is a ramp with no plateau left, which the numeric field still
// accepts — the slider covers the useful range rather than the legal one.
constexpr float kFeatherSliderMaxFraction = 0.25f;

// Digits a numeric field shows. FloatField's UNFOCUSED formatter is already
// adaptive, but its FOCUSED one is a shortest-round-trip print — and a label
// scrub leaves the field focused, so mid-drag it rendered the raw float
// (4.7999997, whose caret sat on the decimal point and made it ambiguous with
// 47,999,997). Pinning the places fixes both display modes at once.
constexpr int kUnitFieldDecimals = 2; // Strength, which has no condition kind

// Fields take their digits from the SAME place the captions do, so the two can
// never disagree about how precise this kind is.
int BandFieldDecimals(Kind kind) { return Vocab::ConditionDecimals(kind); }

// True when a band's high value is a height band's "No limit".
bool BandHighHasNoLimit(Kind kind, float32 high)
{
    return kind == Kind::HeightMeters && high == TerrainECS::kDefaultHeightDomainMaxMeters;
}

// `text` and the unit of the measure by name: ", in meters." or ", in degrees."; a 0 to 1 measure names its scale.
std::string WithConditionUnit(std::string_view text, Kind kind)
{
    const std::string_view unit = Vocab::ConditionUnitName(kind);
    return std::string(text) + (unit.empty() ? std::string(", on the measure's scale of 0 to 1.")
                                             : ", in " + std::string(unit) + ".");
}

// Shows the condition's unit after a band or Feather value, spaced as the summary card writes it: the
// degree sign joins the number and a meter keeps a space. A field that reads "No limit" shows no unit.
void ShowConditionUnit(FloatField& field, Kind kind, bool noLimit)
{
    const std::string_view unit = Vocab::ConditionUnitSuffix(kind);
    field.SetSuffix(noLimit ? std::string() : TrimWhitespace(std::string(unit)));
    field.SetSuffixAlignment(SuffixAlignment::AfterText);
    if (!unit.empty() && unit.front() != ' ')
        field.AddClass("suffix-joined");
}

// The slider and the High field stop at the top of the domain. A height band with no upper limit keeps
// it while its high edge stays at the top. `storedHigh` is the high edge before the edit.
float32 KeepNoLimitAtTop(float32 high, float32 storedHigh, float32 domainMax)
{
    if (high >= domainMax && storedHigh >= TerrainECS::kDefaultHeightDomainMaxMeters)
        return storedHigh;
    return high;
}

// The rule as the primary entity stores it now, or null when the entity or the rule is gone.
const TerrainSurfaceRule* StoredRule(const RuleEditTarget& target, uint32 ruleIndex)
{
    if (!target.World || !target.World->IsValid(target.Entity))
        return nullptr;
    const auto* live = target.World->GetComponent<RulesEffect>(target.Entity);
    if (!live || ruleIndex >= live->RuleCount)
        return nullptr;
    return &live->Rules[ruleIndex];
}

// The band a two-handle drag reports: both handles move through one callback, so
// the edit is the pair, never one end of it.
struct RuleBand
{
    float32 Low = 0.0f;
    float32 High = 1.0f;
};

// Gives `edit` the band `edges` and puts the slider's handles on it. The slider's own handlers do not
// run, so one gesture is one edit. A low edge above the high edge is stored as typed.
void EditBand(Slider& band, RuleBand edges, const std::function<void(RuleBand)>& edit)
{
    edit(edges);
    band.SetRangeValuesWithoutNotify(edges.Low, edges.High);
}

// The band's Low and High fields. The edge handlers and the band's refresh outlive the builder, so
// they reach the fields through this holder, which the builder fills once both rows exist.
struct BandEdgeFields
{
    FloatField* Low = nullptr;
    FloatField* High = nullptr;
};

// The handler of a Low edit: the band from `low` to the High field's value.
std::function<void(float)> LowEdgeEdit(Slider* band, std::shared_ptr<const BandEdgeFields> fields,
                                       std::function<void(RuleBand)> edit)
{
    return [band, fields, edit](float low) { EditBand(*band, RuleBand{low, fields->High->GetValue()}, edit); };
}

// The handler of a High edit: the band from the Low field's value to `high`, with a height band's
// stored "No limit" kept while `high` is at the top of the domain.
std::function<void(float)> HighEdgeEdit(Slider* band, std::shared_ptr<const BandEdgeFields> fields,
                                        RuleEditTarget target, uint32 ruleIndex, uint32 conditionIndex,
                                        float32 domainMax, std::function<void(RuleBand)> edit)
{
    return [band, fields, target, ruleIndex, conditionIndex, domainMax, edit](float high) {
        const TerrainSurfaceRule* stored = StoredRule(target, ruleIndex);
        const float32 storedHigh = stored ? stored->Conditions[conditionIndex].Max : high;
        EditBand(*band, RuleBand{fields->Low->GetValue(), KeepNoLimitAtTop(high, storedHigh, domainMax)}, edit);
    };
}

// ---- shared edit plumbing --------------------------------------------------

// Drops keyboard focus (and with it the reverse-video selection and the caret)
// off whatever numeric field held it.
//
// Called when a SIBLING control starts a drag. A field keeps focus when the
// pointer goes down elsewhere — deliberately, there is a UI test asserting that
// — so dragging Strength left the Band field showing selected text with a caret
// abutting its digits, which reads as a value being edited by the drag. Nothing
// here touches the shared caret policy; it only stops pointing at this row.
void DropNumericFieldFocus(UIElement* anyElementInRow)
{
    if (!anyElementInRow)
        return;
    if (UIManager* manager = anyElementInRow->GetOwnerManager())
        manager->ClearFocus();
}

// Wraps an interactive (preview, commit) pair so the terrain preview-cadence
// throttle is held for the whole gesture.
//
// Without this the modifier system never sees a drag: its coalescing branch is
// gated on TerrainService::IsInteractiveModifierEdit, and a rules edit on a
// GLOBAL volume dirties every resident tile, so each mouse-move would re-bake
// the world. The arm is shared by BOTH lambdas so that destroying the widget —
// which is what an Inspector rebuild does mid-drag, and the mouse-up that would
// have released then never arrives — releases it too.
//
// That release-on-destruction path is argued from the ownership graph (the
// lambdas own the arm, the control owns the lambdas, the Inspector owns the
// control) and pinned by TerrainInteractiveEditArm's own destruction test. It is
// NOT covered by a test that destroys a live widget mid-drag; EditorTests builds
// no Inspector.
template <typename V>
std::pair<std::function<void(V)>, std::function<void(V)>>
HoldThrottleForGesture(ComponentInteractiveHandlers<V> handlers,
                       UIElement* focusHost)
{
    auto arm = std::make_shared<Editor::TerrainInteractiveModifierEditArm>();
    auto preview = std::move(handlers.Preview);
    auto commit = std::move(handlers.Commit);
    return {[arm, preview, focusHost](V v) {
                // First preview of a gesture: whatever numeric field still holds
                // focus is not the thing being dragged, and its selection and
                // caret read as an edit in progress on the wrong control.
                if (!arm->IsArmed())
                    DropNumericFieldFocus(focusHost);
                arm->Arm();
                preview(v);
            },
            // Commits the value first: the release lets the settle bake run on a
            // later frame, and it must read the committed value, not the one
            // before it.
            [arm, commit](V v) {
                commit(v);
                arm->Release();
            }};
}

// `onAfter` runs once per preview and once on commit, AFTER the edit has been
// mirrored to every co-selected entity — which is why it takes no value and
// re-reads the primary instead. Optional: rows with nothing to redraw omit it.
template <typename V, typename ApplyFn>
std::pair<std::function<void(V)>, std::function<void(V)>>
MakeRuleDragHandlers(const InspectorContext& ctx, const std::string& name, ApplyFn&& apply,
                     std::function<void()> onAfter = {})
{
    auto componentHandlers = MakeComponentInteractiveHandlers<RulesEffect, V>(
        ctx.World, ctx.Entity, ctx.ChangeNotifications, ctx.Undo, name,
        [apply = std::forward<ApplyFn>(apply)](RulesEffect& u, V v) {
            apply(u, v);
            u.ProvisionedDefaults = false;
        },
        GetAdditionalEntities(ctx), ctx.GetWorld);
    auto handlers = HoldThrottleForGesture<V>({std::move(componentHandlers.Preview), std::move(componentHandlers.Commit)},
                                              ctx.Parent);

    if (!onAfter)
        return handlers;

    auto preview = std::move(handlers.first);
    auto commit = std::move(handlers.second);
    return {[preview, onAfter](V v) {
                preview(v);
                onAfter();
            },
            [commit, onAfter](V v) {
                commit(v);
                onAfter();
            }};
}

// ---- small UI pieces -------------------------------------------------------

// Channel labels with no terrain to read a binding from. An empty option list
// would leave a picker that cannot be opened or read.
std::vector<Dropdown::Option> ChannelIndexOptions()
{
    std::vector<Dropdown::Option> options;
    // Qualified: `using namespace Components` puts the Terrain COMPONENT in scope
    // alongside the GameEngine::Terrain namespace this constant lives in.
    for (uint32 i = 0; i < ::GameEngine::Terrain::kMaxTerrainMaterialLayers; ++i)
        options.push_back({std::to_string(i), "Channel " + std::to_string(i)});
    return options;
}

// The albedo the rule's result material shades with, as a small image beside the
// picker — or nothing at all.
//
// NOTHING AT ALL is the answer, not a fallback, whenever an image does not
// resolve. An element with an unresolvable background renders as an EMPTY chip
// (no colour is set and the tint resets), indistinguishable from a thumbnail
// that merely failed to load. That ambiguity is what retired the tint swatch
// this replaces — its white fallback matched a genuinely white tint — and an
// empty chip here would reintroduce the same defect under a new name.
//
// The albedo TEXTURE is shown rather than the tint because it is the half that
// differs between materials: a rock and a grass both carry white tints and never
// the same image.
//
// SYNCHRONOUS by construction. IThumbnailProvider::GetOrRequest invokes onReady
// from a decode worker (TextureThumbnailHandler.h) and nothing here may touch the
// UI tree off the UI thread, so this takes the immediate answer and passes no
// callback at all. For a texture under the assets root that answer is non-empty:
// the service hands back the source image while its downscaled cache entry is
// generated, and the request this queues is what makes the next build cheap.
void AddMaterialThumbnail(UIElement* field, IThumbnailProvider* thumbnails,
                          const GUID& albedoTexture, const std::string& materialName)
{
    if (!field || !thumbnails || albedoTexture.IsNull())
        return;

    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return;

    AssetMetadata metadata{};
    if (!engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(albedoTexture, metadata))
        return;
    // Type-gated before the request, not after it: GetOrRequest dispatches on the
    // asset's type, and a slot pointing at a model or a material would queue a
    // live orbit render for a 16px chip and answer with an `engine:` resource
    // name this row has no business binding.
    if (metadata.Type != AssetType::Texture || metadata.Path.empty())
        return;

    const std::string image =
        thumbnails->GetOrRequest(metadata.Path, kMaterialThumbnailRequestPx, nullptr);
    if (image.empty())
        return;

    auto thumbnail = std::make_unique<UIElement>();
    thumbnail->Style()
        .Set(Style::Width, StyleLength::Px(kMaterialThumbnailSizePx))
        .Set(Style::Height, StyleLength::Px(kMaterialThumbnailSizePx))
        .Set(Style::MinWidth, StyleLength::Px(kMaterialThumbnailSizePx))
        .Set(Style::FlexShrink, 0.0f);
    UI::Layout::SetBackgroundPath(*thumbnail, image);
    // The material's NAME. The picker beside it already says what the row does,
    // and the one thing a 16px image cannot state is which of two similar-looking
    // materials it came from.
    thumbnail->SetTooltip(materialName);
    field->AddChild(std::move(thumbnail));
}

// ---- the condition widget --------------------------------------------------

// Re-maps a band when its unit changes. The two slope units are different
// MEASUREMENTS, not one rescaled, so no conversion is correct — keeping the same
// fraction of the domain at least keeps the band alive and visible, where a
// clamp would collapse a 34-90 degree band onto the single value 1.0.
void RemapBandToDomain(TerrainRuleCondition& condition, Vocab::ConditionDomain from,
                       Vocab::ConditionDomain to)
{
    const float32 fromSpan = from.Max - from.Min;
    const float32 toSpan = to.Max - to.Min;
    if (!(fromSpan > 0.0f) || !(toSpan > 0.0f))
        return;
    const float32 scale = toSpan / fromSpan;
    condition.Min = to.Min + (condition.Min - from.Min) * scale;
    condition.Max = to.Min + (condition.Max - from.Min) * scale;
    condition.Feather *= scale;
    // Float error must not turn a whole-domain band into one that is a hair
    // short of it — that band is the no-op a fresh condition starts as.
    condition.Min = std::max(condition.Min, to.Min);
    condition.Max = std::min(condition.Max, to.Max);
}

// Every per-condition visual refresh in one rule, so a RULE-scoped control can
// reach them.
//
// The rule's Strength row is built before its conditions and lives in a
// different function, so it had no way to reach their captions — which is why
// the caption kept claiming "full weight" after Strength was dragged to 0.5.
// A shared_ptr, not a reference: these closures outlive the builder.
using ConditionRefreshers = std::shared_ptr<std::vector<std::function<void()>>>;

void RefreshAllConditions(const ConditionRefreshers& refreshers)
{
    if (!refreshers)
        return;
    for (const auto& refresh : *refreshers)
        if (refresh)
            refresh();
}

void AddConditionRows(const InspectorContext& ctx, UIElement* parent,
                      const TerrainSurfaceRule& rule, uint32 ruleIndex, uint32 conditionIndex,
                      Vocab::ConditionDomain heightRangeMeters, Components::TerrainDomain terrainDomain,
                      const ConditionRefreshers& refreshers)
{
    const RuleEditTarget target = MakeEditTarget(ctx);
    const TerrainRuleCondition& condition = rule.Conditions[conditionIndex];
    const Vocab::ConditionDomain domain =
        Vocab::ConditionAuthoringDomain(condition.Kind, heightRangeMeters);
    const float32 domainSpan = std::max(domain.Max - domain.Min, 1e-3f);

    const std::string idSuffix =
        " (rule " + std::to_string(ruleIndex + 1) + ", condition "
        + std::to_string(conditionIndex + 1) + ")";

    Editor::AddRefusedConditionNotice(parent, ruleIndex, conditionIndex, condition.RefusedKind);

    // ---- kind ----
    {
        // A refused row shows its refused kind until the user picks a real one; the entry edits nothing.
        static constexpr std::string_view kRefusedOptionValue = "refused";
        const bool refused = condition.RefusedKind != 0;
        std::vector<Dropdown::Option> options;
        if (refused)
            options.push_back({std::string(kRefusedOptionValue), Vocab::RefusedKindLabel(condition.RefusedKind)});
        int selectedIndex = 0;
        const std::span<const Kind> kinds = Vocab::ConditionKinds(terrainDomain);
        // A condition that holds a kind its terrain's list leaves out still shows that kind.
        const bool listed = std::find(kinds.begin(), kinds.end(), condition.Kind) != kinds.end();
        if (!listed && !refused)
            options.push_back({std::to_string(static_cast<uint32>(condition.Kind)),
                               std::string(Vocab::ConditionKindLabel(condition.Kind))});
        for (const Kind kind : kinds)
        {
            if (kind == condition.Kind && !refused)
                selectedIndex = static_cast<int>(options.size());
            options.push_back({std::to_string(static_cast<uint32>(kind)),
                               std::string(Vocab::ConditionKindLabel(kind))});
        }
        auto* dd = InspectorUI::AddDropdownRow(
            parent, "Measures", options, selectedIndex,
            "What this condition bands. Changing the unit re-maps the band to the same fraction "
            "of the new range - the two slope units are different measurements, not one "
            "rescaled, so check the band after switching.");
        dd->SetOnValueChanged([target, ruleIndex, conditionIndex, heightRangeMeters](
                                  const std::string& value) {
            if (value == kRefusedOptionValue)
                return;
            const Kind newKind = static_cast<Kind>(std::stoi(value));
            EditRules(target, "Condition Measures", [=](RulesEffect& u) {
                TerrainRuleCondition& c = u.Rules[ruleIndex].Conditions[conditionIndex];
                RemapBandToDomain(c, Vocab::ConditionAuthoringDomain(c.Kind, heightRangeMeters),
                                  Vocab::ConditionAuthoringDomain(newKind, heightRangeMeters));
                c.Kind = newKind;
                c.RefusedKind = 0;
            });
            RequestRebuild(target); // the unit, domain and help all change
        });
        // NO tooltip on the control. TooltipOverlay walks ancestors for the
        // text and anchors the bubble to the element that owns it — the
        // COLLAPSED dropdown — and the option list opens in exactly that space,
        // under a z-index the bubble outranks. Hovering an option therefore
        // covered the first rows of the list it was documenting, including the
        // selected one. The help reads better as a line that is simply always
        // there, under the row rather than over it.
        InspectorUI::AddInfoCard(parent, std::string(Vocab::ConditionKindHelp(condition.Kind, terrainDomain)));
    }

    // ---- the band: the slider, its weight strip, then one field for each edge ----
    // A field holds an exact edge, so two rules can share one (grass to 30, rock from 30). Each field has its own
    // row: two fields with their units and a usable slider do not fit in one field column.
    UIElement* bandRow = InspectorUI::AddRow(parent);
    InspectorUI::AddLabel(bandRow, "Band",
             "The range over which this condition gives full weight. Drag a handle, or type an exact edge "
             "in Low or High. The strip below plots the weight of each value of the measure, the feather "
             "included.");
    UIElement* bandField = InspectorUI::AddFieldContainer(bandRow);
    ApplySliderWithValueContainerStyle(bandField);

    Slider* band = AddInspectorSlider(bandField, condition.Max, domain.Min, domain.Max,
                                      /*step=*/0.0f, /*showValueBubble=*/true,
                                      kInspectorWideSliderMinWidthPx);
    band->SetRangeMode(true);
    // Slider enforces low <= high, so an INVERTED band (Min > Max — a legal
    // stored state, and the one that kills a row) draws here re-ordered rather
    // than as authored. The text is the authority and says so twice: the summary
    // below reads "Empty band", and the row's own notice names it with the fix.
    // Writing the re-ordered pair back to remove the mismatch would be the
    // widget quietly editing data the author never touched. The FIELDS show the
    // authored values, so the inversion stays visible as numbers.
    band->SetRangeValues(condition.Min, condition.Max);

    // The strip is a second view of the slider's axis, so its plot box is the slider's track box.
    // TerrainSurfaceRules.css places it under the track. TerrainRuleBandRowLayoutTests pins that.
    UIElement* profileRow = InspectorUI::AddRow(parent);
    // A refused band has no unit, so the row hides its weight preview. A kind pick rebuilds the row.
    if (condition.RefusedKind != 0)
        profileRow->Style().Set(Style::Display, DisplayMode::None);
    InspectorUI::AddLabel(profileRow, "");
    UIElement* profileField = InspectorUI::AddFieldContainer(profileRow);
    ApplySliderWithValueContainerStyle(profileField);
    // On the cell, because the strip takes no pointer events.
    profileField->SetTooltip("The weight that this condition gives to each value of the measure: full in the band, "
                             "and falling to nothing over the feather.");

    auto profile = std::make_unique<Editor::TerrainRuleWeightProfileStrip>();
    auto* profileRaw = profile.get();
    profileRaw->SetCondition(condition, domain);
    profileField->AddChild(std::move(profile));

    auto edges = std::make_shared<BandEdgeFields>();
    // Made before the Low and High rows so that the refresh can reach it, and placed under them.
    auto summary = std::make_unique<EditorUI::CollapsibleInfoCard>(
        std::string(Vocab::ConditionBandSummary(condition, rule)));
    auto* summaryRaw = summary.get();

    // Live redraw of the strip, the sentence, the two fields and the band
    // tooltip from the values being dragged.
    //
    // Reads the PRIMARY entity's condition rather than taking whatever copy an
    // apply lambda was handed: with several volumes co-selected the edit is
    // mirrored to each of them in turn, so refreshing from inside apply would
    // leave the strip showing whichever entity happened to be applied last.
    // The row is drawn for the primary, so the primary is what it must show.
    auto refreshVisuals = [profileRaw, summaryRaw, edges, band, domain, target,
                           ruleIndex, conditionIndex]() {
        if (!target.World || !target.World->IsValid(target.Entity))
            return;
        const auto* live = target.World->GetComponent<RulesEffect>(target.Entity);
        if (!live || ruleIndex >= live->RuleCount)
            return;
        const TerrainSurfaceRule& liveRule = live->Rules[ruleIndex];
        const TerrainRuleCondition& c = liveRule.Conditions[conditionIndex];
        profileRaw->SetCondition(c, domain);
        // Carries the LIVE rule: the plot is the condition's own weight (see the
        // vocabulary's decision note), so the sentence is the only place that can
        // stop claiming "full weight" when the row scales it or replaces outright.
        summaryRaw->SetText(Vocab::ConditionBandSummary(c, liveRule));
        // WithoutNotify: these are mirrors of the edit in flight, not new edits.
        edges->Low->SetValueWithoutNotify(c.Min);
        edges->High->SetValueWithoutNotify(c.Max);
        ShowConditionUnit(*edges->High, c.Kind, BandHighHasNoLimit(c.Kind, c.Max));
        // The tooltip used to repeat the row's own name over the strip it
        // covered. It carries the live band instead, and nothing else does.
        band->SetTooltip(Vocab::ConditionBandRangeText(c));
    };
    band->SetTooltip(Vocab::ConditionBandRangeText(condition));
    if (refreshers)
        refreshers->push_back(refreshVisuals);

    // The feather row's own widgets, written back by a refresh that OUTLIVES the
    // function building them. Declared before the row because the refresh is
    // shared with the band, and filled in once the row exists.
    //
    // Held by shared_ptr and captured BY VALUE, which is the whole point. The
    // obvious spelling — two local pointers captured by REFERENCE and assigned
    // after the row is built — compiles, reads correctly, and dangles the instant
    // this function returns: the closures are owned by the controls, which outlive
    // this frame by the life of the Inspector. It crashed on the first feather
    // label-scrub, dereferencing a dead stack slot whose contents had since been
    // overwritten with something non-null enough to pass the guard.
    struct FeatherMirrors
    {
        Slider* Track = nullptr;
        FloatField* Value = nullptr;
    };
    auto featherMirrors = std::make_shared<FeatherMirrors>();

    auto refreshFeather = [refreshVisuals, featherMirrors, target, ruleIndex, conditionIndex]() {
        refreshVisuals();
        if (!target.World || !target.World->IsValid(target.Entity))
            return;
        const auto* live = target.World->GetComponent<RulesEffect>(target.Entity);
        if (!live || ruleIndex >= live->RuleCount)
            return;
        const float32 feather = live->Rules[ruleIndex].Conditions[conditionIndex].Feather;
        if (featherMirrors->Track)
            featherMirrors->Track->SetValueWithoutNotify(feather);
        if (featherMirrors->Value)
            featherMirrors->Value->SetValueWithoutNotify(feather);
    };

    auto applyBand = [ruleIndex, conditionIndex](RulesEffect& u, RuleBand b) {
        TerrainRuleCondition& c = u.Rules[ruleIndex].Conditions[conditionIndex];
        c.Min = b.Low;
        c.Max = b.High;
    };

    auto bandHandlers =
        MakeRuleDragHandlers<RuleBand>(ctx, "Condition Band", applyBand, refreshVisuals);
    auto bandPreview = std::move(bandHandlers.first);
    auto bandCommit = std::move(bandHandlers.second);

    // BOTH handles route through this one callback, and its argument is always
    // the HIGH value (the low thumb notifies without changing Field's value), so
    // the pair is read off the slider rather than taken from the argument.
    band->SetOnValueChanging([band, edges, bandPreview, domain](const float&) {
        bandPreview(RuleBand{band->GetRangeStart(), KeepNoLimitAtTop(band->GetValue(), edges->High->GetValue(), domain.Max)});
    });
    band->SetOnValueChanged([band, edges, bandCommit, domain](const float&) {
        bandCommit(RuleBand{band->GetRangeStart(), KeepNoLimitAtTop(band->GetValue(), edges->High->GetValue(), domain.Max)});
    });

    // A typed edge commits directly, and a Low above the High is stored as typed: the band is empty,
    // and the row notice names that state and its fix. A drag on the Low or High label scrubs that
    // edge within the domain, as the Feather label scrubs the Feather.
    const std::string lowTooltip = WithConditionUnit("The low edge of the band", condition.Kind);
    edges->Low = AddFloatRowWithDrag(parent, "Low", condition.Min, LowEdgeEdit(band, edges, bandPreview),
                                     LowEdgeEdit(band, edges, bandCommit), condition.Min,
                                     lowTooltip.c_str(), domain.Min, domain.Max);
    edges->Low->SetFixedDecimalPlaces(BandFieldDecimals(condition.Kind));
    ShowConditionUnit(*edges->Low, condition.Kind, /*noLimit=*/false);

    std::string highTooltip = WithConditionUnit("The high edge of the band", condition.Kind);
    if (condition.Kind == Kind::HeightMeters)
        highTooltip += " No limit: the band reaches every height above its low edge. To set No limit again, "
                       "clear the field or type \"No limit\".";
    edges->High = AddFloatRowWithDrag(
        parent, "High", condition.Max,
        HighEdgeEdit(band, edges, target, ruleIndex, conditionIndex, domain.Max, bandPreview),
        HighEdgeEdit(band, edges, target, ruleIndex, conditionIndex, domain.Max, bandCommit), condition.Max,
        highTooltip.c_str(), domain.Min, domain.Max);
    edges->High->SetFixedDecimalPlaces(BandFieldDecimals(condition.Kind));
    if (condition.Kind == Kind::HeightMeters)
        edges->High->SetNoneValue(TerrainECS::kDefaultHeightDomainMaxMeters, std::string(Vocab::kNoUpperLimitText));
    ShowConditionUnit(*edges->High, condition.Kind, BandHighHasNoLimit(condition.Kind, condition.Max));

    parent->AddChild(std::move(summary));

    // ---- feather + curve ----
    {
        auto handlers = MakeRuleDragHandlers<float>(
            ctx, "Condition Feather",
            [ruleIndex, conditionIndex](RulesEffect& u, float v) {
                u.Rules[ruleIndex].Conditions[conditionIndex].Feather = std::max(0.0f, v);
            },
            refreshFeather);
        // Field AND slider, like the band and Strength. Feather was the one
        // field-only control in the row, so the three quantities an author
        // tunes together each took a different gesture.
        const std::string featherTooltip =
            WithConditionUnit("The distance past each edge of the band over which the rule fades to nothing",
                              condition.Kind) +
            " A larger value gives a wider border. At 0, a border between materials is still about 2 meters "
            "wide on the ground. That 2 meters is fixed. To make a feature narrower than that, paint it with a "
            "paint layer. Type a value to exceed the slider's range.";
        auto row = AddSliderWithFloatValueRow(
            parent, "Feather", condition.Feather, 0.0f, kFeatherSliderMaxFraction * domainSpan,
            featherTooltip.c_str());
        auto preview = std::move(handlers.first);
        auto commit = std::move(handlers.second);
        row.Slider->SetOnValueChanging([preview](const float& v) { preview(v); });
        row.Slider->SetOnValueChanged([commit](const float& v) { commit(v); });
        row.ValueField->SetOnValueChanged([commit](const float& v) { commit(v); });
        row.ValueField->SetFixedDecimalPlaces(BandFieldDecimals(condition.Kind));
        ShowConditionUnit(*row.ValueField, condition.Kind, /*noLimit=*/false);
        // The percent rows' width holds a value and its unit.
        ApplySliderFloatValueFieldStyle(row.ValueField, kInspectorPercentValueFieldWidthPx);
        featherMirrors->Track = row.Slider;
        featherMirrors->Value = row.ValueField;
    }

    {
        static const std::vector<Dropdown::Option> kCurveOptions = {
            {"0", "Linear"},
            {"1", "Smoothstep"},
        };
        auto* dd = InspectorUI::AddDropdownRow(
            parent, "Feather Shape", kCurveOptions, static_cast<int>(condition.FalloffCurve),
            "The ramp's shape across the feather. Linear is the default and the only shape that "
            "keeps the edge exactly as soft as the Feather; Smoothstep rounds the corners.");
        dd->SetOnValueChanged([target, ruleIndex, conditionIndex, refreshVisuals](
                                  const std::string& value) {
            const Curve curve = static_cast<Curve>(std::stoi(value));
            EditRules(target, "Feather Shape", [=](RulesEffect& u) {
                u.Rules[ruleIndex].Conditions[conditionIndex].FalloffCurve = curve;
            });
            refreshVisuals();
        });
    }

    // ---- noise field, only where it is read ----
    if (condition.Kind == Kind::Noise)
    {
        auto frequencyHandlers = MakeRuleDragHandlers<float>(
            ctx, "Noise Frequency",
            [ruleIndex, conditionIndex](RulesEffect& u, float v) {
                u.Rules[ruleIndex].Conditions[conditionIndex].NoiseFrequency =
                    std::max(0.0001f, v);
            });
        AddFloatRowWithDrag(
            parent, "Noise Frequency", condition.NoiseFrequency,
            std::move(frequencyHandlers.first), std::move(frequencyHandlers.second),
            /*defaultValue=*/0.02f,
            "Higher is finer: low values give broad blotches, high values a fine speckle. "
            "Per condition, so a coarse rule and a fine one can sit in the same rule set.");

        auto seedHandlers = MakeRuleDragHandlers<int>(
            ctx, "Noise Seed",
            [ruleIndex, conditionIndex](RulesEffect& u, int v) {
                u.Rules[ruleIndex].Conditions[conditionIndex].NoiseSeed =
                    static_cast<uint32>(std::max(0, v));
            });
        AddIntRowWithDrag(
            parent, "Noise Seed", static_cast<int>(condition.NoiseSeed),
            std::move(seedHandlers.first), std::move(seedHandlers.second),
            /*defaultValue=*/0,
            "Change to get a different pattern at the same frequency.");
    }

}

// ---- the actions a rule and a condition offer -------------------------------
//
// Each is the whole edit, so the header menu is the only place it is spelled out. They live here
// rather than inside the menu construction because a menu entry is a label and an icon over one
// of these — the edit is not a property of how it is presented.

void RemoveCondition(const RuleEditTarget& target, uint32 ruleIndex, uint32 conditionIndex)
{
    EditRules(target, "Remove Rule Condition", [=](RulesEffect& u) {
        TerrainSurfaceRule& r = u.Rules[ruleIndex];
        for (uint32 i = conditionIndex; i + 1 < r.ConditionCount; ++i)
            r.Conditions[i] = r.Conditions[i + 1];
        if (r.ConditionCount > 0)
        {
            r.Conditions[r.ConditionCount - 1] = TerrainRuleCondition{};
            --r.ConditionCount;
        }
    });
    RequestRebuild(target);
}

void AddCondition(const RuleEditTarget& target, uint32 ruleIndex, Vocab::ConditionDomain heightRangeMeters)
{
    EditRules(target, "Add Rule Condition", [=](RulesEffect& u) {
        TerrainSurfaceRule& r = u.Rules[ruleIndex];
        if (r.ConditionCount >= kMaxTerrainRuleConditions)
            return;
        r.Conditions[r.ConditionCount] =
            Vocab::MakeDefaultCondition(Kind::SlopeDegrees, heightRangeMeters);
        ++r.ConditionCount;
    });
    RequestRebuild(target);
}

void RemoveRule(const RuleEditTarget& target, uint32 ruleIndex)
{
    EditRules(target, "Remove Surface Rule", [=](RulesEffect& u) {
        for (uint32 i = ruleIndex; i + 1 < u.RuleCount; ++i)
            u.Rules[i] = u.Rules[i + 1];
        if (u.RuleCount > 0)
        {
            u.Rules[u.RuleCount - 1] = TerrainSurfaceRule{};
            --u.RuleCount;
        }
    });
    RequestRebuild(target);
}

// ---- one rule row ----------------------------------------------------------

// The name the rows give material slot `slot`: the terrain's label for it, else the slot number.
std::string MaterialName(uint32 slot, const Components::Terrain* terrain, TerrainMaterialLibraryAsset* library)
{
    return terrain ? Editor::TerrainRoleMaterials::RoleLabel(*terrain, library, slot) : std::to_string(slot);
}

// A rule's name: its material, with "Polar " before it for a polar band ("Polar Snow").
std::string RuleName(const TerrainSurfaceRule& rule, const Components::Terrain* terrain,
                     TerrainMaterialLibraryAsset* library)
{
    return std::string(Vocab::RuleHeadingQualifier(rule)) + MaterialName(rule.MaterialSlot, terrain, library);
}

// The rule's row heading: its place, its name and where it applies, so the closed list reads
// without opening a rule: "3. Polar Snow · latitude 70° to 90°".
std::string RuleRowTitle(const TerrainSurfaceRule& rule, uint32 ruleIndex, const Components::Terrain* terrain,
                         TerrainMaterialLibraryAsset* library)
{
    return std::to_string(ruleIndex + 1) + ". " + RuleName(rule, terrain, library) + " \xC2\xB7 "
         + Vocab::RuleBandWords(rule); // U+00B7 MIDDLE DOT
}

void AddRuleRow(const InspectorContext& ctx, EditorUI::ReorderableSectionList& list, const RulesEffect& effect,
                uint32 ruleIndex, uint32 ruleCount, const Components::Terrain* terrain,
                TerrainMaterialLibraryAsset* library, Vocab::ConditionDomain heightRangeMeters)
{
    const RuleEditTarget target = MakeEditTarget(ctx);
    const TerrainSurfaceRule& rule = effect.Rules[ruleIndex];
    auto conditionRefreshers = std::make_shared<std::vector<std::function<void()>>>();

    // One closed row per rule: a click on the heading opens the rule, a drag on it moves the rule.
    // Keyed by the block and the rule's place. A move carries the state with the rule; Remove Rule
    // and Undo do not, so after them the state stays with the place.
    const std::string sectionKey = RuleSectionKey(ctx.Entity, ruleIndex);
    Foldout* section = InspectorUI::AddComponentSection(
        &list, sectionKey, RuleRowTitle(rule, ruleIndex, terrain, library), /*expandedByDefault=*/false);
    if (!section)
        return;
    list.AddEntry(ruleIndex, section, "Drag to move this rule. Rules apply top to bottom.");

    UIElement* body = section->GetContentContainer();
    if (!body)
        return;

    // The rule's own actions, on its header. Move Up and Move Down move the rule as a drag does.
    const uint32 conditionCount =
        std::min<uint32>(rule.ConditionCount, kMaxTerrainRuleConditions);
    const bool conditionsFull = conditionCount >= kMaxTerrainRuleConditions;
    const bool first = ruleIndex == 0;
    const bool last = ruleIndex + 1 >= ruleCount;
    InspectorUI::AddSectionHeaderMenu(
        section, ctx.Window,
        {{"Move Up", EditorIcons::kArrowUp, !first, "first rule",
          [target, ruleIndex] { MoveRule(target, ruleIndex, ruleIndex - 1, false); }},
         {"Move Down", EditorIcons::kArrowDown, !last, "last rule",
          [target, ruleIndex] { MoveRule(target, ruleIndex, ruleIndex + 1, true); }},
         {"Add Condition", EditorIcons::kPlus, !conditionsFull,
          conditionsFull ? "limit reached" : "",
          [target, ruleIndex, heightRangeMeters] {
              AddCondition(target, ruleIndex, heightRangeMeters);
          }},
         {"Remove Rule", EditorIcons::kTrash, true, "",
          [target, ruleIndex] { RemoveRule(target, ruleIndex); }}});

    // The row's own state, at the row. A summary elsewhere is not a substitute:
    // at a real Inspector width the author dragging rule 6's band cannot see the
    // top of the effect.
    Editor::AddRuleRowStateNotice(body, rule, ruleIndex);

    // ---- result material ----
    //
    // The picker, and the material's albedo image beside it when one resolves.
    // The image answers "which material" faster than a name does once a library
    // holds eight of them, and it is the half a name cannot carry — two rows
    // reading "Rock 02" and "Rock 03" look identical until the ground does.
    //
    // The field container is set to a ROW explicitly: .inspector-field declares no
    // flex-direction, so it lays out as a COLUMN, which is what stacked the tint
    // swatch this replaces above its own dropdown. The picker's CSS width is 100%,
    // so it also needs a flex basis of 0 to share the row rather than claim it.
    {
        const std::vector<Dropdown::Option> options =
            terrain ? Editor::TerrainRoleMaterials::BuildRoleOptions(*terrain, library)
                    : ChannelIndexOptions();
        const int selected = std::clamp(static_cast<int>(rule.MaterialSlot), 0,
                                        static_cast<int>(options.size()) - 1);

        UIElement* row = InspectorUI::AddRow(body);
        InspectorUI::AddLabel(row, "Material",
                 "The material this rule writes where its conditions are met.");
        UIElement* field = InspectorUI::AddFieldContainer(row);
        field->Style()
            .Set(Style::FlexDir, FlexDirection::Row)
            .Set(Style::AlignItems, AlignItems::Center)
            .Set(Style::Gap, StyleLength::Px(kMaterialThumbnailGapPx));

        if (terrain)
        {
            AddMaterialThumbnail(field, ctx.Thumbnails,
                                 Editor::TerrainRoleMaterials::RoleAlbedoTexture(
                                     *terrain, library, rule.MaterialSlot),
                                 Editor::TerrainRoleMaterials::RoleLabel(*terrain, library,
                                                                        rule.MaterialSlot));
        }

        auto dropdown = std::make_unique<Dropdown>();
        Dropdown* dd = dropdown.get();
        dd->SetOptions(options, selected);
        dd->AddClass("inspector-dropdown");
        dd->Style()
            .Set(Style::FlexGrow, 1.0f)
            .Set(Style::FlexShrink, 1.0f)
            .Set(Style::FlexBasis, StyleLength::Px(0.0f))
            .Set(Style::MinWidth, StyleLength::Px(0.0f));
        field->AddChild(std::move(dropdown));

        dd->SetOnValueChanged([target, ruleIndex](const std::string& value) {
            EditRules(target, "Rule Material", [=](RulesEffect& u) {
                u.Rules[ruleIndex].MaterialSlot = static_cast<uint32>(std::stoi(value));
            });
            RequestRebuild(target); // the foldout title and the thumbnail both change
        });
    }

    // ---- blend / replace ----
    {
        static const std::vector<Dropdown::Option> kModeOptions = {
            {"0", "Blend"},
            {"1", "Replace"},
        };
        auto* dd = InspectorUI::AddDropdownRow(
            body, "Mode", kModeOptions, rule.Replace ? 1 : 0,
            "Blend adds this rule's weight to what earlier rules and paint left. Where the weights "
            "add up to more than 1, they are scaled back to 1; where less, the first material fills "
            "the rest. Replace moves every material toward this material, so at full weight the "
            "ground is this material alone.");
        dd->SetOnValueChanged([target, ruleIndex, conditionRefreshers](const std::string& value) {
            EditRules(target, "Rule Mode", [=](RulesEffect& u) {
                u.Rules[ruleIndex].Replace = value == "1";
            });
            // The captions say what the rule does with each condition's weight,
            // and the two modes do different things with it. Same channel the
            // Strength row needs, and for the same reason: Mode is built in the
            // rule's scope and the captions in each condition's.
            RefreshAllConditions(conditionRefreshers);
        });
    }

    {
        auto row = AddSliderWithFloatValueRow(
            body, "Strength", rule.Strength, 0.0f, 1.0f,
            "Master weight for the row, multiplied into its conditions' product.");
        row.ValueField->SetFixedDecimalPlaces(kUnitFieldDecimals);
        auto handlers = MakeRuleDragHandlers<float>(
            ctx, "Rule Strength",
            [ruleIndex](RulesEffect& u, float v) {
                u.Rules[ruleIndex].Strength = Math::Clamp01(v);
            },
            [slider = row.Slider, field = row.ValueField, target, ruleIndex,
             conditionRefreshers]() {
                if (!target.World || !target.World->IsValid(target.Entity))
                    return;
                const auto* live = target.World->GetComponent<RulesEffect>(target.Entity);
                if (!live || ruleIndex >= live->RuleCount)
                    return;
                const float32 strength = live->Rules[ruleIndex].Strength;
                slider->SetValueWithoutNotify(strength);
                field->SetValueWithoutNotify(strength);
                // The captions state what the rule does with this condition's
                // weight, so they are part of Strength's output, not a
                // neighbouring row that happens to mention it.
                RefreshAllConditions(conditionRefreshers);
            });
        auto preview = std::move(handlers.first);
        auto commit = std::move(handlers.second);
        row.Slider->SetOnValueChanging([preview](const float& v) { preview(v); });
        row.Slider->SetOnValueChanged([commit](const float& v) { commit(v); });
        row.ValueField->SetOnValueChanged([commit](const float& v) { commit(v); });
    }

    // ---- conditions ----
    for (uint32 c = 0; c < conditionCount; ++c)
    {
        // Nested inside the rule's section, so the stylesheet indents its bar under the rule's
        // title rather than pulling it back out to the panel edges.
        Foldout* conditionSection = InspectorUI::AddComponentSection(
            body, sectionKey + "/Condition" + std::to_string(c),
            "Condition " + std::to_string(c + 1) + " - "
                + std::string(Vocab::ConditionKindLabel(rule.Conditions[c].Kind)));
        if (conditionSection)
            conditionSection->GetHeader()->AddClass("terrain-rule-condition-header");

        InspectorUI::AddSectionHeaderMenu(
            conditionSection, ctx.Window,
            {{"Remove Condition", EditorIcons::kTrash, true, "",
              [target, ruleIndex, c] { RemoveCondition(target, ruleIndex, c); }}});

        if (UIElement* conditionBody =
                conditionSection ? conditionSection->GetContentContainer() : nullptr)
            AddConditionRows(ctx, conditionBody, rule, ruleIndex, c, heightRangeMeters,
                             terrain ? terrain->Domain : Components::TerrainDomain::Planar,
                             conditionRefreshers);
    }

    // The cap stays a NOTICE in the body even though the action moved to the header: a greyed
    // menu row only says so once the menu is open, and the reason a rule stopped accepting
    // conditions has to be readable without going looking for it.
    if (conditionsFull)
        Editor::AddConditionCapNotice(body, ruleIndex, conditionCount);
}

// The meters domain: a flat terrain's own height range, so a meters heightmap at Height Scale 1
// authors its real relief; a planet's relief range about its radius. Empty with no terrain.
Vocab::ConditionDomain TerrainHeightRangeMeters(ECS::World* world, ECS::EntityHandle terrainEntity,
                                                const Components::Terrain* terrain)
{
    TerrainECS::TerrainService* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrain || !terrainService)
        return {0.0f, 0.0f};
    if (terrain->Domain != Components::TerrainDomain::Spherical)
    {
        const TerrainECS::TerrainHeightRangeMeters range = terrainService->GetHeightRangeMeters(
            *terrain, world ? TerrainECS::ResolveGeneratedNoiseRelief(*world) : std::nullopt);
        return {range.Min, range.Max};
    }
    const Components::TerrainPlanetRelief* relief =
        world ? world->GetComponent<Components::TerrainPlanetRelief>(terrainEntity) : nullptr;
    if (!relief)
        return {0.0f, 0.0f};
    const TerrainECS::TerrainHeightRangeMeters range = TerrainECS::PlanetHeightRangeMeters(*relief);
    return {range.Min, range.Max};
}

} // namespace

void AddTerrainSurfaceRuleRows(const InspectorContext& ctx, const RulesEffect& effect,
                               ECS::EntityHandle terrainEntity,
                               TerrainMaterialLibraryAsset* library)
{
    if (!ctx.Parent)
        return;

    const Components::Terrain* terrain =
        ctx.World && terrainEntity.IsValid() ? ctx.World->GetComponent<Components::Terrain>(terrainEntity) : nullptr;
    const Components::TerrainDomain terrainDomain = terrain ? terrain->Domain : Components::TerrainDomain::Planar;
    const Vocab::ConditionDomain heightRangeMeters = TerrainHeightRangeMeters(ctx.World, terrainEntity, terrain);
    const uint32 ruleCount = std::min<uint32>(effect.RuleCount, kMaxTerrainSurfaceRules);

    Editor::AddSurfaceRulesPlanetNotice(ctx.Parent, terrainDomain);
    Editor::AddSurfaceRulesEmptyNotice(ctx.Parent, ruleCount);

    InspectorUI::AddInfoCard(ctx.Parent, std::string(Vocab::SurfaceRulesSectionHelp()));
    if (const std::string rangeNote = Vocab::HeightRangeNote(heightRangeMeters, terrainDomain); !rangeNote.empty())
        InspectorUI::AddInfoCard(ctx.Parent, rangeNote);

    // Add Rule sits above the list, so it stays in view however many rules are open below it.
    TerrainRuleAddBlock addBlock;
    addBlock.Domain = terrainDomain;
    addBlock.HeightRangeMeters = {heightRangeMeters.Min, heightRangeMeters.Max};
    addBlock.RuleCount = ruleCount;
    addBlock.EmptyRuleMaterial = MaterialName(TerrainSurfaceRule{}.MaterialSlot, terrain, library);
    if (ruleCount == 1)
        addBlock.OnlyRuleName = RuleName(effect.Rules[0], terrain, library);
    AddTerrainRuleAddButton(ctx, addBlock);
    if (ruleCount >= kMaxTerrainSurfaceRules)
        Editor::AddRuleCapNotice(ctx.Parent, ruleCount);

    // Drags land only in the list they start in, so the owner names this entity's block.
    auto list = std::make_unique<EditorUI::ReorderableSectionList>(
        "TerrainSurfaceRules/" + ctx.Entity.ToString(),
        [target = MakeEditTarget(ctx)](uint64_t source, uint64_t destination, bool after) {
            MoveRule(target, static_cast<uint32>(source), static_cast<uint32>(destination), after);
        });
    list->RequestSubtreeStyleAssetPath(kRulesStyleAssetPath, "editor");
    EditorUI::ReorderableSectionList& rules = *list;
    ctx.Parent->AddChild(std::move(list));
    for (uint32 r = 0; r < ruleCount; ++r)
        AddRuleRow(ctx, rules, effect, r, ruleCount, terrain, library, heightRangeMeters);
}

} // namespace GameEngine
