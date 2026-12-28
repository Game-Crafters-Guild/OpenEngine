#include "Terrain/TerrainInspector.h"

#include "InspectorRegistry.h"

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/TerrainMaterialLibraryAsset.h"
#include "Components/TemplateGroundPlaceholder.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Core/Engine.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Interpolation.h"
#include "PageStreaming/PageStore/PageStoreFormat.h" // kPageStoreMaxSamplesPerAxis
#include "Terrain/TerrainBaseSourceSection.h"
#include "Terrain/Planet/PlanetEditsNotice.h"
#include "Terrain/TerrainDrawnNotice.h"
#include "Terrain/TerrainGrass/TerrainGrassPresetRow.h"
#include "Terrain/TerrainGrass/TerrainGrassVocabulary.h"
#include "Terrain/TerrainInteractiveModifierEdit.h"
#include "Terrain/TerrainLayers.h"
#include "Terrain/TerrainMaterialLibraryMint.h"
#include "Terrain/TerrainMaterialRecord.h" // kMaxTerrainMaterials — the slot ID domain
#include "Terrain/TerrainRoleMaterials.h"
#include "Terrain/TerrainRule/TerrainRuleConditionVocabulary.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainECS/Systems/TerrainExtractionSystem.h"
#include "TerrainECS/TerrainGrass/TerrainGrassAlpha.h"
#include "TerrainGrass/GrassPlacementModel.h"      // the fit the Range row reports
#include "TerrainGrass/TerrainGrassRenderFeature.h" // kMaxInstancesPerView
#include "TerrainGrass/TerrainGrassClamps.h"
#include "TerrainGrass/TerrainGrassPresets.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSizingPlan.h"
#include "Types/ColorUtils.h"
#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "UndoRedo/UndoRedoService.h"

#include "Inspectors/InspectorColorSwatchRow.h"
#include "Inspectors/InspectorComponent/InspectorColorPickerEdit.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/RenderLayers/RenderLayersRow.h"
#include "Terrain/TerrainSizingNotice.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "Inspectors/InspectorTextureSlotPreview.h"
#include "UI/StyleProperties.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{

constexpr EnumEntry<Components::TerrainBehindCameraDetail> kBehindCameraDetails[] = {
    {Components::TerrainBehindCameraDetail::AlwaysKeep, "Always Keep"},
    {Components::TerrainBehindCameraDetail::ReleaseWhenNeeded, "Release When Needed"},
    {Components::TerrainBehindCameraDetail::AlwaysRelease, "Always Release"},
};

// The row shows only where the setting acts (TerrainECS::BehindCameraDetailApplies); on a smaller plane the
// ground behind the camera already goes coarse when the pool fills, and a planet keeps none.
void AddBehindCameraDetailRow(UIElement* parent, const InspectorContext& ctx, const Components::Terrain& terrain)
{
    const auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService || !TerrainECS::BehindCameraDetailApplies(terrain, *terrainService))
        return;
    EnumField<Components::TerrainBehindCameraDetail>* field = InspectorUI::AddEnumRow(parent, "Detail Behind Camera",
        kBehindCameraDetails, terrain.BehindCameraDetail,
        "Always Keep: a turn shows no change, but after a camera cut the new view refines slowest.\n"
        "Release When Needed: after a fast turn, the far skyline can change for a few frames.\n"
        "Always Release: after a fast turn, the near and the far ground are coarser for the first frames.");
    field->SetOnValueChanged([ctx](Components::TerrainBehindCameraDetail chosen) {
        InspectorDrag::CommitComponentWithUndo<Components::Terrain>(ctx.World, ctx.Entity, ctx.ChangeNotifications,
            ctx.Undo, "Change Terrain Detail Behind Camera",
            [chosen](Components::Terrain& t) { t.BehindCameraDetail = chosen; });
    });
}

constexpr float kColorSwatchSize = 20.0f;
constexpr uint32_t kColorSwatchBorder = 0xFF555555u;

// A planar terrain's side, in metres: at least 1, and at most the extent at its sample density
// (TerrainECS::MaxTerrainExtentMetres), past which the CBT cannot resolve one sample.
float ClampTerrainSide(float metres, float samplesPerMeter)
{
    return std::clamp(metres, 1.0f, TerrainECS::MaxTerrainExtentMetres(samplesPerMeter));
}

// A planar terrain's density, in samples per meter: at least Terrain::kMinSamplesPerMeter, and at
// most what its longer side allows (TerrainECS::MaxTerrainSamplesPerMeter).
float ClampTerrainDensity(float samplesPerMeter, const Components::Terrain& terrain)
{
    const float densest = TerrainECS::MaxTerrainSamplesPerMeter(terrain.SizeX, terrain.SizeZ);
    return std::min(Terrain::ClampSamplesPerMeter(samplesPerMeter),
                    std::max(Terrain::kMinSamplesPerMeter, densest));
}

// A scene file can hold a planar size the rows below never set. The notice says that the terrain
// is not created and gives the limit and the fix.
void AddPlanarSizeRefusalNotice(UIElement* parent, const std::string& sizeError)
{
    if (!sizeError.empty())
        InspectorUI::AddNotice(parent, "This terrain is not created. " + sizeError, EditorUI::InspectorNotice::Kind::Error);
}

// One of this component's sections. Titles repeat across the two terrain inspectors and across
// nesting levels — "Grass" is both a TerrainGrass section and a material layer — so the key that
// remembers whether a section is open is the panel plus the title, not the title alone.
static UIElement* AddSection(UIElement* parent, std::string_view keyScope, std::string_view title,
                             bool expandedByDefault = true)
{
    Foldout* section = InspectorUI::AddComponentSection(
        parent, std::string(keyScope) + "/" + std::string(title), title, expandedByDefault);
    return section ? section->GetContentContainer() : nullptr;
}

static uint32_t OpaqueArgb(uint32_t argb)
{
    return 0xFF000000u | (argb & 0x00FFFFFFu);
}

// A preview can pass through zero as the user types a decimal. Only the commit can change the preset.
void AddGrassHeightRow(UIElement* parent, const InspectorContext& ctx, const Components::TerrainGrass& grass,
                       const char* label, const char* property, float Components::TerrainGrass::*member, float minimum)
{
    using namespace InspectorDrag;
    auto handlers = MakeComponentInteractiveHandlers<Components::TerrainGrass, float>(
        ctx.World, ctx.Entity, ctx.ChangeNotifications, ctx.Undo, std::string("Change Grass ") + label,
        [member](Components::TerrainGrass& updated, float value) { updated.*member = value; },
        [member](Components::TerrainGrass& updated, float value) {
            updated.*member = value;
            TerrainGrass::ReconcileTerrainGrassPreset(updated);
        }, {});
    FloatField* field = AddFloatRowWithDrag(parent, label, grass.*member,
        std::move(handlers.Preview), std::move(handlers.Commit), grass.*member,
        ReflectedTooltip(ECS::GetComponentTypeId<Components::TerrainGrass>(), property), minimum, 1.0f);
    field->SetOnCancel(std::move(handlers.Cancel));
}

// The Root Fade ends that the two-thumb slider `fade` asks for, kept the least span apart.
void ApplyRootFade(Components::TerrainGrass& updated, const Slider& fade)
{
    updated.RootFadeStart = std::clamp(fade.GetRangeStart(), Components::kMinTerrainGrassRootFadeStart,
                                       1.0f - Components::kMinTerrainGrassRootFadeSpan);
    updated.RootFadeEnd =
        std::clamp(fade.GetValue(), updated.RootFadeStart + Components::kMinTerrainGrassRootFadeSpan, 1.0f);
}

// Each end's value on its side of the track.
void ShowRootFade(Label& startLabel, Label& endLabel, const Slider& fade)
{
    Components::TerrainGrass shown{};
    ApplyRootFade(shown, fade);
    startLabel.SetText(FormatFixed(shown.RootFadeStart, 2));
    endLabel.SetText(FormatFixed(shown.RootFadeEnd, 2));
}

// One two-thumb slider for the fade: the low thumb is Root Fade Start, the high thumb is Root Fade End. Both thumbs
// report through the same value callbacks, so the edit reads both ends off the slider. A drag is one undo step from
// the press to the release, and Escape puts both ends back. Only the commit can change the preset.
void AddGrassRootFadeRow(UIElement* parent, const InspectorContext& ctx, const Components::TerrainGrass& grass)
{
    using namespace InspectorDrag;
    UIElement* row = InspectorUI::AddRow(parent);
    InspectorUI::AddLabel(row, "Root Fade",
             "Material look, not lighting: where the base of a blade changes from the color "
             "of its ground to the blade's own color. The ground color is one color per "
             "blade, the ground's average around its root. Below the low thumb the blade "
             "has the ground color; above the high thumb it has its own Root Color to Tip "
             "Color gradient, which always runs the full blade. A low thumb below 0 starts "
             "the change under the root. Light Blend Height controls lighting separately");
    // The low value, then a slider row of the slider and the high value: the slider leaves the row when its two
    // thumbs do not fit apart on its track (inspector.css, .inspector-slider-row-range).
    UIElement* fieldContainer = InspectorUI::AddFieldContainer(row);
    fieldContainer->AddClass("inspector-slider-with-value");
    fieldContainer->AddClass("inspector-range-slider-field");

    Label* startLabel = InspectorUI::AddTextBlock(fieldContainer, "", "inspector-range-value");
    UIElement* sliderRow = InspectorDrag::AddNestedSliderRow(fieldContainer);
    auto sliderOwned = std::make_unique<Slider>();
    Slider* fade = sliderOwned.get();
    fade->AddClass("property-slider");
    fade->AddClass("inspector-slider-row-range");
    fade->SetMin(Components::kMinTerrainGrassRootFadeStart);
    fade->SetMax(1.0f);
    fade->SetShowValueBubble(false);
    sliderRow->AddChild(std::move(sliderOwned));
    Label* endLabel = InspectorUI::AddTextBlock(sliderRow, "", "inspector-range-value");
    endLabel->AddClass("inspector-slider-row-trailing");

    fade->SetRangeMode(true);
    fade->SetRangeValues(grass.RootFadeStart, grass.RootFadeEnd);
    startLabel->SetText(FormatFixed(grass.RootFadeStart, 2));
    endLabel->SetText(FormatFixed(grass.RootFadeEnd, 2));
    auto handlers = MakeComponentInteractiveHandlers<Components::TerrainGrass, float>(
        ctx.World, ctx.Entity, ctx.ChangeNotifications, ctx.Undo, "Change Grass Root Fade",
        [fade](Components::TerrainGrass& updated, float) { ApplyRootFade(updated, *fade); },
        [fade](Components::TerrainGrass& updated, float) {
            ApplyRootFade(updated, *fade);
            TerrainGrass::ReconcileTerrainGrassPreset(updated);
        }, {});
    // The callbacks come after the range is seeded, so the seeding notification records no undo step. The labels
    // change before the edit, which can rebuild the inspector.
    fade->SetOnValueChanging([fade, startLabel, endLabel, preview = std::move(handlers.Preview)](const float& value) {
        ShowRootFade(*startLabel, *endLabel, *fade);
        preview(value);
    });
    fade->SetOnValueChanged([fade, startLabel, endLabel, commit = std::move(handlers.Commit)](const float& value) {
        ShowRootFade(*startLabel, *endLabel, *fade);
        commit(value);
    });
    SetCancelAfterResync(fade, std::move(handlers.Cancel),
                         [fade, startLabel, endLabel]() { ShowRootFade(*startLabel, *endLabel, *fade); });
}

