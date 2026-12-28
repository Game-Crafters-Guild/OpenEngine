#include "Terrain/TerrainBrush/TerrainBrushBar.h"

#include "Editor/Entities/EntityDuplicate.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "UI/ControlLayoutLoader.h"

#include "Logger/Logger.h"
#include "Platform/KeyStroke.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/UIEvents.h"
#include "UI/Utf8Helpers.h"

#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "Types/StringId.h"
#include "Types/StringUtils.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string_view>

namespace GameEngine::Editor
{

namespace
{

using SceneTools::TerrainBrushMode;
using SceneTools::TerrainBrushSettings;
using SceneTools::TerrainStrokeSurface;

constexpr const char* kLayoutAssetPath = "UI/controls/TerrainBrushBar/TerrainBrushBar.uxml";
constexpr const char* kStyleAssetPath = "UI/controls/TerrainBrushBar/TerrainBrushBar.css";
constexpr const char* kHiddenClass = "hidden";
constexpr StringId kHiddenClassId = "hidden"_sid;
// The plate's look while it shows the state line alone: a quiet label, not a control.
constexpr const char* kStatePlateClass = "terrain-brush-bar-state-only";
constexpr const char* kSelectedModeClass = "segmented-button-selected";
// The target list in the bar's narrowest form (BarForm::NarrowTarget).
constexpr const char* kNarrowTargetClass = "terrain-brush-bar-target-narrow";
constexpr const char* kMinusGlyph = "-";
constexpr const char* kPlusGlyph = "+";

constexpr std::string_view kRaiseId = "terrain-brush-raise";
constexpr std::string_view kLowerId = "terrain-brush-lower";
constexpr std::string_view kPaintId = "terrain-brush-paint";
constexpr std::string_view kSmallerId = "terrain-brush-smaller";
constexpr std::string_view kSizeId = "terrain-brush-size";
constexpr std::string_view kLargerId = "terrain-brush-larger";
constexpr std::string_view kStrengthCaptionId = "terrain-brush-strength-caption";
constexpr std::string_view kWeakerId = "terrain-brush-weaker";
constexpr std::string_view kStrengthId = "terrain-brush-strength";
constexpr std::string_view kStrengthUnitId = "terrain-brush-strength-unit";
constexpr std::string_view kStrongerId = "terrain-brush-stronger";
constexpr std::string_view kMaterialGroupId = "terrain-brush-material-group";
constexpr std::string_view kMaterialId = "terrain-brush-material";
constexpr std::string_view kTargetId = "terrain-brush-target";
constexpr std::string_view kSizeCaptionId = "terrain-brush-size-caption";
constexpr std::string_view kSizeUnitId = "terrain-brush-size-unit";
constexpr std::string_view kMaterialCaptionId = "terrain-brush-material-caption";
constexpr std::string_view kIntoCaptionId = "terrain-brush-into-caption";
constexpr std::string_view kStateId = "terrain-brush-state";
constexpr std::array<std::string_view, 19> kRequiredIds = {
    kRaiseId,       kLowerId,           kPaintId,           kSmallerId,     kSizeId,
    kLargerId,      kStrengthCaptionId, kWeakerId,          kStrengthId,    kStrengthUnitId,
    kStrongerId,    kMaterialGroupId,   kMaterialId,        kTargetId,      kSizeCaptionId,
    kSizeUnitId,    kMaterialCaptionId, kIntoCaptionId,     kStateId};

// The bar's forms, widest first: each drops one more thing its tooltips hold, then the state forms show one line.
// The target list keeps one width in each form, so the plate does not move while the ring moves.
enum class BarForm : int
{
    Full,
    NoInto,          // the word "Into"
    NoModeKeys,      // "Raise", not "Raise (1)"
    NoCaptions,      // Radius, Strength or Opacity, Material
    NarrowTarget,    // the target list's narrow width: a long name loses letters before its number
    State,           // "Paint, Dirt, 8 m, 100 %"
    StateNoSize,     // the ring shows the size
    StateNoMaterial,
    StateModeOnly,
    StateBrush,      // "Brush"
    Count,
};

bool Drops(int form, BarForm dropped)
{
    return form >= static_cast<int>(dropped);
}

// Two laid-out group centers closer than this, in pixels, are on one line of the bar.
constexpr float kRowTolerancePx = 1.0f;
// Two laid-out edges closer than this, in pixels, are one edge.
constexpr float kEdgeTolerancePx = 0.5f;

// The bar shows a Paint opacity as a percentage.
constexpr float kPercent = 100.0f;
constexpr int kStateDigits = 4;

struct ModeChoice
{
    std::string_view Id;
    const char* Name;
    char Key;
    const char* Tooltip;
};

constexpr std::array<ModeChoice, 3> kModes = {{
    {kRaiseId, "Raise", TerrainBrushSettings::kRaiseKey, "Raise the ground while you hold the brush"},
    {kLowerId, "Lower", TerrainBrushSettings::kLowerKey, "Lower the ground while you hold the brush"},
    {kPaintId, "Paint", TerrainBrushSettings::kPaintKey, "Paint the chosen material"},
}};
constexpr int kPaintModeIndex = 2;
static_assert(kModes[kPaintModeIndex].Id == kPaintId);

// Each field's tooltip starts with its caption, which a narrow form hides.
constexpr const char* kSizeTooltip = "Radius: the brush radius in meters, the radius of the ring";
constexpr const char* kSculptStrengthTooltip = "Strength: how fast the ground rises or falls at the brush center "
                                               "while you hold the brush, in meters a second";
constexpr const char* kOpacityTooltip = "Opacity: the opacity a Paint stroke paints at the brush center, in percent";
constexpr const char* kMaterialTooltip = "Material: the material a Paint stroke paints. Each material has its own "
                                         "Hand Paint.";
constexpr const char* kBrushName = "Brush";

// The target list's rows: Auto, the modifiers by row, then New, an action row that is never the value.
constexpr const char* kAutoValue = "auto";
constexpr const char* kNewValue = "new";
constexpr const char* kAutoName = "Auto";
constexpr const char* kNewPrefix = "+ ";
constexpr const char* kAutoDescription = "Uses the modifier under the brush, or makes a new one. A modifier selected "
                                         "in the Hierarchy takes priority.";
constexpr const char* kAutoTooltip = " Auto uses the modifier under the brush, or makes a new one, and a modifier "
                                     "selected in the Hierarchy takes priority.";
constexpr const char* kPickTooltip = " Pick a modifier in this list to write only that one.";
// On its own terrain, outside the area of the pinned modifier, the header follows its name with this.
constexpr const char* kOutsideAreaSuffix = " (outside its area)";
// Over another terrain the header joins the pinned modifier and its terrain with this: "Hand Sculpt on Terrain 1".
constexpr const char* kOnTerrainInfix = " on ";
// The header's state classes on its label (TerrainBrushBar.css): the pin mark, and the accent of an armed New.
constexpr const char* kPinnedHeaderClass = "terrain-brush-bar-target-pinned";
constexpr const char* kArmedHeaderClass = "terrain-brush-bar-target-armed";
// The class of the target list's popup, which caps its width (TerrainBrushBar.css).
constexpr const char* kTargetItemsClass = "terrain-brush-bar-target-items";
// A shortened name ends in this, before its number.
constexpr const char* kEllipsis = "\xE2\x80\xA6";
// A planet stroke reads the mode Raise or Lower, the radius and the strength; it reads no Paint, material or zone.
constexpr const char* kPlanetTargetName = "Planet";
constexpr const char* kPlanetTargetTooltip = "Into: your next stroke raises or lowers the planet surface.";
constexpr const char* kSubsceneTargetName = "Nothing here";
constexpr const char* kSubsceneTargetTooltip = "Into: nothing. This terrain is part of another scene, and a save of "
                                               "the open scene does not keep a stroke here. Press the ground to see "
                                               "which scene to open.";
// A planet's materials come from its default rules by height, slope and latitude (docs/terrain/surface-rules.mdx).
constexpr const char* kPlanetPaintTooltip = "The brush cannot paint a planet. A planet's materials follow its height "
                                            "and slope: Raise or Lower the ground to change where they show.";

std::string KeyText(char key)
{
    return FormatShortcutBinding(key, 0);
}

// The parts of the brush's state as the bar names them: its labels, the state forms and their tooltip read them.
struct BrushState
{
    std::string Mode;                 // "Paint"
    std::string Material;             // "Dirt" in Paint, empty in Raise and Lower
    std::string Size;                 // "8 m"
    std::string Strength;             // "6 m/s", or "100 %" in Paint
    const char* StrengthCaption = ""; // "Strength", or "Opacity" in Paint
    const char* StrengthWord = "";    // "strength", or "opacity" in Paint
    const char* StrengthUnit = "";    // "m/s", or "%" in Paint
};

constexpr const char* kSizeUnit = "m";
// The word for the brush size, as the bar's Radius caption names it.
constexpr const char* kRadiusWord = "radius";

BrushState DescribeState(const TerrainBrushSettings& settings, std::string_view material)
{
    const bool sculpt = settings.IsSculpt();
    BrushState state;
    state.Mode = kModes[static_cast<size_t>(settings.GetMode())].Name;
    state.Material = sculpt ? std::string() : std::string(material);
    state.StrengthCaption = sculpt ? "Strength" : "Opacity";
    state.StrengthWord = sculpt ? "strength" : "opacity";
    state.StrengthUnit = sculpt ? "m/s" : "%";
    state.Size = FormatFloat(settings.GetRadius(), kStateDigits) + " " + kSizeUnit;
    const float strength = sculpt ? settings.GetStrength() : settings.GetStrength() * kPercent;
    state.Strength = FormatFloat(strength, kStateDigits) + " " + state.StrengthUnit;
    return state;
}

// The state form's text: the parts `form` keeps, joined; "Brush" alone in the narrowest form.
std::string StateText(const BrushState& state, int form)
{
    if (Drops(form, BarForm::StateBrush))
        return kBrushName;
    std::vector<std::string_view> parts{state.Mode};
    if (!state.Material.empty() && !Drops(form, BarForm::StateNoMaterial))
        parts.push_back(state.Material);
    if (!Drops(form, BarForm::StateNoSize))
        parts.push_back(state.Size);
    if (!Drops(form, BarForm::StateModeOnly))
        parts.push_back(state.Strength);
    return Join(parts, ", ");
}

// "The [ and ] keys set the radius.": one sentence a key pair, so a key that reads as a dash starts no list.
std::string KeysSentence(std::string_view keys, std::string_view what)
{
    return "The " + std::string(keys) + " keys set the " + std::string(what) + ".";
}

// The state's tooltip: every part with its word, the sentence that says how to get the bar back, and the keys.
std::string StateTooltip(const BrushState& state)
{
    std::vector<std::string> parts{state.Mode};
    if (!state.Material.empty())
        parts.push_back(state.Material);
    parts.push_back(std::string(kRadiusWord) + " " + state.Size);
    parts.push_back(std::string(state.StrengthWord) + " " + state.Strength);
    const std::string modeKeys = KeyText(TerrainBrushSettings::kRaiseKey) + ", " +
                                 KeyText(TerrainBrushSettings::kLowerKey) + " and " +
                                 KeyText(TerrainBrushSettings::kPaintKey);
    const std::string radiusKeys =
        KeyText(TerrainBrushSettings::kSmallerKey) + " and " + KeyText(TerrainBrushSettings::kLargerKey);
    const std::string strengthKeys =
        KeyText(TerrainBrushSettings::kWeakerKey) + " and " + KeyText(TerrainBrushSettings::kStrongerKey);
    return "Terrain Brush: " + Join(parts, ", ") + ". Widen the Scene View to show the brush bar. " +
           KeysSentence(modeKeys, "mode") + " " + KeysSentence(radiusKeys, kRadiusWord) + " " +
           KeysSentence(strengthKeys, state.StrengthWord);
}

// How many parts of the state `form` keeps: every part in the bar's forms and the whole state line; one fewer for
// each part a narrower state line drops. A state with a material has four parts, one without has three.
int StateParts(bool hasMaterial, int form)
{
    if (Drops(form, BarForm::StateBrush))
        return 0;
    const int all = hasMaterial ? 4 : 3;
    if (Drops(form, BarForm::StateModeOnly))
        return 1;
    if (Drops(form, BarForm::StateNoMaterial))
        return 2;
    if (Drops(form, BarForm::StateNoSize))
        return all - 1;
    return all;
}

// "Raise (1)": a mode button's name with the key that selects the same mode.
std::string WithKey(std::string_view text, char key)
{
    return std::string(text) + " (" + KeyText(key) + ")";
}

// "Larger radius. Key: ]": a tooltip that names the key that does the same thing as its control.
std::string TooltipWithKey(std::string_view text, char key)
{
    return std::string(text) + ". Key: " + KeyText(key);
}

std::string ModeTooltip(const ModeChoice& mode)
{
    return TooltipWithKey(mode.Tooltip, mode.Key);
}

Button* BindStepButton(UIElement& root, std::string_view id, const char* glyph)
{
    auto* button = dynamic_cast<Button*>(root.FindById(HashStringId(id)));
    if (button)
        button->SetText(glyph);
    return button;
}

// Shows or hides `element` by the bar's hidden class.
void SetShown(UIElement* element, bool shown)
{
    if (shown)
        element->RemoveClass(kHiddenClass);
    else
        element->AddClass(kHiddenClass);
}

} // namespace

TerrainBrushBar::TerrainBrushBar()
{
    AddClass(kHiddenClass);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    std::unique_ptr<UIElement> body = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!body)
        return;

    for (int index = 0; index < static_cast<int>(kModes.size()); ++index)
    {
        auto* button = dynamic_cast<Button*>(body->FindById(HashStringId(kModes[index].Id)));
        if (!button)
            continue;
        button->SetOnClick([this, index](UIEvent&) { SelectMode(index); });
        m_ModeButtons.push_back(button);
    }

    m_Smaller = BindStepButton(*body, kSmallerId, kMinusGlyph);
    m_Larger = BindStepButton(*body, kLargerId, kPlusGlyph);
    m_Weaker = BindStepButton(*body, kWeakerId, kMinusGlyph);
    m_Stronger = BindStepButton(*body, kStrongerId, kPlusGlyph);
    m_Size = dynamic_cast<FloatField*>(body->FindById(HashStringId(kSizeId)));
    m_StrengthCaption = dynamic_cast<Label*>(body->FindById(HashStringId(kStrengthCaptionId)));
    m_Strength = dynamic_cast<FloatField*>(body->FindById(HashStringId(kStrengthId)));
    m_StrengthUnit = dynamic_cast<Label*>(body->FindById(HashStringId(kStrengthUnitId)));
    m_MaterialGroup = body->FindById(HashStringId(kMaterialGroupId));
    m_Material = dynamic_cast<Dropdown*>(body->FindById(HashStringId(kMaterialId)));
    m_Target = dynamic_cast<Dropdown*>(body->FindById(HashStringId(kTargetId)));
    m_IntoCaption = dynamic_cast<Label*>(body->FindById(HashStringId(kIntoCaptionId)));
    m_State = dynamic_cast<Label*>(body->FindById(HashStringId(kStateId)));
    m_Captions = {dynamic_cast<Label*>(body->FindById(HashStringId(kSizeCaptionId))), m_StrengthCaption,
                  dynamic_cast<Label*>(body->FindById(HashStringId(kMaterialCaptionId)))};
    auto* sizeUnit = dynamic_cast<Label*>(body->FindById(HashStringId(kSizeUnitId)));
    const bool hasDroppedLabels = m_Captions[0] && m_Captions[2] && sizeUnit && m_IntoCaption && m_State;
    if (m_ModeButtons.size() != kModes.size() || !m_Smaller || !m_Larger || !m_Weaker || !m_Stronger || !m_Size ||
        !m_StrengthCaption || !m_Strength || !m_StrengthUnit || !m_MaterialGroup || !m_Material || !m_Target ||
        !hasDroppedLabels)
    {
        Logger::Log::Error("TerrainBrushBar: {} needs Buttons, FloatFields, Labels and Dropdowns with the ids "
                           "TerrainBrushBar.cpp reads.",
                           kLayoutAssetPath);
        return;
    }