template <typename Setter>
static void AddGrassTextureField(UIElement* parent,
                                 const char* label,
                                 const Components::TerrainGrass* grass,
                                 ECS::World* w,
                                 ECS::EntityHandle e,
                                 Editor::EditorChangeNotifications* n,
                                 IThumbnailProvider* thumbnails,
                                 const GUID& guid,
                                 Setter setter,
                                 const char* tooltip,
                                 // Invoked after a change that can alter which rows BELONG in the
                                 // section — binding an albedo or alpha map decides whether the
                                 // alpha controls are live. Empty for slots that gate nothing.
                                 std::function<void()> requestRefresh)
{
    if (!parent || !grass)
        return;

    const auto commit = [w, e, n, setter, requestRefresh](const GUID& picked)
    {
        auto* comp = w ? w->GetComponent<Components::TerrainGrass>(e) : nullptr;
        if (!comp)
            return;
        Components::TerrainGrass updated = *comp;
        setter(updated, picked);
        Editor::CommitComponentUpdate(w, e, n, updated);
        if (requestRefresh)
            requestRefresh();
    };

    InspectorUI::AddAssetFieldRow(parent, label, guid,
        {AssetType::Texture},
        &EngineCore::GetInstance().GetAssetManager().GetRegistry(),
        commit,
        thumbnails,
        tooltip);

    InspectorUI::AddTextureSlotPreview(parent, guid, commit);
}

// Colour chip. The cursor is left to the caller: a swatch that opens a picker sets Pointer,
// a read-only one (the layer fallback tint) keeps the default arrow.
static void StyleColorSwatch(UIElement* swatch, uint32_t argb)
{
    if (!swatch)
        return;
    swatch->Style()
        .Set(Style::Width, StyleLength::Px(kColorSwatchSize))
        .Set(Style::Height, StyleLength::Px(kColorSwatchSize))
        .Set(Style::MinWidth, StyleLength::Px(kColorSwatchSize))
        .Set(Style::MinHeight, StyleLength::Px(kColorSwatchSize))
        .Set(Style::BorderRadius, CornerRadiiTLTRBRBL{3.0f, 3.0f, 3.0f, 3.0f})
        .Set(Style::BorderWidth, Box4{1.0f, 1.0f, 1.0f, 1.0f})
        .Set(Style::BorderColor, BorderColorsTRBL{kColorSwatchBorder, kColorSwatchBorder, kColorSwatchBorder, kColorSwatchBorder})
        .Set(Style::BackgroundColor, OpaqueArgb(argb));
}

static uint32_t GetGrassColor(const Components::TerrainGrass& grass, int slot)
{
    switch (slot)
    {
    case 0: return Components::TerrainGrassResolvedRootColor(grass);
    case 1: return grass.TipColor;
    case 2: return grass.BacklightColor;
    case 3: return grass.SoilColor;
    default: return 0xFF000000u;
    }
}

static void SetGrassColor(Components::TerrainGrass& grass, int slot, uint32_t argb)
{
    const uint32_t color = OpaqueArgb(argb);
    switch (slot)
    {
    case 0: grass.RootColor = color; break;
    case 1: grass.TipColor = color; break;
    case 2: grass.BacklightColor = color; break;
    case 3: grass.SoilColor = color; break;
    default: break;
    }
    TerrainGrass::ReconcileTerrainGrassPreset(grass);
}

template <int Slot>
static void WriteGrassColor(Components::TerrainGrass& grass, uint32_t argb, float)
{
    SetGrassColor(grass, Slot, argb);
}

// The undo step and the writer of each grass color, by slot.
struct GrassColorEdit
{
    const char* StepName;
    void (*Write)(Components::TerrainGrass&, uint32_t, float);
};
static constexpr GrassColorEdit kGrassColorEdits[] = {{"Change Root Color", &WriteGrassColor<0>},
                                                      {"Change Tip Color", &WriteGrassColor<1>},
                                                      {"Change Backlight Color", &WriteGrassColor<2>},
                                                      {"Change Soil Color", &WriteGrassColor<3>}};

// A press on the color chip of `slot` or on its caption opens the picker. A preview and Apply restyle
// the chip and its tooltip; Apply is one undo step. Cancel restores the component as it was, not the color
// it displayed: an Auto root displays its derived color, and that color in the component would end Auto.
static void WireGrassColorPicker(const InspectorContext& ctx, UIElement* swatchRaw, Label* labelRaw, int slot,
                                 const char* name, std::function<void()> onCommitted)
{
    // The picker outlives the row.
    const auto show = [ctx, slot, label = std::string(name), swatch = UIElement::MakeWeakRef(swatchRaw)]
    {
        const ECS::World* world = InspectorDrag::LiveInspectedWorld(ctx);
        const auto* grass = world ? world->GetComponent<Components::TerrainGrass>(ctx.Entity) : nullptr;
        UIElement* chip = swatch.Get();
        if (!grass || !chip)
            return;
        const uint32_t color = GetGrassColor(*grass, slot);
        StyleColorSwatch(chip, color);
        chip->SetTooltip(label + " " + ColorUtils::FormatHexColor(color, ColorUtils::HexColorForm::Rgb));
    };
    show();

    const auto clickHandler = [ctx, slot, show, onCommitted = std::move(onCommitted)](UIEvent& ev)
    {
        if (ev.Button != 0)
            return;
        ev.Stop();
        const ECS::World* world = InspectorDrag::LiveInspectedWorld(ctx);
        const auto* grass = world ? world->GetComponent<Components::TerrainGrass>(ctx.Entity) : nullptr;
        if (!ctx.OpenColorPickerWindow || !grass)
            return;
        using PickerEdit = InspectorUI::InspectorColorPickerEdit;
        PickerEdit::Binding binding = PickerEdit::ForComponent<Components::TerrainGrass>(
            ctx, kGrassColorEdits[slot].StepName, kGrassColorEdits[slot].Write);
        binding.Changed = [show, onCommitted](Editor::EditChangeKind kind)
        {
            show();
            if (kind == Editor::EditChangeKind::UndoRedo && onCommitted)
                onCommitted();
        };
        binding.Applied = onCommitted;
        ctx.OpenColorPickerWindow(GetGrassColor(*grass, slot), 1.0f, PickerEdit::Bind(std::move(binding)));
    };

    swatchRaw->RegisterEventHandler(kEventMouseDown, clickHandler);
    labelRaw->RegisterEventHandler(kEventMouseDown, clickHandler);
}

// One colour chip plus its caption, appended to an existing field container: a colour row's field,
// or the backlight's field beside the strength it tints.
static void AddGrassColorSwatch(const InspectorContext& ctx, UIElement* field, int slot, const char* name,
                                std::function<void()> onCommitted = {})
{
    auto* comp = ctx.World ? ctx.World->GetComponent<Components::TerrainGrass>(ctx.Entity) : nullptr;
    if (!field || !comp)
        return;

    auto group = std::make_unique<UIElement>();
    group->Style()
        .Set(Style::Display, DisplayMode::Flex)
        .Set(Style::FlexDir, FlexDirection::Row)
        .Set(Style::AlignItems, AlignItems::Center)
        .Set(Style::Gap, StyleLength::Px(4.0f));

    auto swatch = std::make_unique<UIElement>();
    UIElement* swatchRaw = swatch.get();
    StyleColorSwatch(swatchRaw, GetGrassColor(*comp, slot));
    swatchRaw->Style().Set(Style::Cursor, CursorStyle::Pointer);
    group->AddChild(std::move(swatch));

    auto label = std::make_unique<Label>();
    label->AddClass("inspector-text");
    label->SetText(name);
    label->Style().Set(Style::Cursor, CursorStyle::Pointer);
    Label* labelRaw = label.get();
    group->AddChild(std::move(label));

    WireGrassColorPicker(ctx, swatchRaw, labelRaw, slot, name, std::move(onCommitted));
    field->AddChild(std::move(group));
}

// A labelled row carrying one colour chip.
static void AddGrassColorRow(const InspectorContext& ctx, UIElement* parent, const char* rowLabel, const char* tooltip,
                             int slot, const char* swatchName, std::function<void()> onCommitted)
{
    using namespace InspectorDrag;
    if (!parent || !ctx.World || !ctx.World->GetComponent<Components::TerrainGrass>(ctx.Entity))
        return;

    UIElement* row = InspectorUI::AddRow(parent);
    InspectorUI::AddLabel(row, rowLabel, tooltip);
    UIElement* field = InspectorUI::AddFieldContainer(row);
    field->Style()
        .Set(Style::FlexDir, FlexDirection::Row)
        .Set(Style::AlignItems, AlignItems::Center)
        .Set(Style::Gap, StyleLength::Px(8.0f));
    AddGrassColorSwatch(ctx, field, slot, swatchName, std::move(onCommitted));
}

// Darken Ground, shown as a percentage. The colour map recomposes the whole terrain when the value
// changes, so a drag previews the value in the field and the map follows once the drag ends: the
// gesture holds the terrain's interactive-edit signal, which the colour map waits out.
static void AddGrassDarkenGroundRow(UIElement* parent, const Components::TerrainGrass& grass, ECS::World* w,
                                    ECS::EntityHandle e, Editor::EditorChangeNotifications* n)
{
    using namespace InspectorDrag;
    auto arm = std::make_shared<Editor::TerrainInteractiveModifierEditArm>();
    const auto apply = [](Components::TerrainGrass& u, float percent) {
        u.GroundDarkening = std::isfinite(percent) ? Math::Clamp01(percent / 100.0f) : 0.0f;
    };
    FloatField* field = AddFloatRowWithDrag(
        parent, "Darken Ground", grass.GroundDarkening * 100.0f,
        [w, e, n, arm, apply](float v)
        {
            auto* comp = w->GetComponent<Components::TerrainGrass>(e);
            if (!comp)
                return;
            arm->Arm();
            Components::TerrainGrass updated = *comp;
            apply(updated, v);
            Editor::PreviewComponentUpdate(w, e, n, updated);
        },
        [w, e, n, arm, apply](float v)
        {
            if (auto* comp = w->GetComponent<Components::TerrainGrass>(e))
            {
                Components::TerrainGrass updated = *comp;
                apply(updated, v);
                Editor::CommitComponentUpdate(w, e, n, updated);
            }
            arm->Release();
        },
        0.0f,
        "Mixes the ground under the blades toward Soil Color by this amount times how much grass "
        "stands there. At 0% the ground keeps its own color. A Grass Area region lowers it inside its shape with its own "
        "Darken Ground row. Applies when you release the value.",
        0.0f, 100.0f);
    if (field)
        field->SetSuffix("%");
}