    m_Smaller->SetOnClick([this](UIEvent&) { StepRadius(-1); });
    m_Larger->SetOnClick([this](UIEvent&) { StepRadius(1); });
    m_Weaker->SetOnClick([this](UIEvent&) { StepStrength(-1); });
    m_Stronger->SetOnClick([this](UIEvent&) { StepStrength(1); });
    m_Size->SetTooltip(kSizeTooltip);
    m_Size->SetValueRange(TerrainBrushSettings::kMinRadius, TerrainBrushSettings::kMaxRadius);
    m_Size->SetOnValueChanged([this](const float& meters) { CommitRadius(meters); });
    m_Strength->SetOnValueChanged([this](const float& shown) { CommitStrength(shown); });
    sizeUnit->SetText(kSizeUnit);
    m_Material->SetTooltip(kMaterialTooltip);
    m_Material->SetOnValueChanged([this](const std::string& value) { ChooseMaterial(value); });
    // The popup is as wide as the header and at least the width its class sets: a long name and the Auto row's
    // line wrap inside it, so a modifier's number stays in view and the popup stays in a narrow Scene View.
    m_Target->GetItemsContainer()->AddClass(kTargetItemsClass);
    m_Target->SetOnValueChanged([this](const std::string&) { ChooseTarget(); });
    m_Target->SetOnAction([this](const std::string& value) { RequestNewModifier(value); });
    m_Plate = body.get();
    ShowKeys();
    m_KeyboardLayoutChanged = Platform::KeyboardLayoutChanged().Subscribe([this] { ShowKeys(); });
    ShowModeNames();
    AddChild(std::move(body));
}

void TerrainBrushBar::Bind(SceneTools::TerrainBrushSettings* settings)
{
    if (settings == m_Settings)
        return;
    m_Settings = settings;
    m_ShownMode = -1;
    m_ShownSurface = -1;
    m_ShownTargetValid = false;
    m_StateInputs = {};
    ++m_ContentVersion;
    if (m_Settings)
        RemoveClass(kHiddenClass);
    else
        AddClass(kHiddenClass);
}

void TerrainBrushBar::Refresh(TerrainStrokeSurface surface, ECS::EntityHandle target, std::string_view targetName,
                              std::string_view materialName)
{
    if (!m_Settings || !m_Size)
        return;
    ShowMode();
    if (m_Size->GetValue() != m_Settings->GetRadius())
        m_Size->SetValueWithoutNotify(m_Settings->GetRadius());
    ShowStrength();
    const int paintLayer = static_cast<int>(m_Settings->GetPaintLayer());
    if (m_Material->GetSelectedIndex() != paintLayer && !m_Material->IsMenuOpen())
        m_Material->SetSelectedIndexWithoutNotify(paintLayer);
    ShowSurface(surface);
    ShowTarget(surface, target, targetName, materialName);
    // The row follows the target unless the user is choosing one.
    if (m_Target->GetSelectedIndex() != m_TargetRow && !m_Target->IsMenuOpen())
        m_Target->SetSelectedIndexWithoutNotify(m_TargetRow);
    if (m_Target->GetLayoutWidth() != m_HeaderFitWidth ||
        UI::Layout::HorizontalInsetPx(*m_Target->GetHeaderLabel()) != m_HeaderFitInset)
        FitHeader();
    ShowState();
}

void TerrainBrushBar::SetMaterials(const std::vector<Dropdown::Option>& options)
{
    if (m_Material && m_Settings)
        m_Material->SetOptions(options, static_cast<int>(m_Settings->GetPaintLayer()));
}

void TerrainBrushBar::SetModifiers(std::span<const Modifier> modifiers, ECS::EntityHandleRun run)
{
    if (run == m_ModifierRun &&
        std::equal(modifiers.begin(), modifiers.end(), m_Modifiers.begin(), m_Modifiers.end()))
        return;
    m_ModifierRun = run;
    m_Modifiers.assign(modifiers.begin(), modifiers.end());
    m_TargetRowsValid = false;
    m_ShownTargetValid = false;
}

void TerrainBrushBar::ShowKeys()
{
    for (size_t index = 0; index < kModes.size(); ++index)
        m_ModeButtons[index]->SetTooltip(ModeTooltip(kModes[index]));
    m_Smaller->SetTooltip(TooltipWithKey("Smaller radius", TerrainBrushSettings::kSmallerKey));
    m_Larger->SetTooltip(TooltipWithKey("Larger radius", TerrainBrushSettings::kLargerKey));
    m_ShownMode = -1;
    m_ShownSurface = -1;
    m_StateInputs = {};
}