// Root Color: Auto (derived from Tip Color, the default) or an authored colour. The swatch always
// shows the colour the blades use; picking a colour authors it, and the Auto button clears it. The
// caption is the shared colour row's readout, so a narrow column ends it in an ellipsis.
static void AddGrassRootColorRow(const InspectorContext& ctx, UIElement* parent)
{
    ECS::World* w = ctx.World;
    const ECS::EntityHandle e = ctx.Entity;
    const auto* grass = w ? w->GetComponent<Components::TerrainGrass>(e) : nullptr;
    if (!parent || !grass)
        return;
    const bool automatic = grass->RootColor == Components::kTerrainGrassAutoRootColor;
    const char* autoName = grass->UseSplatRootColor ? "Auto (from ground)" : "Auto (from tip color)";
    const char* caption = automatic ? autoName : "Root";

    const InspectorUI::ColorSwatchRow row = InspectorUI::AddColorSwatchRow(parent, "Root Color",
        "The color at the root of each blade's own gradient. Auto starts it from the color of the "
        "ground under the blade, so the blade goes from its ground into the leaf; with Splat Root "
        "Color off, Auto uses Tip Color at 40% of its brightness. Pick a color to set it yourself; "
        "Auto clears it again. Over the Root Fade span the base of the blade also takes the color "
        "of the ground under it.",
        OpaqueArgb(GetGrassColor(*grass, 0)), caption);
    if (!row.Swatch || !row.Value)
        return;
    WireGrassColorPicker(ctx, row.Swatch, row.Value, 0, caption, ctx.RequestInspectorRefresh);
    if (automatic)
        return;
    UIElement* field = row.Value->GetParent();

    auto button = std::make_unique<Button>();
    button->SetId("terrain-grass-root-color-auto");
    button->AddClass("small");
    button->SetText("Auto");
    button->SetTooltip("Set Root Color to Auto");
    button->RegisterEventHandler(kEventButtonClick, [w, e, n = ctx.ChangeNotifications,
                                                     requestRefresh = ctx.RequestInspectorRefresh](UIEvent&)
        {
            auto* c = w->GetComponent<Components::TerrainGrass>(e);
            if (!c)
                return;
            Components::TerrainGrass updated = *c;
            updated.RootColor = Components::kTerrainGrassAutoRootColor;
            TerrainGrass::ReconcileTerrainGrassPreset(updated);
            Editor::CommitComponentUpdate(w, e, n, updated);
            if (requestRefresh)
                requestRefresh();
        });
    field->AddChild(std::move(button));
}

// Sets the Height Range text when the terrain's range differs from `shown`. The format runs only on a change.
static void RefreshHeightRange(Label& text, const TerrainECS::TerrainService& terrainService, ECS::World& world,
                               ECS::EntityHandle entity, TerrainECS::TerrainHeightRangeMeters& shown)
{
    const Components::Terrain* terrain = world.GetComponent<Components::Terrain>(entity);
    if (!terrain)
        return;
    const TerrainECS::TerrainHeightRangeMeters range =
        terrainService.GetHeightRangeMeters(*terrain, TerrainECS::ResolveGeneratedNoiseRelief(world));
    if (range.Min == shown.Min && range.Max == shown.Max)
        return;
    shown = range;
    text.SetText(Editor::TerrainRuleVocabulary::FormatHeightRange({range.Min, range.Max}));
}

// The read-only height range of a planar terrain, in meters above its base: the unit and the
// domain of its height rules. Read again each frame: the range changes when the terrain is provisioned again.
static void AddHeightRangeRow(UIElement* parent, const InspectorContext& ctx, const Components::Terrain& terrain)
{
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!parent || !terrainService || !ctx.World)
        return;
    const TerrainECS::TerrainHeightRangeMeters range =
        terrainService->GetHeightRangeMeters(terrain, TerrainECS::ResolveGeneratedNoiseRelief(*ctx.World));

    Label* shown = InspectorUI::AddReadoutRow(
        parent, "Height Range",
        "The lowest and highest ground of the whole terrain with its modifier volumes and sculpting, in meters above "
        "the terrain's World Position, read on a grid of the terrain's samples. A peak or a pit narrower than the "
        "grid's spacing can be missed. The parts of the terrain that load as the camera moves do not change it. "
        "Height conditions in the surface rules use these meters.",
        Editor::TerrainRuleVocabulary::FormatHeightRange({range.Min, range.Max}), nullptr);
    if (shown && ctx.FrameRefreshCallbacks)
        ctx.FrameRefreshCallbacks->push_back(
            [shown, terrainService, world = ctx.World, entity = ctx.Entity, shownRange = range]() mutable
            { RefreshHeightRange(*shown, *terrainService, *world, entity, shownRange); });
}

// What an unbound layer actually looks like on the surface, said out loud rather than left as an
// empty slot: the fallback is a real shading path (built-in tint + procedural variation), not a
// missing texture. Only shown while the slot is empty — binding a texture neutralises the tint.
static void AddFallbackTintRow(UIElement* parent, uint32_t layer, const std::string& id,
                               bool showInfoCards)
{
    using namespace InspectorDrag;
    if (!parent)
        return;

    UIElement* row = InspectorUI::AddRow(parent);
    row->SetId(id);
    InspectorUI::AddLabel(row, "Unbound",
             "No texture bound: the surface shades this layer with a built-in color plus "
             "procedural variation.");
    UIElement* field = InspectorUI::AddFieldContainer(row);
    field->Style()
        .Set(Style::FlexDir, FlexDirection::Row)
        .Set(Style::AlignItems, AlignItems::Center)
        .Set(Style::Gap, StyleLength::Px(8.0f));

    auto swatch = std::make_unique<UIElement>();
    StyleColorSwatch(swatch.get(), TerrainLayers::FallbackTintSwatchArgb(layer));
    field->AddChild(std::move(swatch));

    auto label = std::make_unique<Label>();
    label->AddClass("inspector-text");
    label->SetText("Built-in tint (procedural)");
    field->AddChild(std::move(label));

    if (showInfoCards)
        InspectorUI::AddInfoCard(
            parent, "Assign a texture to switch this layer to the textured path.");
}

// Bind a channel role to one of the library's materials, or create a material and bind it in
// one gesture. Both write the component's role slot, so the picker and what the surface shades are
// the same fact; create-new additionally appends to the library document. The two writes are one
// compound undo entry, because one click should cost one undo.
//
// The row itself is built by TerrainRoleMaterials — the panel supplies the commit, which is a
// component write this is the only place for.
static void WireRoleMaterialPicker(Dropdown* picker, uint32_t role, const InspectorContext& ctx)
{
    namespace Roles = Editor::TerrainRoleMaterials;
    using namespace InspectorDrag;
    if (!picker)
        return;

    ECS::World* w = ctx.World;
    ECS::EntityHandle e = ctx.Entity;
    Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;
    Editor::UndoRedoService* undo = ctx.Undo;
    auto requestRefresh = ctx.RequestInspectorRefresh;

    picker->SetOnValueChanged(
        [w, e, n, undo, role, requestRefresh](const std::string& value)
        {
            // Re-resolve rather than capturing the asset: the callback outlives this build, and
            // the terrain may have been re-bound or the library evicted in between.
            auto* live = w ? w->GetComponent<Components::Terrain>(e) : nullptr;
            TerrainMaterialLibraryAsset* library =
                live ? Roles::ResolveLibrary(*live) : nullptr;
            if (!library)
                return;

            // A bind option's value is the slot it binds; a create has to allocate one, which a
            // library holding all 256 cannot do.
            const bool create = value == Roles::kCreateMaterialOptionValue;
            const std::optional<uint64_t> parsed = create ? library->NextFreeSlotId() : ParseUnsigned(value);
            if (!parsed || *parsed >= Terrain::kMaxTerrainMaterials)
                return;
            const auto requested = static_cast<uint32_t>(*parsed);

            if (undo)
                undo->BeginCompound(create ? "Create Terrain Material" : "Bind Terrain Material");

            // Which slot a created material took comes back from the add, which resolves it
            // against the list it is mutating — the path the library panel and the grid's add tile
            // share.
            const uint32_t slot = create ? Roles::AddLibraryMaterial(library, undo, {}) : requested;
            if (slot >= Terrain::kMaxTerrainMaterials)
            {
                if (undo)
                    undo->EndCompound();
                return;
            }

            CommitComponentWithUndo<Components::Terrain>(
                w, e, n, undo, "Bind Terrain Material",
                [role, slot](Components::Terrain& u)
                { u.LayerRoleSlot[role] = static_cast<uint8>(slot); });

            if (undo)
                undo->EndCompound();

            // Every row's option list is the library, so a create or a re-bind leaves it stale.
            if (requestRefresh)
                requestRefresh();
        });
}

// One layer's authoring card: the texture slot, its tiling, and the hex-tiling opt-in. Every
// commit routes through CommitComponentWithUndo, so an edit is one undo entry AND still fires the
// Commit notification the terrain's per-frame re-provision reads (CBTUpdateSystem republishes the
// layer palette from the component every frame — shading-only, no rebake).
//
// These rows are the pre-library authoring path and are shown only while no library resolves: the
// component's per-layer fields are read by exactly one code path, and a bound library replaces it.
// Showing them under a library would offer controls that change nothing. The card is titled by the
// layer's semantic name, which with no library is all a layer has to be called.
static void AddPreLibraryLayerCard(UIElement* parent, uint32_t layer, const InspectorContext& ctx)
{
    using namespace InspectorDrag;
    auto* terrain = ctx.World ? ctx.World->GetComponent<Components::Terrain>(ctx.Entity) : nullptr;
    if (!parent || !terrain || layer >= TerrainLayers::kCount)
        return;

    ECS::World* w = ctx.World;
    ECS::EntityHandle e = ctx.Entity;
    Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;
    Editor::UndoRedoService* undo = ctx.Undo;

    // One heading style across the panel, whatever level a block sits at: a layer card heads the
    // same way Material Layers above it does — and remembers its own state, because binding a
    // texture on this very card requests the rebuild that would otherwise reopen it.
    UIElement* content = AddSection(parent, "MaterialLayer", TerrainLayers::kNames[layer]);
    if (!content)
        return;

    const std::string idPrefix = "terrain-layer-" + std::to_string(layer);

    AssetField* textureField = InspectorUI::AddAssetFieldRow(content, "Texture",
        terrain->LayerAlbedoTexture[layer].ToGuid(),
        {AssetType::Texture},
        &EngineCore::GetInstance().GetAssetManager().GetRegistry(),
        [w, e, n, undo, layer, requestRefresh = ctx.RequestInspectorRefresh](const GUID& guid)
        {
            CommitComponentWithUndo<Components::Terrain>(
                w, e, n, undo, "Change Terrain Layer Texture",
                [layer, guid](Components::Terrain& u) { TerrainLayers::SetAlbedo(u, layer, guid); });
            // Binding or clearing flips the card between the texture path and the built-in-tint
            // notice, so the rows themselves change — rebuild rather than leave a stale notice.
            if (requestRefresh)
                requestRefresh();
        },
        ctx.Thumbnails,
        "Albedo texture for this layer, projected triplanar. Empty leaves the layer on the "
        "built-in tint.");
    if (textureField)
        textureField->SetId(idPrefix + "-texture");

    InspectorUI::AddTextureSlotPreview(content, terrain->LayerAlbedoTexture[layer].ToGuid(),
        [w, e, n, undo, layer, requestRefresh = ctx.RequestInspectorRefresh](const GUID& dropped)
        {
            CommitComponentWithUndo<Components::Terrain>(
                w, e, n, undo, "Change Terrain Layer Texture",
                [layer, dropped](Components::Terrain& u)
                { TerrainLayers::SetAlbedo(u, layer, dropped); });
            if (requestRefresh)
                requestRefresh();
        });

    if (!TerrainLayers::IsTextured(*terrain, layer))
        AddFallbackTintRow(content, layer, idPrefix + "-fallback", ctx.ShowInfoCards);

    FloatField* tilingField = AddComponentFloatRowWithDrag<Components::Terrain>(
        content, "Tiling", terrain->LayerTiling[layer], w, e, n, undo,
        "Change Terrain Layer Tiling",
        [layer](Components::Terrain& u, float v) { TerrainLayers::SetTiling(u, layer, v); },
        1.0f,
        "Repeat rate for this layer against the terrain's Base Tiling (2 = twice as many "
        "repeats, so half the feature size). 0 = use Base Tiling unchanged.",
        {}, 0.0f, 64.0f);
    if (tilingField)
        tilingField->SetId(idPrefix + "-tiling");

    Toggle* hexToggle = AddToggleRow(content, "Hex Tiling",
        TerrainLayers::IsHexTiling(*terrain, layer),
        [w, e, n, undo, layer](bool v)
        {
            CommitComponentWithUndo<Components::Terrain>(
                w, e, n, undo, "Toggle Terrain Layer Hex Tiling",
                [layer, v](Components::Terrain& u) { TerrainLayers::SetHexTiling(u, layer, v); });
        },
        "Breaks visible repetition by blending three hash-rotated copies of the texture on a "
        "hexagonal lattice (Mikkelsen hex-tiling). Costs about 3x this layer's texture samples.");
    if (hexToggle)
        hexToggle->SetId(idPrefix + "-hex");
}