void TerrainBrushBar::ShowMode()
{
    const int mode = static_cast<int>(m_Settings->GetMode());
    if (mode == m_ShownMode)
        return;
    m_ShownMode = mode;
    ++m_ContentVersion;
    for (int index = 0; index < static_cast<int>(m_ModeButtons.size()); ++index)
    {
        if (index == mode)
            m_ModeButtons[index]->AddClass(kSelectedModeClass);
        else
            m_ModeButtons[index]->RemoveClass(kSelectedModeClass);
    }
    const BrushState state = DescribeState(*m_Settings, m_ShownMaterial);
    m_StrengthCaption->SetText(state.StrengthCaption);
    m_StrengthUnit->SetText(state.StrengthUnit);
    SetShown(m_MaterialGroup, !m_Settings->IsSculpt() && !Drops(m_Form, BarForm::State));
    if (m_Settings->IsSculpt())
    {
        m_Strength->SetTooltip(kSculptStrengthTooltip);
        m_Strength->SetValueRange(TerrainBrushSettings::kMinSculptStrength, TerrainBrushSettings::kMaxSculptStrength);
        m_Weaker->SetTooltip(TooltipWithKey("Weaker", TerrainBrushSettings::kWeakerKey));
        m_Stronger->SetTooltip(TooltipWithKey("Stronger", TerrainBrushSettings::kStrongerKey));
    }
    else
    {
        m_Strength->SetTooltip(kOpacityTooltip);
        m_Strength->SetValueRange(TerrainBrushSettings::kMinPaintOpacity * kPercent,
                                  TerrainBrushSettings::kMaxPaintOpacity * kPercent);
        m_Weaker->SetTooltip(TooltipWithKey("Lower opacity", TerrainBrushSettings::kWeakerKey));
        m_Stronger->SetTooltip(TooltipWithKey("Higher opacity", TerrainBrushSettings::kStrongerKey));
    }
    m_ShownTargetValid = false;
}

void TerrainBrushBar::ShowStrength()
{
    const float shown = m_Settings->IsSculpt() ? m_Settings->GetStrength() : m_Settings->GetStrength() * kPercent;
    if (m_Strength->GetValue() != shown)
        m_Strength->SetValueWithoutNotify(shown);
}

void TerrainBrushBar::ShowState()
{
    // The state line follows every change of the brush. A change of its text can change its width, so the host
    // judges it again. Nothing is built while the inputs of the line are as they were.
    const StateInputs inputs{static_cast<int>(m_Settings->GetMode()), m_Settings->GetRadius(),
                             m_Settings->GetStrength(), std::max(m_Form, static_cast<int>(BarForm::State))};
    if (inputs == m_StateInputs && m_StateMaterial == m_ShownMaterial)
        return;
    m_StateInputs = inputs;
    m_StateMaterial = m_ShownMaterial;
    const BrushState state = DescribeState(*m_Settings, m_ShownMaterial);
    m_State->SetText(StateText(state, inputs.Form));
    m_State->SetTooltip(StateTooltip(state));
    if (Drops(m_Form, BarForm::State))
        ++m_ContentVersion;
}

void TerrainBrushBar::ShowSurface(TerrainStrokeSurface surface)
{
    const int shown = static_cast<int>(surface);
    if (shown == m_ShownSurface)
        return;
    const bool planet = SceneTools::IsPlanetSurface(surface);
    const bool changesContent = planet || m_ShownSurface < 0
        || SceneTools::IsPlanetSurface(static_cast<TerrainStrokeSurface>(m_ShownSurface));
    m_ShownSurface = shown;
    m_ShownTargetValid = false;
    // Between a hand zone and a subscene's flat terrain only the header's text changes, and each form gives the list
    // one width. On a planet the list is as wide as its text.
    if (!changesContent)
        return;
    ++m_ContentVersion;
    Button* paint = m_ModeButtons[kPaintModeIndex];
    paint->SetEnabled(!planet);
    paint->SetTooltip(planet ? std::string(kPlanetPaintTooltip) : ModeTooltip(kModes[kPaintModeIndex]));
    m_Material->SetEnabled(!planet);
    m_Material->SetTooltip(planet ? kPlanetPaintTooltip : kMaterialTooltip);
}