// The way out for a terrain that has no library: mint one from the per-layer fields it already
// shades with. Not a change of appearance — the minted materials reproduce the records the legacy
// path produces — it is the moment those four materials become nameable, editable and extendable.
// A save mints one anyway; this is for a user who wants it now.
static void AddCreateLibraryRow(UIElement* content, const InspectorContext& ctx)
{
    using namespace InspectorDrag;
    if (!content)
        return;

    if (ctx.ShowInfoCards)
        InspectorUI::AddInfoCard(
            content,
            "This terrain has no material library. Creating one captures the four channels it "
            "already shades with, so it looks the same and becomes editable.");

    UIElement* row = InspectorUI::AddRow(content);
    InspectorUI::AddLabel(row, "");
    UIElement* field = InspectorUI::AddFieldContainer(row);

    auto button = std::make_unique<Button>();
    button->SetId("terrain-create-material-library");
    // Filled, like Add Component — `secondary` would make it a transparent outline, a different
    // kind of button from the panel's other actions. Only its size is scaled down.
    button->AddClass("small");
    button->SetText("Create Material Library");
    button->SetTooltip("Writes a .terrainmatlib into the project's asset root holding this "
                       "terrain's four channels, and binds it.");
    button->RegisterEventHandler(kEventButtonClick, [w = ctx.World, e = ctx.Entity, undo = ctx.Undo,
         requestRefresh = ctx.RequestInspectorRefresh](UIEvent&)
        {
            auto& engine = EngineCore::GetInstance();
            if (!w || !engine.IsInitialized())
                return;
            // The project's asset root, not the repo: a library resolved from anywhere else would
            // not survive being packaged with the project.
            Editor::MintTerrainMaterialLibraryFor(*w, e, engine.GetResolvedAssetRoot(),
                                                  "Terrain Materials", engine.GetAssetManager(),
                                                  undo);
            if (requestRefresh)
                requestRefresh();
        });
    field->AddChild(std::move(button));
}

static void AddMaterialLayersSection(const InspectorContext& ctx, const Components::Terrain& terrain)
{
    using namespace InspectorDrag;
    if (!ctx.Parent)
        return;

    UIElement* content = AddSection(ctx.Parent, "Terrain", "Material Layers", /*expandedByDefault=*/false);
    if (!content)
        return;

    FloatField* globalTiling = AddComponentFloatRowWithDrag<Components::Terrain>(
        content, "Base Tiling", terrain.MaterialTiling, ctx.World, ctx.Entity,
        ctx.ChangeNotifications, ctx.Undo, "Change Terrain Base Tiling",
        [](Components::Terrain& u, float v) { u.MaterialTiling = std::max(v, 0.01f); },
        10.0f,
        "World-space size of one texture repeat, in meters — larger = bigger features. Every "
        "material scales from this: a material's own Tiling multiplies its repeat rate, so "
        "Tiling 2 repeats twice as often and halves the feature size.",
        {}, 0.01f, 1000.0f);
    if (globalTiling)
        globalTiling->SetId("terrain-material-tiling");

    AssetField* libraryField = InspectorUI::AddAssetFieldRow(
        content, "Material Library", terrain.MaterialLibraryGuid.ToGuid(),
        {AssetType::TerrainMaterialLibrary},
        &EngineCore::GetInstance().GetAssetManager().GetRegistry(),
        [w = ctx.World, e = ctx.Entity, n = ctx.ChangeNotifications, undo = ctx.Undo,
         requestRefresh = ctx.RequestInspectorRefresh](const GUID& guid)
        {
            // Set-only: an empty library reference means "not migrated yet", and the
            // next scene save mints one back, so a clear would be an edit that undid
            // itself. The field offers no clear button for the same reason.
            if (guid.IsNull())
                return;
            CommitComponentWithUndo<Components::Terrain>(
                w, e, n, undo, "Change Terrain Material Library",
                [guid](Components::Terrain& u) { u.MaterialLibraryGuid.Set(guid); });
            // Binding swaps the section between the material grid and the pre-library
            // per-layer cards, so the section's rows themselves change.
            if (requestRefresh)
                requestRefresh();
        },
        ctx.Thumbnails,
        "The material list this terrain shades from. Several terrains can share one. A terrain "
        "with none shades from the per-channel textures below until it gets one — which the next "
        "scene save does for it.");
    if (libraryField)
    {
        libraryField->SetId("terrain-material-library");
        libraryField->SetClearable(false);
    }

    TerrainMaterialLibraryAsset* library = Editor::TerrainRoleMaterials::ResolveLibrary(terrain);
    if (terrain.MaterialLibraryGuid.IsNull())
        AddCreateLibraryRow(content, ctx);
    Editor::TerrainRoleMaterials::AddOpenLibraryRow(content, library, ctx.PingAsset);

    // One statement for the whole section, not one per channel: every channel says the same thing
    // about the same library, and the button above is the action it names.
    if (library && ctx.ShowInfoCards)
        InspectorUI::AddInfoCard(
            content,
            "Tint, textures and per-material tiling belong to the material — Edit Materials opens "
            "the library. Base Tiling above scales every material.");

    // A bound terrain shades from the library's materials, so those are what the section shows;
    // the four channel roles are a binding over them and sit in the block below. An
    // unmigrated one still authors four textures, tilings and hex toggles per channel, which needs
    // the cards.
    if (library)
    {
        Editor::TerrainRoleMaterials::AddMaterialGrid(
            content, library,
            [w = ctx.World, e = ctx.Entity, undo = ctx.Undo,
             requestRefresh = ctx.RequestInspectorRefresh]
            {
                // Re-resolve rather than capturing the asset: the handler outlives this build, and
                // the asset manager's loaded map is a library's only strong owner — opening
                // another project ejects the very asset this grid was built from.
                namespace Roles = Editor::TerrainRoleMaterials;
                auto* live = w ? w->GetComponent<Components::Terrain>(e) : nullptr;
                TerrainMaterialLibraryAsset* resolved = live ? Roles::ResolveLibrary(*live)
                                                             : nullptr;
                if (!resolved)
                    return;
                (void)Roles::AddLibraryMaterial(resolved, undo, requestRefresh);
            },
            ctx.PingAsset);

        const Editor::TerrainRoleMaterials::LayerRoleBlock roleBlock =
            Editor::TerrainRoleMaterials::AddLayerRoleBlock(content, terrain, library);
        for (size_t role = 0; role < roleBlock.Pickers.size(); ++role)
            WireRoleMaterialPicker(roleBlock.Pickers[role], static_cast<uint32_t>(role), ctx);

        if (library->NextFreeSlotId() == TerrainMaterialLibraryAsset::kInvalidSlotId &&
            ctx.ShowInfoCards)
        {
            InspectorUI::AddInfoCard(content,
                                     "All 256 slot IDs are taken, so no new material can be "
                                     "created. Remove a retired material in the library to free "
                                     "one.");
        }
    }
    else
    {
        for (uint32_t layer = 0; layer < TerrainLayers::kCount; ++layer)
            AddPreLibraryLayerCard(content, layer, ctx);
    }
}

} // namespace