void TerrainBrushBar::ShowTarget(TerrainStrokeSurface surface, ECS::EntityHandle target, std::string_view targetName,
                                 std::string_view materialName)
{
    const bool pending = m_Settings->IsNewZoneRequested();
    const ECS::EntityHandle pinned = m_Settings->GetPinnedZone(m_ModifierRun);
    const bool changed = target != m_ShownTargetZone || targetName != m_ShownTarget ||
                         materialName != m_ShownMaterial || pending != m_ShownPending || pinned != m_ShownPin;
    if (m_ShownTargetValid && !changed)
        return;
    // Each form gives the list one width, so a new target changes no form: the content version stays.
    m_ShownTargetZone = target;
    m_ShownTarget = targetName;
    m_ShownMaterial = materialName;
    m_ShownPending = pending;
    m_ShownPin = pinned;
    m_ShownTargetValid = true;

    const bool planet = SceneTools::IsPlanetSurface(surface);
    m_Target->SetEnabled(!planet);
    if (planet)
    {
        m_TargetRow = -1;
        ShowHeaderState(false, false);
        m_HeaderPrefix.clear();
        const bool takesStroke = surface == TerrainStrokeSurface::Planet;
        m_HeaderName = takesStroke ? kPlanetTargetName : kSubsceneTargetName;
        m_HeaderSuffix.clear();
        FitHeader();
        m_Target->SetTooltip(takesStroke ? kPlanetTargetTooltip : kSubsceneTargetTooltip);
        return;
    }

    // A new modifier is named as the modifier the stroke makes: "Hand Paint (Dirt)".
    const std::string kindName = SceneTools::TerrainHandZones::KindName(
        m_Settings->IsSculpt() ? SceneTools::HandZoneKind::Sculpt : SceneTools::HandZoneKind::Paint, materialName);
    ShowTargetRows(kindName);
    // The header names what the next stroke writes; the tooltip holds the whole name, which the header may shorten.
    // Each tooltip but the out-of-reach one starts with the word "Into", which a narrow form drops.
    const int pinnedRow = PinnedRow();
    m_HeaderPrefix.clear();
    m_HeaderSuffix.clear();
    std::string tooltip;
    if (surface == TerrainStrokeSurface::Subscene)
    {
        m_TargetRow = pending ? -1 : pinnedRow + 1; // no row, the pin, or Auto
        m_HeaderName = kSubsceneTargetName;
        tooltip = kSubsceneTargetTooltip;
    }
    else if (pending)
    {
        m_TargetRow = -1;
        m_HeaderPrefix = "New ";
        m_HeaderName = kindName;
        tooltip = "Into: your next stroke makes a new " + kindName + ". Then the target goes back to Auto.";
    }
    else if (pinnedRow >= 0)
    {
        m_TargetRow = pinnedRow + 1;
        const Modifier& pin = m_Modifiers[static_cast<size_t>(pinnedRow)];
        m_HeaderName = pin.Name;
        // A stroke writes the pin where the pin can take the dab, and nothing elsewhere.
        if (target == pinned)
        {
            tooltip = "Into: every stroke writes only " + m_HeaderName + ". Where the brush is outside its area, the "
                      "brush paints nothing. Pick " + kAutoName + " to choose the modifier by the brush position.";
        }
        else if (!pin.Terrain.empty())
        {
            m_HeaderSuffix = std::string(kOnTerrainInfix) + pin.Terrain;
            tooltip = m_HeaderName + " belongs to " + pin.Terrain + ", so the brush paints nothing here. Pick " +
                      kAutoName + ", or a modifier of this terrain, to paint here.";
        }
        else
        {
            m_HeaderSuffix = kOutsideAreaSuffix;
            tooltip = "The brush is outside the area of " + m_HeaderName + ", so it paints nothing here. Pick " +
                      kAutoName + " to paint here.";
        }
    }
    else
    {
        m_TargetRow = 0;
        m_HeaderPrefix = std::string(kAutoName) + ": ";
        m_HeaderName = targetName.empty() ? "new " + kindName : std::string(targetName);
        tooltip = targetName.empty() ? "Into: Auto makes a new " + kindName + ", because no modifier here can take "
                                       "the stroke."
                                     : "Into: Auto writes " + m_HeaderName + "." + kAutoTooltip;
        if (!m_Modifiers.empty())
            tooltip += kPickTooltip;
    }
    ShowHeaderState(pinnedRow >= 0 && !pending, pending);
    FitHeader();
    m_Target->SetTooltip(std::move(tooltip));
}

void TerrainBrushBar::FitHeader()
{
    m_HeaderFitWidth = m_Target->GetLayoutWidth();
    m_HeaderFitInset = UI::Layout::HorizontalInsetPx(*m_Target->GetHeaderLabel());
    std::string header = m_HeaderPrefix + m_HeaderName + m_HeaderSuffix;
    const std::string_view number = std::string_view(m_HeaderName).substr(DuplicateNameStem(m_HeaderName).size());
    std::string_view body = std::string_view(m_HeaderName).substr(0, m_HeaderName.size() - number.size());
    // Before the list has a width, or the header a text measure (WidthForLabel is 0), the whole text shows. A disabled
    // list is as wide as its text (TerrainBrushBar.css): a fit to that width would shorten the text it follows.
    while (m_HeaderFitWidth > 0.0f && m_Target->IsEnabled() && !body.empty())
    {
        const float needed = m_Target->WidthForLabel(header);
        if (needed <= 0.0f || needed <= m_HeaderFitWidth)
            break;
        body = body.substr(0, Utf8::Prev(body, body.size()));
        header = m_HeaderPrefix + std::string(body) + kEllipsis + std::string(number) + m_HeaderSuffix;
    }
    m_Target->SetHeaderText(std::move(header));
}

void TerrainBrushBar::ShowHeaderState(bool pinned, bool armed)
{
    Label* label = m_Target->GetHeaderLabel();
    if (pinned)
        label->AddClass(kPinnedHeaderClass);
    else
        label->RemoveClass(kPinnedHeaderClass);
    if (armed)
        label->AddClass(kArmedHeaderClass);
    else
        label->RemoveClass(kArmedHeaderClass);
}

void TerrainBrushBar::ShowTargetRows(const std::string& kindName)
{
    if (m_TargetRowsValid && kindName == m_ListedKind)
        return;
    m_TargetRowsValid = true;
    m_ListedKind = kindName;
    std::vector<Dropdown::Option> rows;
    rows.reserve(m_Modifiers.size() + 2);
    Dropdown::Option autoRow{kAutoValue, kAutoName};
    autoRow.description = kAutoDescription;
    rows.push_back(std::move(autoRow));
    // A modifier's row is its place in the list: ChooseTarget reads the row, not the value.
    for (size_t index = 0; index < m_Modifiers.size(); ++index)
        rows.push_back({std::to_string(index + 1), m_Modifiers[index].Name});
    Dropdown::Option newRow{kNewValue, kNewPrefix + std::string("New ") + kindName};
    newRow.action = true;
    newRow.separatorBefore = true;
    rows.push_back(std::move(newRow));
    m_ListingTargets = true;
    m_Target->SetOptions(rows, m_TargetRow);
    m_Target->SetSelectedIndexWithoutNotify(m_TargetRow);
    m_ListingTargets = false;
}

int TerrainBrushBar::PinnedRow() const
{
    const ECS::EntityHandle pinned = m_Settings->GetPinnedZone(m_ModifierRun);
    if (!pinned.IsValid())
        return -1;
    for (size_t row = 0; row < m_Modifiers.size(); ++row)
    {
        if (m_Modifiers[row].Zone == pinned)
            return static_cast<int>(row);
    }
    return -1;
}

void TerrainBrushBar::ShowModeNames()
{
    const bool keys = !Drops(m_Form, BarForm::NoModeKeys);
    for (int index = 0; index < static_cast<int>(m_ModeButtons.size()); ++index)
        m_ModeButtons[index]->SetText(keys ? WithKey(kModes[index].Name, kModes[index].Key) : kModes[index].Name);
}

int TerrainBrushBar::GetFormCount() const
{
    return m_Settings && m_Plate ? static_cast<int>(BarForm::Count) : 0;
}

int TerrainBrushBar::GetFormParts(int form) const
{
    const bool hasMaterial = m_Settings && !m_Settings->IsSculpt() && !m_ShownMaterial.empty();
    return StateParts(hasMaterial, form);
}

bool TerrainBrushBar::CanLeaveColumn(int form) const
{
    // The bar's forms hold its controls, which belong along the top of the view; the state line is a label.
    return Drops(form, BarForm::State);
}

void TerrainBrushBar::ShowForm(int form)
{
    if (form == m_Form || !m_Plate)
        return;
    const bool wasState = Drops(m_Form, BarForm::State);
    m_Form = form;
    const bool state = Drops(m_Form, BarForm::State);
    if (m_FittedRegion >= 0.0f)
    {
        // A new form lays out at the plate's full width before its lines are measured.
        m_Plate->Style().Reset(Style::Width);
        m_FittedRegion = -1.0f;
    }
    if (state != wasState)
    {
        if (state)
            m_Plate->AddClass(kStatePlateClass);
        else
            m_Plate->RemoveClass(kStatePlateClass);
        // The state forms show the state line alone; the bar's forms show every group but the state line.
        for (const auto& child : m_Plate->GetChildren())
        {
            if (child.get() != m_State && child.get() != m_MaterialGroup)
                SetShown(child.get(), !state);
        }
        SetShown(m_State, state);
        if (m_Settings)
            SetShown(m_MaterialGroup, !state && !m_Settings->IsSculpt());
    }
    SetShown(m_IntoCaption, !Drops(m_Form, BarForm::NoInto));
    for (Label* caption : m_Captions)
        SetShown(caption, !Drops(m_Form, BarForm::NoCaptions));
    if (Drops(m_Form, BarForm::NarrowTarget))
        m_Target->AddClass(kNarrowTargetClass);
    else
        m_Target->RemoveClass(kNarrowTargetClass);
    ShowModeNames();
    if (m_Settings)
    {
        const uint64_t version = m_ContentVersion;
        ShowState();
        m_ContentVersion = version; // a form change is the host's own step, not a change of content
    }
    // A label that a layout pass shows again has no text measure until the layout tree is built again, so the next
    // pass builds it: the host then judges the new form at its measured width, before the frame shows.
    m_Plate->MarkDirty(ChildrenDirty);
}