void RegisterTerrainInspector()
{
    InspectorFn fn = [](const InspectorContext& ctx)
    {
        if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
            return;

        auto* terrain = ctx.World->GetComponent<Components::Terrain>(ctx.Entity);
        if (!terrain)
        {
            InspectorUI::AddLine(ctx.Parent, "(Terrain missing)");
            return;
        }

        ECS::World* w = ctx.World;
        ECS::EntityHandle e = ctx.Entity;
        Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;
        Editor::UndoRedoService* undo = ctx.Undo;

        using namespace InspectorDrag;

        // Helper: invalidate cached morph ranges after terrain config changes.
        auto invalidateMorphRanges = [](const Components::Terrain& updated)
        {
            if (auto* svc = TerrainECS::TerrainService::TryGet())
            {
                TerrainECS::TerrainHandle h{updated.TerrainDataHandle, updated.TerrainDataGeneration};
                if (auto* data = svc->GetTerrainData(h))
                    data->MorphRangesComputed = false;
            }
        };

        Editor::AddTerrainDrawnNotice(ctx.Parent, *w, e);

        // ---- Terrain Type ----
        // What kind of terrain this is, and so which of the sections below even apply. It heads the
        // panel because everything under it is conditional on the answer.
        UIElement* terrainType = AddSection(ctx.Parent, "Terrain", "Terrain Type");
        {
            static const std::vector<Dropdown::Option> kDomainOptions = {
                {"0", "Planar"},
                {"1", "Spherical"},
            };
            int selectedIdx = (terrain->Domain == Components::TerrainDomain::Spherical) ? 1 : 0;
            auto* domainDD = InspectorUI::AddDropdownRow(terrainType, "Domain", kDomainOptions, selectedIdx,
                "Planar = heightmap terrain. Spherical = cube-sphere planet (radius + relief below).");
            domainDD->SetOnValueChanged(
                [w, e, n, requestRefresh = ctx.RequestInspectorRefresh, invalidateMorphRanges](const std::string& value) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    const std::optional<int64_t> domain = ParseInt(value);
                    if (!comp || !domain) return;
                    Components::Terrain updated = *comp;
                    const bool nowSpherical = *domain == 1;
                    updated.Domain = nowSpherical ? Components::TerrainDomain::Spherical
                                                  : Components::TerrainDomain::Planar;
                    Editor::CommitComponentUpdate(w, e, n, updated);
                    // Invariant: a spherical terrain carries the base-relief component so it
                    // renders (with defaults) and is tunable via the Planet Relief section;
                    // a planar one carries none. Mirrors ProvisionTerrainEntity's gating.
                    if (nowSpherical)
                    {
                        if (!w->GetComponent<Components::TerrainPlanetRelief>(e))
                            w->AddComponentImmediate(e, Components::TerrainPlanetRelief{});
                    }
                    else if (w->GetComponent<Components::TerrainPlanetRelief>(e))
                    {
                        w->RemoveComponentImmediate<Components::TerrainPlanetRelief>(e);
                    }
                    invalidateMorphRanges(updated);
                    if (requestRefresh)
                        requestRefresh();
                });
        }

        // ---- Base ----
        // Where a heightmap plane's heights come from. A planet's come from its Planet fields.
        if (terrain->Domain == Components::TerrainDomain::Planar)
            AddTerrainBaseSourceSection(ctx);

        // ---- Terrain Settings ----
        // How big this terrain is, in the terms its domain measures size by: a heightmap plane's
        // extent and sample rate, or a planet's radius. The two sets are exclusive — a plane's
        // dimensions mean nothing on a sphere, and changing them there was a silent no-op that
        // confused users. The Domain row above requests a rebuild, so this re-evaluates on a switch.
        constexpr float kNoDefault = std::numeric_limits<float>::quiet_NaN();
        UIElement* settings = AddSection(ctx.Parent, "Terrain", "Terrain Settings");
        if (terrain->Domain == Components::TerrainDomain::Planar)
        {
            const std::string sizeError =
                TerrainECS::PlanarTerrainSizeError(terrain->SizeX, terrain->SizeZ, terrain->SamplesPerMeter);
            AddPlanarSizeRefusalNotice(settings, sizeError);
            // A commit can make a refused size valid: the panel then rebuilds without the notice.
            const std::function<void()> refreshIfRefused =
                sizeError.empty() ? std::function<void()>{} : ctx.RequestInspectorRefresh;
            AddFloatRowWithDrag(settings, "Size X", terrain->SizeX,
                [w, e, n](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.SizeX = ClampTerrainSide(v, updated.SamplesPerMeter);
                    Editor::PreviewComponentUpdate(w, e, n, updated);
                },
                [w, e, n, invalidateMorphRanges, refreshIfRefused](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.SizeX = ClampTerrainSide(v, updated.SamplesPerMeter);
                    Editor::CommitComponentUpdate(w, e, n, updated);
                    invalidateMorphRanges(updated);
                    if (refreshIfRefused)
                        refreshIfRefused();
                },
                kNoDefault, "World-space width of the heightmap terrain (meters). Planar only.");

            AddFloatRowWithDrag(settings, "Size Z", terrain->SizeZ,
                [w, e, n](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.SizeZ = ClampTerrainSide(v, updated.SamplesPerMeter);
                    Editor::PreviewComponentUpdate(w, e, n, updated);
                },
                [w, e, n, invalidateMorphRanges, refreshIfRefused](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.SizeZ = ClampTerrainSide(v, updated.SamplesPerMeter);
                    Editor::CommitComponentUpdate(w, e, n, updated);
                    invalidateMorphRanges(updated);
                    if (refreshIfRefused)
                        refreshIfRefused();
                },
                kNoDefault, "World-space depth of the heightmap terrain (meters). Planar only.");

            AddFloatRowWithDrag(settings, "Height Scale", terrain->HeightScale,
                [w, e, n](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.HeightScale = std::max(0.01f, v);
                    Editor::PreviewComponentUpdate(w, e, n, updated);
                },
                [w, e, n, invalidateMorphRanges](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.HeightScale = std::max(0.01f, v);
                    Editor::CommitComponentUpdate(w, e, n, updated);
                    invalidateMorphRanges(updated);
                },
                kNoDefault,
                "Vertical scale of the heightmap (meters). Planar only — a planet's relief comes "
                "from the Planet fields.");

            // A flat Function base has no heights to span: the service reports its nominal band.
            if (!IsFlatFunctionBase(*terrain))
                AddHeightRangeRow(settings, ctx, *terrain);

            const bool belowMinDensity =
                sizeError.empty() && terrain->SamplesPerMeter < Terrain::kMinSamplesPerMeter;
            const std::string minimumDensityText = FormatFloat(Terrain::kMinSamplesPerMeter);
            const std::string densityTooltip = std::format(
                "Heightmap resolution in samples per meter (minimum {}). Planar only — a planet "
                "refines procedurally from Planet Radius.",
                minimumDensityText);
            const std::function<void()> refreshOnDensityCommit =
                (!sizeError.empty() || belowMinDensity) ? ctx.RequestInspectorRefresh : std::function<void()>{};
            auto samplesPerMeterField = std::make_shared<FloatField*>(nullptr);
            *samplesPerMeterField = AddFloatRowWithDrag(settings, "Samples Per Meter", terrain->SamplesPerMeter,
                [w, e, n](float value) {
                    auto* component = w->GetComponent<Components::Terrain>(e);
                    if (!component) return;
                    Components::Terrain updated = *component;
                    updated.SamplesPerMeter = ClampTerrainDensity(value, updated);
                    Editor::PreviewComponentUpdate(w, e, n, updated);
                },
                [w, e, n, invalidateMorphRanges, refreshOnDensityCommit, samplesPerMeterField](float value) {
                    auto* component = w->GetComponent<Components::Terrain>(e);
                    if (!component) return;
                    Components::Terrain updated = *component;
                    updated.SamplesPerMeter = ClampTerrainDensity(value, updated);
                    if (*samplesPerMeterField && updated.SamplesPerMeter != value)
                        (*samplesPerMeterField)->SetValueWithoutNotify(updated.SamplesPerMeter);
                    Editor::CommitComponentUpdate(w, e, n, updated);
                    invalidateMorphRanges(updated);
                    if (refreshOnDensityCommit)
                        refreshOnDensityCommit();
                },
                kNoDefault,
                densityTooltip.c_str(),
                Terrain::kMinSamplesPerMeter);
            (*samplesPerMeterField)->SetValueRange(Terrain::kMinSamplesPerMeter, std::numeric_limits<float>::infinity());
            if (belowMinDensity)
            {
                InspectorUI::AddNotice(
                    settings,
                    std::format("Samples Per Meter below {0} builds at the {0} minimum.", minimumDensityText),
                    EditorUI::InspectorNotice::Kind::Information);
            }

            AddFloatRowWithDrag(settings, "Streaming Radius", terrain->StreamingRadius,
                [w, e, n](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.StreamingRadius = std::max(0.0f, v);
                    Editor::PreviewComponentUpdate(w, e, n, updated);
                },
                [w, e, n](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.StreamingRadius = std::max(0.0f, v);
                    Editor::CommitComponentUpdate(w, e, n, updated);
                },
                kNoDefault, "Tile streaming radius, meters (0 = auto from LOD ranges). Planar only.");

            // What the three rows above actually bought. Rendered here, at the rows that decide
            // it, because a summary elsewhere in the panel is hundreds of pixels from the drag.
            Editor::AddTerrainSizingNotice(settings, terrain->SizeX, terrain->SizeZ, terrain->SamplesPerMeter);

            // Water the terrain sits under (Terrain::SeaLevel): one toggle, and the height only
            // while it is set, so an unset level never shows the sentinel as a number.
            const bool seaLevelSet = terrain->SeaLevel > Components::kNoTerrainSeaLevel;
            AddToggleRow(settings, "Sea Level", seaLevelSet,
                [w, e, n, requestRefresh = ctx.RequestInspectorRefresh](bool on) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.SeaLevel = on ? 0.0f : Components::kNoTerrainSeaLevel;
                    Editor::CommitComponentUpdate(w, e, n, updated);
                    if (requestRefresh)
                        requestRefresh();
                },
                "Height of a calm water surface the terrain sits under, such as a water mesh. The "
                "renderer keeps the seabed hidden below it coarse instead of spending its triangle "
                "budget there. An Ocean entity supplies its own sea level and overrides this.");
            if (seaLevelSet)
            {
                AddFloatRowWithDrag(settings, "Sea Level Height", terrain->SeaLevel,
                    [w, e, n](float v) {
                        auto* comp = w->GetComponent<Components::Terrain>(e);
                        if (!comp) return;
                        Components::Terrain updated = *comp;
                        updated.SeaLevel = v;
                        Editor::PreviewComponentUpdate(w, e, n, updated);
                    },
                    [w, e, n](float v) {
                        auto* comp = w->GetComponent<Components::Terrain>(e);
                        if (!comp) return;
                        Components::Terrain updated = *comp;
                        updated.SeaLevel = v;
                        Editor::CommitComponentUpdate(w, e, n, updated);
                    },
                    kNoDefault,
                    "World Y of the water surface, meters. Seabed more than a couple of meters "
                    "below it is treated as hidden; the shoreline keeps full detail.");
            }
        }
        else
        {
            const float32 texel = terrain->SamplesPerMeter > 0.0f ? 1.0f / terrain->SamplesPerMeter : 0.0f;
            // The largest planet the page store holds at this texel, rounded down to a float32. A texel
            // of 0 holds no page, so it sets no maximum.
            const uint64 largestRadius =
                TerrainECS::LargestPlanetRadius(PageStreaming::kPageStoreMaxSamplesPerAxis, texel);
            float32 maxRadius = std::numeric_limits<float32>::infinity();
            if (largestRadius != 0u)
                maxRadius = static_cast<float32>(largestRadius);
            if (largestRadius != 0u && static_cast<uint64>(maxRadius) > largestRadius)
                maxRadius = std::nextafter(maxRadius, 0.0f);
            // The commit rebuilds the inspector: the sculpt refusal notice below reads the radius.
            AddFloatRowWithDrag(settings, "Planet Radius", terrain->PlanetRadius,
                [w, e, n](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.PlanetRadius = std::max(1.0f, v);
                    Editor::PreviewComponentUpdate(w, e, n, updated);
                },
                [w, e, n, requestRefresh = ctx.RequestInspectorRefresh](float v) {
                    auto* comp = w->GetComponent<Components::Terrain>(e);
                    if (!comp) return;
                    Components::Terrain updated = *comp;
                    updated.PlanetRadius = std::max(1.0f, v);
                    Editor::CommitComponentUpdate(w, e, n, updated);
                    if (requestRefresh)
                        requestRefresh();
                },
                kNoDefault,
                "Sphere radius in meters, centered at the entity origin. A saved sculpt fits a range of "
                "radii: outside that range the sculpt does not show until the radius is back inside it, "
                "and a warning below states the range.",
                1.0f, std::max(1.0f, maxRadius));
            AddPlanetAtmosphereRows(settings, ctx);
            AssetField* heightLayer = InspectorUI::AddAssetFieldRow(
                settings, "Height Layer", terrain->HeightLayerGuid.ToGuid(), {AssetType::TerrainHeightLayer},
                &EngineCore::GetInstance().GetAssetManager().GetRegistry(), {}, ctx.Thumbnails,
                "The planet's sculpt: the file that holds the height the brush adds, in the scene's Zones "
                "folder. Save writes it and sets this row; you cannot change or clear it here.");
            // Only a save sets the reference, so the field is read-only and has no clear button.
            heightLayer->SetId("terrain-height-layer");
            heightLayer->SetClearable(false);
            heightLayer->SetEnabled(false);
            Editor::AddPlanetSculptRefusalNotice(settings, e,
                                                 TerrainECS::PlanetFaceSamples(terrain->PlanetRadius, texel), texel);
            Editor::AddPlanetSurfaceFitNotice(settings, e, ctx.FrameRefreshCallbacks);
        }

        // ---- Material Layers ----
        // What the surface shades with: the bound library's materials, and under them the
        // channel roles they bind to. Which channel shows where is decided by the splat --
        // written by the terrain's authored surface rule rows and paint effects -- while the
        // materials decide what each one looks like.
        AddMaterialLayersSection(ctx, *terrain);

        // ---- Advanced ----
        // Tuning and diagnostics, shut by default: the dials below are read far less often than
        // they are scrolled past.
        UIElement* advanced = AddSection(ctx.Parent, "Terrain", "Advanced", false);

        AddComponentFloatSliderRow<Components::Terrain>(
            advanced, "Target Pixel Error", terrain->TargetPixelError, 1.0f, 32.0f, w, e, n,
            undo, "Change Terrain Target Pixel Error",
            [](Components::Terrain& u, float v) { u.TargetPixelError = std::clamp(v, 1.0f, 32.0f); },
            "Longest triangle edge on screen, in pixels at 1080 rows; it scales with the view's "
            "height, so every resolution of the same aspect ratio draws the same triangle count. "
            "Lower = finer distant ground, at about 1/value^2 triangles. Default 11. On a "
            "heightfield terrain, near the camera the triangles stop at the height data's own "
            "spacing; a planet refines procedurally.");
        AddBehindCameraDetailRow(advanced, ctx, *terrain);

        // CBT debug visualization: tints each bisector triangle so the live LEB bisection
        // structure is visible (planar + planet). Not serialized — a transient authoring aid.
        {
            // One option per TerrainDebugView value: a mode the shader implements but the list
            // omits would be rendered while the dropdown showed a different mode's label.
            static const std::vector<Dropdown::Option> kDebugViewOptions = {
                {"0", "Off"},
                {"1", "Facets (CBT triangulation)"},
                {"2", "Atlas slots (resident window)"},
            };
            // The options carry ENUM VALUES; the dropdown wants a list INDEX. Resolving by value
            // keeps the list order independent of the enum numbering.
            const std::string debugValue = std::to_string(static_cast<uint32_t>(terrain->DebugView));
            int debugIdx = 0;
            for (size_t oi = 0; oi < kDebugViewOptions.size(); ++oi)
                if (kDebugViewOptions[oi].value == debugValue)
                    debugIdx = static_cast<int>(oi);
            auto* debugDD = InspectorUI::AddDropdownRow(advanced, "Debug View", kDebugViewOptions, debugIdx,
                "Facets tints each CBT triangle by its slot so the live triangulation "
                "(density, splits) reads on the surface. Atlas slots tints each pixel by the "
                "atlas slot its splat/normal taps resolve to, gray outside the resident window; "
                "it shades normally on terrain that is not atlas-backed. Off = normal shading.");
            debugDD->SetOnValueChanged([w, e, n](const std::string& value) {
                auto* comp = w->GetComponent<Components::Terrain>(e);
                const std::optional<int64_t> view = ParseInt(value);
                if (!comp || !view) return;
                Components::Terrain updated = *comp;
                updated.DebugView = static_cast<Components::TerrainDebugView>(*view);
                Editor::CommitComponentUpdate(w, e, n, updated);
            });
        }

        // ---- Rendering ----
        UIElement* rendering = AddSection(ctx.Parent, "Terrain", "Terrain Rendering");

        InspectorDrag::AddComponentRenderLayersRow<Components::Terrain>(
            rendering, "Render Layers", &Components::Terrain::RenderLayers, w, e, n, undo,
            "Change Terrain Render Layers",
            "The render layers this terrain is on. A view draws it when they share a layer.",
            Editor::kRenderLayersNothingTooltip);

        AddToggleRow(rendering, "Cast Shadows", terrain->CastShadows,
            [w, e, n, undo](bool enabled) {
                CommitComponentWithUndo<Components::Terrain>(w, e, n, undo, "Change Terrain Cast Shadows",
                    [enabled](Components::Terrain& updated) { updated.CastShadows = enabled; });
            });

        AddToggleRow(rendering, "Receive Shadows", terrain->ReceiveShadows,
            [w, e, n, undo](bool enabled) {
                CommitComponentWithUndo<Components::Terrain>(w, e, n, undo, "Change Terrain Receive Shadows",
                    [enabled](Components::Terrain& updated) { updated.ReceiveShadows = enabled; });
            });

        // Physics collision is controlled by adding a HeightFieldColliderShape
        // component to the entity, not by a flag on the Terrain component.
    };

    InspectorRegistry::Get().RegisterComponentInspector<Components::Terrain>(std::move(fn));

    // Planet Relief: the planet's base procedural noise, split out of Terrain so its
    // dials read as authoring (not a heightmap control). Only spherical terrains carry
    // the component, so this section appears exactly when relief applies.
    InspectorFn reliefFn = [](const InspectorContext& ctx)
    {
        if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
            return;

        auto* relief = ctx.World->GetComponent<Components::TerrainPlanetRelief>(ctx.Entity);
        if (!relief)
        {
            InspectorUI::AddLine(ctx.Parent, "(TerrainPlanetRelief missing)");
            return;
        }
        Editor::AddPlanetEditsNotice(ctx.Parent, ctx.Entity);

        ECS::World* w = ctx.World;
        ECS::EntityHandle e = ctx.Entity;
        Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;

        using namespace InspectorDrag;

        AddComponentFloatRowWithDrag<Components::TerrainPlanetRelief>(
            ctx.Parent, "Amplitude (m)", relief->Amplitude, w, e, n,
            [](Components::TerrainPlanetRelief& u, float v) { u.Amplitude = std::max(0.0f, v); },
            "How tall the planet's base hills and valleys are, in meters. Around 1/40 of the "
            "radius reads well from orbit.",
            {}, 0.0f, 5000.0f);

        AddComponentFloatRowWithDrag<Components::TerrainPlanetRelief>(
            ctx.Parent, "Frequency", relief->Frequency, w, e, n,
            [](Components::TerrainPlanetRelief& u, float v) { u.Frequency = std::max(0.0f, v); },
            "How often features repeat around the globe — higher = smaller, more frequent hills "
            "(wavelength ~= 2*pi*R / frequency).",
            {}, 0.0f, 200.0f);

        AddComponentFloatRowWithDrag<Components::TerrainPlanetRelief>(
            ctx.Parent, "Detail Octaves", static_cast<float>(relief->Octaves), w, e, n,
            [](Components::TerrainPlanetRelief& u, float v) {
                u.Octaves = static_cast<uint32>(std::clamp(static_cast<int>(std::lround(v)), 1, 8));
            },
            "Layers of finer noise stacked on the base shape for surface detail (1-8).",
            {}, 1.0f, 8.0f);
    };

    InspectorRegistry::Get().RegisterComponentInspector<Components::TerrainPlanetRelief>(
        std::move(reliefFn));

    InspectorFn grassFn = [](const InspectorContext& ctx)
    {
        if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
            return;

        auto* grass = ctx.World->GetComponent<Components::TerrainGrass>(ctx.Entity);
        if (!grass)
        {
            InspectorUI::AddLine(ctx.Parent, "(TerrainGrass missing)");
            return;
        }

        ECS::World* w = ctx.World;
        ECS::EntityHandle e = ctx.Entity;
        Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;

        using namespace InspectorDrag;

        // Every alpha-dependent control below reads this one predicate — the same one extraction
        // uses to set the draw gate — so a control cannot claim to be inactive while the draw
        // still honours it. With no renderer to ask it answers "needs alpha": annotating a control
        // as inactive on a guess is worse than leaving it unannotated.
        const bool needsAlpha = TerrainECS::TerrainGrassNeedsAlpha(
            EngineCore::GetInstance().IsInitialized()
                ? EngineCore::GetInstance().GetRenderServices()
                : nullptr,
            *grass, /*answerWithoutServices=*/true);

        // needsAlpha is a SNAPSHOT, and the answer moves without any edit this inspector can see:
        // editing a bound texture on disk bumps its load epoch, the probe re-answers, and the draw
        // flips on the next frame. Rebuilding only on inspector-driven commits would leave the note
        // and the Alpha Cutoff row describing the previous answer — visible-but-inert one way,
        // hidden-but-live the other. That is the drift this predicate exists to prevent, arriving
        // through the disk instead of through a control.
        //
        // Re-checked per frame rather than by subscribing to texture reloads: the probe is cached
        // per texture per epoch, so a steady-state check is a hash lookup, and this also catches
        // every other way the answer can move (asset re-registration, services arriving late) that
        // a reload subscription for today's bound GUIDs would miss.
        //
        // The refresh request is deferred by the inspector, so asking for it from inside
        // TickSimulationRefresh's loop over these callbacks is safe.
        if (ctx.FrameRefreshCallbacks && ctx.RequestInspectorRefresh)
        {
            auto refreshRequested = std::make_shared<bool>(false);
            ctx.FrameRefreshCallbacks->push_back(
                [w, e, needsAlpha, refreshRequested, host = ctx.Parent,
                 requestRefresh = ctx.RequestInspectorRefresh]()
                {
                    if (*refreshRequested || !host || !w || !e.IsValid() || !w->IsValid(e))
                        return;
                    const auto* live = w->GetComponent<Components::TerrainGrass>(e);
                    if (!live)
                        return;
                    const bool nowNeedsAlpha = TerrainECS::TerrainGrassNeedsAlpha(
                        EngineCore::GetInstance().IsInitialized()
                            ? EngineCore::GetInstance().GetRenderServices()
                            : nullptr,
                        *live, /*answerWithoutServices=*/true);
                    if (nowNeedsAlpha == needsAlpha)
                        return;
                    *refreshRequested = true;
                    requestRefresh();
                });
        }

        // GRASS: the dials with distinct, visible, non-overlapping effects — the ones real tuning
        // turns. Everything below the fold is either expert or a stylisation escape hatch, and
        // nothing up here can make the field objectively wrong.
        UIElement* grassSection = AddSection(ctx.Parent, "TerrainGrass", "Grass");

        // The kind of field: picking one writes its whole look, which stays editable below; editing
        // a look dial away from it shows Custom.
        AddTerrainGrassPresetRow(grassSection, w, e, n, ctx.Undo, ctx.RequestInspectorRefresh);

        static const std::string kDensityTooltip =
            "Blade count per square meter at the camera, independent of terrain size. Up to " +
            std::to_string(static_cast<int>(TerrainGrass::kGrassMaxBladesPerSquareMeter)) +
            ". A denser field costs no extra memory: the grass instance pool is a fixed per-view "
            "budget, so the range shortens to pay for the density (the note below says when)";
        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Blades / m²", grass->BladesPerSquareMeter, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.BladesPerSquareMeter =
                    std::clamp(v, 0.0f, TerrainGrass::kGrassMaxBladesPerSquareMeter);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            kDensityTooltip.c_str(), {}, 0.0f, TerrainGrass::kGrassMaxBladesPerSquareMeter);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Range (m)", grass->Range, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.Range = std::max(0.0f, v); },
            Editor::TerrainGrassVocabulary::RangeTooltip().c_str(), {}, 0.0f, 2000.0f);

        // Estimate range with the renderer's budget and this terrain's scaled blade or card density.
        {
            auto& engine = EngineCore::GetInstance();
            auto* loop = engine.IsInitialized() ? engine.GetRenderingLoop() : nullptr;
            auto* systems = loop ? loop->GetSystemManager() : nullptr;
            const auto* extraction = systems ? systems->GetSystem<TerrainECS::TerrainExtractionSystem>() : nullptr;
            const float scale = extraction ? extraction->GrassDensityScale() : 1.0f;
            TerrainGrass::GrassPlacementParams fitInput;
            fitInput.NearDensity =
                (grass->TextureGrass ? grass->TextureCardsPerSquareMeter : grass->BladesPerSquareMeter) * scale;
            fitInput.FarRadius = grass->Range;
            fitInput.Falloff = grass->DensityFalloff;
            const auto plan = TerrainGrass::GrassFitPlacementToBudget(
                fitInput, TerrainGrass::TerrainGrassRenderFeature::kMaxInstancesPerView);
            if (const std::string note = Editor::TerrainGrassVocabulary::RangeFitNote(
                    grass->Range, plan.Params.FarRadius, grass->TextureGrass, scale);
                !note.empty())
                InspectorUI::AddNotice(grassSection, note, EditorUI::InspectorNotice::Kind::Information);
        }

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Blade Height (m)", grass->BladeHeight, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.BladeHeight = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Average blade height in world units", {}, 0.0f, 20.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Blade Width (m)", grass->BladeWidth, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.BladeWidth = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "The whole leaf's width at its base. A meadow leaf is 3 to 8 mm wide; the default is wider so "
            "the default density still covers the ground from eye height and farther out. Use a narrower "
            "width for denser grass or close-up views. The sides stay parallel up to Blade Taper Start, and "
            "a blade is never wider than a fifth of its height", {}, 0.0f, 0.4f);

        // Store blade angles in radians and display them in degrees.
        FloatField* bladeTilt = AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Blade Tilt (deg)", Mathematics::ToDegrees(grass->BladeTilt), w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.BladeTilt = std::clamp(Mathematics::ToRadians(v), 0.0f, Components::kMaxTerrainGrassBladeTilt);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How far a blade leans from vertical where it leaves the ground. The default 14 suits a "
            "meadow of upright leaves; a lawn is near 6, a loose meadow 17 to 29. Each blade takes "
            "this plus or minus 40%, and tilt and bend together never take the tip past 80 degrees "
            "from vertical, so no tip goes into the ground",
            {}, 0.0f, Mathematics::ToDegrees(Components::kMaxTerrainGrassBladeTilt));
        bladeTilt->SetFixedDecimalPlaces(1);

        FloatField* bladeBend = AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Blade Bend (deg)", Mathematics::ToDegrees(grass->BladeBend), w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.BladeBend = std::clamp(Mathematics::ToRadians(v), 0.0f, Components::kMaxTerrainGrassBladeBend);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How far a blade curves over its length under its own weight; the tip droops by 0.6 of "
            "this again. The wind bends it further. Each blade takes this plus or minus 40%",
            {}, 0.0f, Mathematics::ToDegrees(Components::kMaxTerrainGrassBladeBend));
        bladeBend->SetFixedDecimalPlaces(1);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Blade Twist (turns)", grass->BladeTwist, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.BladeTwist = std::clamp(v, 0.0f, Components::kMaxTerrainGrassBladeTwist);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How far a leaf turns about its length from root to tip: 0.25 turns its face through 90 "
            "degrees, so its width changes along its length. 0 is a flat ribbon. Each blade twists "
            "one way or the other, by this plus or minus 50%",
            {}, 0.0f, Components::kMaxTerrainGrassBladeTwist);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Blade Taper Start", grass->BladeTaperStart, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.BladeTaperStart = std::clamp(v, 0.0f, Components::kMaxTerrainGrassBladeTaperStart);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "The height fraction where the leaf stops being parallel-sided and narrows to its "
            "point. 0 tapers from the root",
            {}, 0.0f, Components::kMaxTerrainGrassBladeTaperStart);

        FloatField* tuftFan = AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Tuft Fan (deg)", Mathematics::ToDegrees(grass->TuftFan), w, e, n,
            ctx.Undo, "Change Tuft Fan",
            [](Components::TerrainGrass& u, float v) {
                u.TuftFan = std::clamp(Mathematics::ToRadians(v), 0.0f, Components::kMaxTerrainGrassTuftFan);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            Mathematics::ToDegrees(grass->TuftFan),
            "How far a blade leans away from the center of its tuft, in degrees for each Clump Size "
            "of distance from it, so a tuft opens like a fan with its outer blades lowest. 0 leaves "
            "no fan. Needs Clump Size above 0",
            {}, 0.0f, Mathematics::ToDegrees(Components::kMaxTerrainGrassTuftFan));
        tuftFan->SetFixedDecimalPlaces(1);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Clump Size", grass->ClumpSize, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.ClumpSize = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Edge of a tuft in meters, on a coarse lattice whose blades share a height, a facing "
            "and a color. 0 or less turns clumping off and restores the plain field", {}, 0.0f, 8.0f);

        AddGrassColorRow(ctx, grassSection, "Tip Color",
            "The color at the tip of each blade, and so the main color of the field. A blade's own "
            "color is a gradient from Root Color at the root to this at the tip, over the full blade",
            1, "Tip",
            // An Auto root follows the tip, so its swatch is redrawn with it.
            ctx.RequestInspectorRefresh);

        AddGrassRootColorRow(ctx, grassSection);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Hue Variation", grass->HueVariation, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.HueVariation = Math::Clamp01(v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How many different greens the field is: hue spread between whole tufts, where 1 is a "
            "30-degree swing either way, with blades inside a tuft breaking up against each other "
            "at a fixed share of the same amount. Reach for it when a field reads as one color "
            "lit unevenly rather than as many plants. It costs almost no brightness, so its only "
            "ceiling is how much spread still reads as ONE plant: far enough up, neighboring "
            "blades read as two species mixed rather than one sward", {}, 0.0f, 1.0f);

        AddGrassRootFadeRow(grassSection, ctx, *grass);

        InspectorUI::AddInfoCard(grassSection, "Wind Volumes set the direction, speed and gusts. Without one, the air is still.");
        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Wind Strength", grass->WindStrength, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.WindStrength = std::max(0.0f, v); },
            "How much grass bends and flutters in global wind. Set the wind on a Wind Volume. "
            "Local drafts move the grass even when this is 0.",
            {}, 0.0f, 5.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            grassSection, "Canopy Shade", grass->CanopyShade, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.CanopyShade = std::clamp(v, 0.0f, TerrainGrass::kMaxGrassCanopyShade);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How much light the grass keeps from its own lower blades and the ground under it, sun and "
            "sky alike. 1 is the physical amount for this density, width and height: the ground under "
            "the grass is darker than open ground and the lit tips are the brightest part of the field. "
            "0 lights the ground under the grass as open ground, for a bright lawn",
            {}, 0.0f, TerrainGrass::kMaxGrassCanopyShade);

        AddGrassDarkenGroundRow(grassSection, *grass, w, e, n);
        AddGrassColorRow(ctx, grassSection, "Soil Color",
            "The color Darken Ground mixes the ground under the field toward",
            3, "Soil", {});

        // Strength and colour in ONE row: the tint is meaningless without the term it tints, and
        // two rows for one effect is exactly the surface this pass exists to shrink.
        if (FloatField* backlight = AddComponentFloatRowWithDrag<Components::TerrainGrass>(
                grassSection, "Backlight", grass->Translucency, w, e, n,
                [](Components::TerrainGrass& u, float v) {
                    u.Translucency = std::clamp(v, 0.0f, Components::kMaxTerrainGrassTranslucency);
                    TerrainGrass::ReconcileTerrainGrassPreset(u);
                },
                "Light through the leaf, and its color. A blade turned away from the sun is lit "
                "through the leaf, and under the sky this light also brightens the tips: at 1 a tip "
                "is twice as bright as its color and can look pale. The thick root lets no light "
                "through. 0 is an opaque blade.",
                {}, 0.0f, Components::kMaxTerrainGrassTranslucency))
        {
            // The class is what makes it one row: a field container lays its float field out
            // full-width, so a swatch appended after it wraps onto a second line and the "one row"
            // silently becomes two. The stylesheet answers this class (inspector.css).
            if (UIElement* field = backlight->GetParent())
            {
                field->AddClass("inspector-grass-value-and-swatch");
                AddGrassColorSwatch(ctx, field, 2, "Color");
            }
        }

        // ADVANCED: legitimate controls that are not look dials — quality/perf budgets, placement
        // plumbing, seeds, the measured shading pair, and the stylisation escape hatches.
        UIElement* advanced = AddSection(ctx.Parent, "TerrainGrass", "Advanced", false);

        {
            static const std::vector<Dropdown::Option> kGrassRenderModeOptions = {
                {"0", "Dither"},
                {"1", "Blend"},
            };
            const int selectedIdx =
                (grass->RenderMode == Components::TerrainGrassRenderMode::Blend) ? 1 : 0;
            const std::string modeTooltip =
                Editor::TerrainGrassVocabulary::RenderModeTooltip(needsAlpha);
            auto* modeDD = InspectorUI::AddDropdownRow(advanced, "Render Mode", kGrassRenderModeOptions,
                selectedIdx, modeTooltip.c_str());
            modeDD->SetOnValueChanged([w, e, n](const std::string& value) {
                auto* comp = w->GetComponent<Components::TerrainGrass>(e);
                const std::optional<int64_t> mode = ParseInt(value);
                if (!comp || !mode)
                    return;
                Components::TerrainGrass updated = *comp;
                updated.RenderMode = *mode == 1
                    ? Components::TerrainGrassRenderMode::Blend
                    : Components::TerrainGrassRenderMode::Dither;
                Editor::CommitComponentUpdate(w, e, n, updated);
            });
        }

        // The draw mode outranks the authored one when no active terrain carries alpha, so the
        // dropdown above can be selected and still not describe what draws.
        if (const std::string inactive =
                Editor::TerrainGrassVocabulary::RenderModeInactiveNote(needsAlpha);
            !inactive.empty())
            InspectorUI::AddInfoCard(advanced, inactive);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Density Falloff", grass->DensityFalloff, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.DensityFalloff = std::max(0.0f, v); },
            "Falloff exponent: 1 is linear to Range, higher spends more of the budget near the camera",
            {}, 0.0f, 6.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Far Thinning", grass->FarThinning, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.FarThinning = Math::Clamp01(v); },
            "Where far blades are thinner than a pixel, the grass draws fewer, wider blades. 1 saves "
            "the most frame time; 0 draws every blade. Lower it if the far grass looks thin or washed "
            "out. With several grass terrains in the scene, the lowest value applies to all.",
            {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Placement Seed", grass->PlacementSeed, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.PlacementSeed = v; },
            "Hashed per cell and slot, so the same seed reproduces the same blades");

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Clump Height Variance", grass->ClumpHeightVariance, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.ClumpHeightVariance = Math::Clamp01(v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How far a clump's height departs from Blade Height, plus or minus this fraction. "
            "0 makes every clump the same height as every other", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Clump Alignment", grass->ClumpAlignment, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.ClumpAlignment = Math::Clamp01(v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How far each blade's yaw is pulled toward its clump's common facing: 0 leaves every "
            "blade independent, 1 makes a whole tuft face one way", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Clump Taper", grass->ClumpTaper, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.ClumpTaper = Math::Clamp01(v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How much shorter a tuft's outer blades are than its center blades: 0 keeps every "
            "blade of a tuft at the tuft's height, 1 shrinks the edge blades to nothing. Blades "
            "never move, so the ground is covered at the full density whatever this is",
            {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Blade Segments", static_cast<float>(grass->BladeSegments), w, e, n,
            [](Components::TerrainGrass& u, float v) {
                const int rounded = static_cast<int>(std::lround(v));
                u.BladeSegments = static_cast<uint32>(std::clamp(
                    rounded,
                    static_cast<int>(Components::kMinTerrainGrassBladeSegments),
                    static_cast<int>(Components::kMaxTerrainGrassBladeSegments)));
            },
            "Height subdivisions per grass blade", {},
            static_cast<float>(Components::kMinTerrainGrassBladeSegments),
            static_cast<float>(Components::kMaxTerrainGrassBladeSegments));

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Random Scale", grass->RandomScale, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.RandomScale = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Per-blade random scale amount", {}, 0.0f, 2.0f);

        {
            static const std::vector<Dropdown::Option> kGrassLayerOptions = []
            {
                std::vector<Dropdown::Option> options;
                options.reserve(TerrainLayers::kCount);
                for (uint32_t i = 0; i < TerrainLayers::kCount; ++i)
                {
                    const std::string index = std::to_string(i);
                    options.push_back({index, "Layer " + index + " (" + TerrainLayers::kNames[i] + ")", {}});
                }
                return options;
            }();
            int selectedIdx = std::clamp(static_cast<int>(grass->LayerIndex), 0,
                                         static_cast<int>(TerrainLayers::kCount) - 1);
            auto* grassLayerDD = InspectorUI::AddDropdownRow(advanced, "Layer", kGrassLayerOptions, selectedIdx,
                "Terrain material layer used to spawn procedural grass");
            grassLayerDD->SetOnValueChanged([w, e, n](const std::string& value) {
                auto* comp = w->GetComponent<Components::TerrainGrass>(e);
                const std::optional<int64_t> layer = ParseInt(value);
                if (!comp || !layer) return;
                Components::TerrainGrass updated = *comp;
                updated.LayerIndex = static_cast<uint32>(
                    std::clamp<int64_t>(*layer, 0, static_cast<int64_t>(TerrainLayers::kCount) - 1));
                Editor::CommitComponentUpdate(w, e, n, updated);
            });
        }

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Mask Threshold", grass->MaskThreshold, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.MaskThreshold = Math::Clamp01(v); },
            "Minimum grass texture mask weight", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Resting Lean", grass->WindRestingLean, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.WindRestingLean = v;
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Baseline lean before gusts are applied", {}, -1.0f, 1.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Flutter Amount", grass->WindFlutterAmount, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.WindFlutterAmount = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Small high-frequency blade flutter amount", {}, 0.0f, 2.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Flutter Speed", grass->WindFlutterSpeed, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.WindFlutterSpeed = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Small high-frequency blade flutter speed", {}, 0.0f, 12.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Brightness", grass->Brightness, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.Brightness = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Flat trim on the canopy albedo. The front door for a field that reads too dark is Tip "
            "Color; this is for matching a ground palette, and above 1 it pushes albedo out of the "
            "physical range the contact is calibrated in", {}, 0.0f, 3.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Random Brightness", grass->RandomBrightness, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.RandomBrightness = std::max(0.0f, v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "Per-blade random brightness amount", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            advanced, "Grounding Strength", grass->GroundingStrength, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.GroundingStrength = Math::Clamp01(v);
                TerrainGrass::ReconcileTerrainGrassPreset(u);
            },
            "How much the blade reads as growing out of its ground: the blend of its base into the "
            "ground color, and the light and dark waves that gusts send across the field. It does "
            "not change cast shadows. Below 1, with Root Color on Auto, the lower blade shows less "
            "of the ground's color and more of a darker shade of the leaf; both end at Ground Tint "
            "Height, and above it the blade is the leaf color at any strength. At 0 a blade takes none of its "
            "ground's color; use 0 for a stylized field",
            {}, 0.0f, 1.0f);

        AddGrassHeightRow(advanced, ctx, *grass, "Light Blend Height", "LightBlendHeight",
            &Components::TerrainGrass::LightBlendHeight, Components::kMinTerrainGrassLightBlendHeight);

        AddGrassHeightRow(advanced, ctx, *grass, "Ground Tint Height", "GroundTintHeight",
            &Components::TerrainGrass::GroundTintHeight, Components::kMinTerrainGrassGroundTintHeight);
        // The Root Color row and the Splat Root Color toggle rebuild the inspector, so the note
        // follows them.
        if (const std::string inactive = Editor::TerrainGrassVocabulary::GroundTintHeightInactiveNote(
                grass->RootColor == Components::kTerrainGrassAutoRootColor, grass->UseSplatRootColor);
            !inactive.empty())
            InspectorUI::AddInfoCard(advanced, inactive);

        // The Root Color row names where an automatic root comes from, so the inspector rebuilds.
        AddToggleRow(advanced, "Splat Root Color", grass->UseSplatRootColor,
            [w, e, n, requestRefresh = ctx.RequestInspectorRefresh](bool v)
            {
                Components::TerrainGrass updated = *w->GetComponent<Components::TerrainGrass>(e);
                updated.UseSplatRootColor = v;
                Editor::CommitComponentUpdate(w, e, n, updated);
                if (requestRefresh)
                    requestRefresh();
            },
            "On: the base of each blade takes the color of the ground under it. Off: the base takes "
            "Root Color, for a field that does not take its ground's color");

        UIElement* texture = AddSection(ctx.Parent, "TerrainGrass", "Texture");

        AddToggleRow(texture, "Texture Grass", grass->TextureGrass,
            [w, e, n, requestRefresh = ctx.RequestInspectorRefresh](bool v)
            {
                Components::TerrainGrass updated = *w->GetComponent<Components::TerrainGrass>(e);
                updated.TextureGrass = v;
                Editor::CommitComponentUpdate(w, e, n, updated);
                // Geometric blades sample no texture, so this toggle decides whether the alpha
                // controls below mean anything at all.
                if (requestRefresh)
                    requestRefresh();
            },
            "Use the texture card mesh path instead of raw procedural blades");

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            texture, "Cards / m²", grass->TextureCardsPerSquareMeter, w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.TextureCardsPerSquareMeter =
                    std::clamp(v, 0.0f, TerrainGrass::kGrassMaxBladesPerSquareMeter);
            },
            "Texture card count per square meter at the camera", {}, 0.0f, 16.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            texture, "Texture Size", grass->TextureSize, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.TextureSize = std::max(0.0f, v); },
            "Texture card square size in world units", {}, 0.0f, 10.0f);

        AddGrassTextureField(texture, "Albedo", grass, w, e, n, ctx.Thumbnails,
            grass->AlbedoTextureAssetGuid.ToGuid(),
            [](Components::TerrainGrass& u, const GUID& guid)
            {
                u.AlbedoTextureAssetGuid.Set(guid);
            },
            "Optional color or color atlas texture multiplied with grass colors. Binding one "
            "whose alpha is not provably opaque is what makes the Alpha Cutoff row appear.",
            ctx.RequestInspectorRefresh);

        AddGrassTextureField(texture, "Alpha", grass, w, e, n, ctx.Thumbnails,
            grass->AlphaTextureAssetGuid.ToGuid(),
            [](Components::TerrainGrass& u, const GUID& guid)
            {
                u.AlphaTextureAssetGuid.Set(guid);
            },
            "Optional separate alpha atlas used to cut out grass clumps. Binding one always "
            "makes the Alpha Cutoff row appear: it is sampled through red, so its content "
            "cannot be probed the way an albedo's alpha channel can.",
            ctx.RequestInspectorRefresh);

        AddGrassTextureField(texture, "Normal", grass, w, e, n, ctx.Thumbnails,
            grass->NormalTextureAssetGuid.ToGuid(),
            [](Components::TerrainGrass& u, const GUID& guid)
            {
                u.NormalTextureAssetGuid.Set(guid);
            },
            "Optional grass normal map or normal atlas",
            // Gates no row: a normal map has no bearing on whether alpha is live.
            {});

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            texture, "Atlas Columns", static_cast<float>(grass->AtlasColumns), w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.AtlasColumns = static_cast<uint32>(std::clamp(static_cast<int>(std::lround(v)), 1, 16));
                u.AtlasTileCount = std::clamp(u.AtlasTileCount, 1u, std::max(1u, u.AtlasColumns * u.AtlasRows));
            },
            "Number of atlas columns", {}, 1.0f, 16.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            texture, "Atlas Rows", static_cast<float>(grass->AtlasRows), w, e, n,
            [](Components::TerrainGrass& u, float v) {
                u.AtlasRows = static_cast<uint32>(std::clamp(static_cast<int>(std::lround(v)), 1, 16));
                u.AtlasTileCount = std::clamp(u.AtlasTileCount, 1u, std::max(1u, u.AtlasColumns * u.AtlasRows));
            },
            "Number of atlas rows", {}, 1.0f, 16.0f);

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            texture, "Atlas Tiles", static_cast<float>(grass->AtlasTileCount), w, e, n,
            [](Components::TerrainGrass& u, float v) {
                const uint32 maxTiles = std::max(1u, u.AtlasColumns * u.AtlasRows);
                u.AtlasTileCount = static_cast<uint32>(std::clamp(static_cast<int>(std::lround(v)), 1, static_cast<int>(maxTiles)));
            },
            "Number of atlas cells to randomly choose from", {}, 1.0f, 256.0f);

        // Alpha Cutoff resolves nothing unless a bound blade texture actually carries soft alpha,
        // so it appears exactly when it can change a pixel. The same predicate drives the draw
        // mode, which is what keeps the control's presence and its effect in step: a texture whose
        // alpha probes uniformly opaque leaves the whole alpha path inert, and the row with it.
        if (needsAlpha)
        {
            AddComponentFloatRowWithDrag<Components::TerrainGrass>(
                texture, "Alpha Cutoff", grass->AlphaCutoff, w, e, n,
                [](Components::TerrainGrass& u, float v) { u.AlphaCutoff = Math::Clamp01(v); },
                "Cutout threshold for albedo alpha or separate alpha texture. Shown only while a "
                "bound texture has alpha that could not be proven uniformly opaque — a bound "
                "alpha map always counts, and an albedo is judged by content only for some KTX2 "
                "(RGBA8 and UASTC; BC and ETC1S are refused rather than guessed at); "
                "PNG and TGA are judged on whether they carry an alpha channel at all.",
                {}, 0.0f, 1.0f);
        }

        AddComponentFloatRowWithDrag<Components::TerrainGrass>(
            texture, "Normal Strength", grass->NormalStrength, w, e, n,
            [](Components::TerrainGrass& u, float v) { u.NormalStrength = std::max(0.0f, v); },
            "Blend strength for the optional grass normal map", {}, 0.0f, 2.0f);
    };

    InspectorRegistry::Get().RegisterComponentInspector<Components::TerrainGrass>(std::move(grassFn));

    Editor::EditorComponentTraits traits;
    traits.EnableToggleTooltip = "Switch this component on or off. Off places no grass on this terrain, so it "
                                 "costs no placement and no draw.";
    Editor::EditorComponentTraitsRegistry::Get().Register(
        ECS::GetComponentTypeId<Components::TerrainGrass>(), std::move(traits));

    // The marker has no setting. The notice that a new terrain shows tells the user what it does.
    Editor::EditorComponentTraits placeholderTraits;
    placeholderTraits.HideInInspector = true;
    Editor::EditorComponentTraitsRegistry::Get().Register(
        ECS::GetComponentTypeId<Components::TemplateGroundPlaceholder>(), std::move(placeholderTraits));
}

} // namespace GameEngine