void TerrainBrushBar::OnPostLayout()
{
    if (!m_Plate || Drops(m_Form, BarForm::State))
        return;
    const LayoutInputs& plateStyle = m_Plate->GetResolvedStyle().Layout;
    if (plateStyle.Width.IsPx())
    {
        // Sized for another region or other content: the plate takes its full width again, and its lines are measured
        // anew.
        if (m_RegionWidth != m_FittedRegion || m_ContentVersion != m_FittedContentVersion)
        {
            m_Plate->Style().Reset(Style::Width);
            m_Plate->RequestRelayout();
            m_FittedRegion = -1.0f;
        }
        return;
    }
    // The extent of each line of groups; a line is the set of groups with one center.
    std::array<float, kMaxLines + 1> centers{};
    std::array<float, kMaxLines + 1> lefts{};
    std::array<float, kMaxLines + 1> rights{};
    int lineCount = 0;
    for (const auto& group : m_Plate->GetChildren())
    {
        if (!group || group->HasClass(kHiddenClassId) || group->GetLayoutWidth() <= 0.0f)
            continue;
        const float center = group->GetLayoutY() + 0.5f * group->GetLayoutHeight();
        int line = 0;
        while (line < lineCount && std::abs(centers[static_cast<size_t>(line)] - center) > kRowTolerancePx)
            ++line;
        if (line == lineCount)
        {
            if (lineCount == kMaxLines + 1)
                return;
            centers[static_cast<size_t>(lineCount)] = center;
            lefts[static_cast<size_t>(lineCount)] = group->GetLayoutX();
            rights[static_cast<size_t>(lineCount)] = group->GetLayoutX();
            ++lineCount;
        }
        const auto at = static_cast<size_t>(line);
        lefts[at] = std::min(lefts[at], group->GetLayoutX());
        rights[at] = std::max(rights[at], group->GetLayoutX() + group->GetLayoutWidth());
    }
    if (lineCount < 2)
        return;
    float widest = 0.0f;
    for (int line = 0; line < lineCount; ++line)
        widest = std::max(widest, rights[static_cast<size_t>(line)] - lefts[static_cast<size_t>(line)]);
    const float chrome = plateStyle.Padding.Left + plateStyle.Padding.Right + plateStyle.BorderWidth.Left +
                         plateStyle.BorderWidth.Right;
    const float fitted = std::ceil(widest + chrome);
    if (fitted < m_Plate->GetLayoutWidth() - kEdgeTolerancePx)
    {
        m_Plate->Style().Set(Style::Width, StyleLength::Px(fitted));
        m_Plate->RequestRelayout();
        m_FittedRegion = m_RegionWidth;
        m_FittedContentVersion = m_ContentVersion;
    }
}

void TerrainBrushBar::SetRegionWidth(float width)
{
    m_RegionWidth = width;
}

bool TerrainBrushBar::FitsWidth(float width) const
{
    if (!m_Plate)
        return true;
    if (m_Plate->GetLayoutWidth() > width)
        return false;
    // Every group, or the state line, lies inside the plate's padding, and the groups take at most kMaxLines lines.
    const LayoutInputs& plateStyle = m_Plate->GetResolvedStyle().Layout;
    const float left = m_Plate->GetLayoutX() + plateStyle.Padding.Left + plateStyle.BorderWidth.Left;
    const float right = m_Plate->GetLayoutX() + m_Plate->GetLayoutWidth() - plateStyle.Padding.Right -
                        plateStyle.BorderWidth.Right;
    std::array<float, kMaxLines + 1> lines{};
    int lineCount = 0;
    for (const auto& group : m_Plate->GetChildren())
    {
        if (!group || group->HasClass(kHiddenClassId) ||
            (group->GetLayoutWidth() <= 0.0f && group->GetLayoutHeight() <= 0.0f))
            continue;
        const float groupLeft = group->GetLayoutX();
        const float groupRight = groupLeft + group->GetLayoutWidth();
        if (groupLeft < left - kEdgeTolerancePx || groupRight > right + kEdgeTolerancePx)
            return false;
        // Groups of one line are centered on it, so a line is the set of groups with one center.
        const float center = group->GetLayoutY() + 0.5f * group->GetLayoutHeight();
        bool known = false;
        for (int line = 0; line < lineCount; ++line)
            known = known || std::abs(lines[static_cast<size_t>(line)] - center) <= kRowTolerancePx;
        if (known)
            continue;
        if (lineCount == kMaxLines)
            return false;
        lines[static_cast<size_t>(lineCount++)] = center;
    }
    return true;
}

void TerrainBrushBar::SelectMode(int modeIndex)
{
    if (m_Settings)
        m_Settings->SetMode(static_cast<TerrainBrushMode>(modeIndex));
}

void TerrainBrushBar::StepRadius(int steps)
{
    if (m_Settings)
        m_Settings->StepRadius(steps);
}

void TerrainBrushBar::StepStrength(int steps)
{
    if (m_Settings)
        m_Settings->StepStrength(steps);
}

void TerrainBrushBar::CommitRadius(float meters)
{
    if (m_Settings)
        m_Settings->SetRadius(meters);
}

void TerrainBrushBar::CommitStrength(float shown)
{
    if (m_Settings)
        m_Settings->SetStrength(m_Settings->IsSculpt() ? shown : shown / kPercent);
}

void TerrainBrushBar::ChooseMaterial(const std::string& value)
{
    const std::optional<uint64_t> layer = ParseUnsigned(value);
    if (m_Settings && layer)
        m_Settings->SetPaintLayer(static_cast<uint32_t>(*layer));
}

void TerrainBrushBar::ChooseTarget()
{
    if (!m_Settings || m_ListingTargets)
        return;
    m_Settings->ClearNewZoneRequest();
    // Row 0 is Auto; row n is the modifier m_Modifiers[n - 1].
    const int row = m_Target->GetSelectedIndex();
    if (row <= 0 || row > static_cast<int>(m_Modifiers.size()))
    {
        m_Settings->ClearPin();
        return;
    }
    m_Settings->PinZone(m_Modifiers[static_cast<size_t>(row - 1)].Zone, m_ModifierRun);
}

void TerrainBrushBar::RequestNewModifier(const std::string& value)
{
    if (!m_Settings || value != kNewValue)
        return;
    // New is the first rule, and the stroke that makes the modifier ends it; the pin would outlive it.
    m_Settings->ClearPin();
    m_Settings->RequestNewZone();
}

} // namespace GameEngine::Editor
