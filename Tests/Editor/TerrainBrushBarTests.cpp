// The Terrain Brush's bar: what it shows in each mode, with each control's key; that a key press moves the bar's
// control while the bar's control does what the key does; the target list's header, rows and picks; and on a planet,
// the controls the planet brush does not use are disabled. The bar is built from its shipped layout.

#include "Terrain/TerrainBrush/TerrainBrushBar.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"

#include "Platform/KeyStroke.h"
#include "SettingsPanelStub.h"

#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Internal/DropdownAccess.h"
#include "UI/UIEvents.h"
#include "Types/StringId.h"

#include <gtest/gtest.h>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::Editor::TerrainBrushBar;
using GameEngine::Editor::TestStubs::ScopedKeyName;
using GameEngine::Editor::SceneTools::TerrainBrushMode;
using GameEngine::Editor::SceneTools::TerrainBrushSettings;
using GameEngine::Editor::SceneTools::TerrainStrokeSurface;

constexpr TerrainStrokeSurface kHandZone = TerrainStrokeSurface::HandZone;
// The handle run the tests' modifiers belong to.
constexpr ECS::EntityHandleRun kRun{5u, 1u};

template <typename T>
T& Find(TerrainBrushBar& bar, std::string_view id)
{
    auto* element = dynamic_cast<T*>(bar.FindById(HashStringId(id)));
    if (!element)
        ADD_FAILURE() << "the bar has no " << id;
    return *element;
}

std::string TextOf(TerrainBrushBar& bar, std::string_view id)
{
    return Find<Label>(bar, id).GetText();
}

std::string ButtonText(TerrainBrushBar& bar, std::string_view id)
{
    return Find<Button>(bar, id).GetText();
}

void Click(TerrainBrushBar& bar, std::string_view id)
{
    Button& button = Find<Button>(bar, id);
    UIEvent e{};
    e.Id = kEventButtonClick;
    e.Target = &button;
    e.CurrentTarget = &button;
    button.DispatchEvent(e);
}

bool Hidden(UIElement& element)
{
    return element.HasClass("hidden");
}

Dropdown& TargetList(TerrainBrushBar& bar)
{
    return Find<Dropdown>(bar, "terrain-brush-target");
}

std::string HeaderOf(TerrainBrushBar& bar)
{
    return TargetList(bar).GetHeaderLabel()->GetText();
}

// The open target list's popup rows.
const std::vector<Label*>& OpenTargetList(TerrainBrushBar& bar)
{
    Dropdown& list = TargetList(bar);
    if (!list.IsMenuOpen())
        list.OpenMenuUi();
    return DropdownAccess::ItemRows(list);
}

// A press on the child `index` of the open target list, as the pointer picks a row.
void PickTarget(TerrainBrushBar& bar, size_t index)
{
    UIElement& row = *OpenTargetList(bar)[index];
    UIEvent e{};
    e.Id = kEventMouseDown;
    e.Button = 0;
    e.Target = &row;
    e.CurrentTarget = &row;
    row.DispatchEvent(e);
}

std::string RowText(const UIElement& row)
{
    const auto* label = dynamic_cast<const Label*>(&row);
    return label ? label->GetText() : std::string();
}

} // namespace

std::string TooltipOf(TerrainBrushBar& bar, std::string_view id)
{
    return Find<Button>(bar, id).GetTooltip();
}

// The key that a US keyboard prints ] on prints + on a German one.
TEST(TerrainBrushBar, AKeyHasTheNameThatTheKeyboardPrints)
{
    const ScopedKeyName german(TerrainBrushSettings::kLargerKey, "+");
    TerrainBrushBar bar;
    EXPECT_EQ(TooltipOf(bar, "terrain-brush-larger"), "Larger radius. Key: +");
}

// The - key of a US keyboard prints another sign on a German one.
TEST(TerrainBrushBar, ItsKeysFollowAChangeOfTheKeyboardLayout)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    bar.Bind(&settings);
    bar.Refresh(kHandZone, {}, "", "");
    ASSERT_EQ(TooltipOf(bar, "terrain-brush-weaker"), "Weaker. Key: -");

    const ScopedKeyName german(TerrainBrushSettings::kWeakerKey, "\xC3\x9F");
    Platform::KeyboardLayoutChanged().Invoke();
    bar.Refresh(kHandZone, {}, "", "");
    EXPECT_EQ(TooltipOf(bar, "terrain-brush-weaker"), "Weaker. Key: \xC3\x9F");
    EXPECT_NE(Find<Label>(bar, "terrain-brush-state").GetTooltip().find("\xC3\x9F"), std::string::npos);
}

TEST(TerrainBrushBar, EachModeShowsItsControlsWithTheirKeys)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    EXPECT_TRUE(Hidden(bar)) << "an unbound bar shows";
    bar.Bind(&settings);
    bar.Refresh(kHandZone, {}, "", "");
    EXPECT_FALSE(Hidden(bar));

    EXPECT_EQ(ButtonText(bar, "terrain-brush-raise"), "Raise (1)");
    EXPECT_EQ(ButtonText(bar, "terrain-brush-lower"), "Lower (2)");
    EXPECT_EQ(ButtonText(bar, "terrain-brush-paint"), "Paint (3)");
    EXPECT_EQ(ButtonText(bar, "terrain-brush-smaller"), "-");
    EXPECT_EQ(ButtonText(bar, "terrain-brush-larger"), "+");
    EXPECT_EQ(ButtonText(bar, "terrain-brush-weaker"), "-");
    EXPECT_EQ(ButtonText(bar, "terrain-brush-stronger"), "+");
    EXPECT_EQ(TooltipOf(bar, "terrain-brush-smaller"), "Smaller radius. Key: [");
    EXPECT_EQ(TooltipOf(bar, "terrain-brush-larger"), "Larger radius. Key: ]");
    EXPECT_EQ(TooltipOf(bar, "terrain-brush-stronger"), "Stronger. Key: =");
    EXPECT_EQ(TooltipOf(bar, "terrain-brush-raise"), "Raise the ground while you hold the brush. Key: 1");

    EXPECT_TRUE(Find<Button>(bar, "terrain-brush-raise").HasClass("segmented-button-selected"));
    EXPECT_FLOAT_EQ(Find<FloatField>(bar, "terrain-brush-size").GetValue(), TerrainBrushSettings::kDefaultRadius);
    EXPECT_EQ(TextOf(bar, "terrain-brush-strength-caption"), "Strength");
    EXPECT_FLOAT_EQ(Find<FloatField>(bar, "terrain-brush-strength").GetValue(),
                    TerrainBrushSettings::kDefaultSculptStrength);
    EXPECT_EQ(TextOf(bar, "terrain-brush-strength-unit"), "m/s");
    EXPECT_TRUE(Hidden(*bar.FindById(HashStringId("terrain-brush-material-group")))) << "Raise shows a material";
    EXPECT_EQ(TextOf(bar, "terrain-brush-into-caption"), "Into");
    EXPECT_EQ(HeaderOf(bar), "Auto: new Hand Sculpt");
    EXPECT_EQ(bar.FindById(HashStringId("terrain-brush-new")), nullptr) << "a second control beside the target list";

    bar.Refresh(kHandZone, {}, "Hand Sculpt", "");
    EXPECT_EQ(HeaderOf(bar), "Auto: Hand Sculpt");

    settings.SetMode(TerrainBrushMode::Paint);
    bar.Refresh(kHandZone, {}, "", "Dirt");
    EXPECT_TRUE(Find<Button>(bar, "terrain-brush-paint").HasClass("segmented-button-selected"));
    EXPECT_FALSE(Find<Button>(bar, "terrain-brush-raise").HasClass("segmented-button-selected"));
    EXPECT_EQ(TextOf(bar, "terrain-brush-strength-caption"), "Opacity");
    EXPECT_EQ(TextOf(bar, "terrain-brush-strength-unit"), "%");
    EXPECT_EQ(TooltipOf(bar, "terrain-brush-weaker"), "Lower opacity. Key: -");
    EXPECT_FLOAT_EQ(Find<FloatField>(bar, "terrain-brush-strength").GetValue(), 100.0f);
    EXPECT_FALSE(Hidden(*bar.FindById(HashStringId("terrain-brush-material-group"))));
    EXPECT_EQ(HeaderOf(bar), "Auto: new Hand Paint (Dirt)");
    bar.Refresh(kHandZone, {}, "Hand Paint (Dirt)", "Dirt");
    EXPECT_EQ(HeaderOf(bar), "Auto: Hand Paint (Dirt)");

    bar.Bind(nullptr);
    EXPECT_TRUE(Hidden(bar));
}

TEST(TerrainBrushBar, AKeyMovesTheBarsControlAndTheControlDoesWhatTheKeyDoes)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    bar.Bind(&settings);
    bar.Refresh(kHandZone, {}, "", "");

    settings.ApplyKey(TerrainBrushSettings::kLargerKey, kHandZone);
    settings.ApplyKey(TerrainBrushSettings::kStrongerKey, kHandZone);
    bar.Refresh(kHandZone, {}, "", "");
    EXPECT_FLOAT_EQ(Find<FloatField>(bar, "terrain-brush-size").GetValue(),
                    TerrainBrushSettings::kDefaultRadius + TerrainBrushSettings::kRadiusStep);
    EXPECT_FLOAT_EQ(Find<FloatField>(bar, "terrain-brush-strength").GetValue(),
                    TerrainBrushSettings::kDefaultSculptStrength + TerrainBrushSettings::kSculptStrengthStep);

    TerrainBrushSettings byKeys = settings;
    Click(bar, "terrain-brush-smaller");
    byKeys.ApplyKey(TerrainBrushSettings::kSmallerKey, kHandZone);
    Click(bar, "terrain-brush-weaker");
    byKeys.ApplyKey(TerrainBrushSettings::kWeakerKey, kHandZone);
    Click(bar, "terrain-brush-lower");
    byKeys.ApplyKey(TerrainBrushSettings::kLowerKey, kHandZone);
    EXPECT_FLOAT_EQ(settings.GetRadius(), byKeys.GetRadius());
    EXPECT_FLOAT_EQ(settings.GetStrength(), byKeys.GetStrength());
    EXPECT_EQ(settings.GetMode(), byKeys.GetMode());
}

TEST(TerrainBrushBar, OnAPlanetTheBarNamesThePlanetDisablesPaintAndTheTargetListWithTheReasonAndShowsNoMaterial)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    bar.Bind(&settings);
    bar.Refresh(kHandZone, {}, "Hand Sculpt", "");

    bar.Refresh(TerrainStrokeSurface::Planet, {}, "", "");
    EXPECT_EQ(HeaderOf(bar), "Planet");
    // A planet has no hand modifiers: there is nothing to pick and nothing to make.
    EXPECT_FALSE(TargetList(bar).IsEnabled()) << "the target list opens on a planet";
    EXPECT_EQ(TargetList(bar).GetTooltip(), "Into: your next stroke raises or lowers the planet surface.");
    Button& paint = Find<Button>(bar, "terrain-brush-paint");
    EXPECT_FALSE(paint.IsEnabled()) << "the bar offers Paint on a planet, which the planet brush does not do";
    EXPECT_EQ(paint.GetTooltip(), "The brush cannot paint a planet. A planet's materials follow its height and slope: "
                                  "Raise or Lower the ground to change where they show.");
    // A planet brush is in Raise or Lower, which show no Material; the list is off too, for a frame still in Paint.
    EXPECT_TRUE(Hidden(*bar.FindById(HashStringId("terrain-brush-material-group"))));
    Dropdown& material = Find<Dropdown>(bar, "terrain-brush-material");
    EXPECT_FALSE(material.IsEnabled());
    EXPECT_EQ(material.GetTooltip(), paint.GetTooltip());
    EXPECT_TRUE(Find<Button>(bar, "terrain-brush-raise").IsEnabled());
    EXPECT_TRUE(Find<Button>(bar, "terrain-brush-lower").IsEnabled());
    EXPECT_TRUE(Find<Button>(bar, "terrain-brush-larger").IsEnabled());
    EXPECT_TRUE(Find<Button>(bar, "terrain-brush-stronger").IsEnabled());

    bar.Refresh(kHandZone, {}, "Hand Sculpt", "");
    EXPECT_EQ(HeaderOf(bar), "Auto: Hand Sculpt");
    EXPECT_TRUE(TargetList(bar).IsEnabled());
    EXPECT_TRUE(paint.IsEnabled());
    EXPECT_EQ(paint.GetTooltip(), "Paint the chosen material. Key: 3");
    EXPECT_TRUE(material.IsEnabled());
}

TEST(TerrainBrushBar, OnASubsceneThatKeepsNoStrokeTheBarSaysThatNothingIsPaintedAndWhy)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    bar.Bind(&settings);
    bar.Refresh(kHandZone, {}, "", "");
    ASSERT_EQ(HeaderOf(bar), "Auto: new Hand Sculpt");
    const uint64_t version = bar.GetContentVersion();

    bar.Refresh(TerrainStrokeSurface::Subscene, {}, "", "");
    EXPECT_EQ(HeaderOf(bar), "Nothing here") << "the bar names a modifier that a press does not make";
    EXPECT_EQ(TargetList(bar).GetTooltip(),
              "Into: nothing. This terrain is part of another scene, and a save of the open scene does not keep a "
              "stroke here. Press the ground to see which scene to open.");
    // Another modifier of the subscene can take the stroke, so the list stays open to a pick.
    EXPECT_TRUE(TargetList(bar).IsEnabled());
    EXPECT_TRUE(Find<Button>(bar, "terrain-brush-paint").IsEnabled());

    bar.Refresh(kHandZone, {}, "", "");
    EXPECT_EQ(HeaderOf(bar), "Auto: new Hand Sculpt");
    EXPECT_EQ(bar.GetContentVersion(), version) << "the bar fits itself again each time the ring crosses an edge";
}

TEST(TerrainBrushBar, TheTargetListOffersAutoEachModifierAndNewAndAPickPinsAModifier)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    settings.SetMode(TerrainBrushMode::Paint);
    bar.Bind(&settings);
    const std::vector<TerrainBrushBar::Modifier> modifiers{{ECS::EntityHandle(11u, 1), "Hand Paint (Dirt)"},
                                                           {ECS::EntityHandle(12u, 1), "Hand Paint (Dirt) (1)"},
                                                           {ECS::EntityHandle(13u, 1), "Hand Paint (Dirt) (2)"}};
    bar.SetModifiers(modifiers, kRun);
    bar.Refresh(kHandZone, ECS::EntityHandle(11u, 1), "Hand Paint (Dirt)", "Dirt");

    const auto& rows = OpenTargetList(bar);
    ASSERT_EQ(rows.size(), 5u) << "Auto, three modifiers and New";
    EXPECT_EQ(RowText(*rows[0]), "Auto") << "a list built with no window shows each row's label alone";
    EXPECT_TRUE(rows[0]->HasClass("selected")) << "Auto is the target, and its row is not marked";
    EXPECT_EQ(RowText(*rows[1]), "Hand Paint (Dirt)");
    EXPECT_EQ(RowText(*rows[3]), "Hand Paint (Dirt) (2)");
    EXPECT_TRUE(rows[4]->HasClass("dropdown-item-separated"));
    EXPECT_EQ(RowText(*rows[4]), "+ New Hand Paint (Dirt)");
    EXPECT_TRUE(rows[4]->HasClass("dropdown-item-action"));
    Label& header = *TargetList(bar).GetHeaderLabel();
    EXPECT_FALSE(header.HasClass("terrain-brush-bar-target-pinned"));

    // A modifier: every stroke goes into it, and the header names it alone, with the pin mark.
    PickTarget(bar, 2);
    EXPECT_EQ(settings.GetPinnedZone(kRun), ECS::EntityHandle(12u, 1));
    bar.Refresh(kHandZone, ECS::EntityHandle(12u, 1), "Hand Paint (Dirt) (1)", "Dirt");
    EXPECT_EQ(HeaderOf(bar), "Hand Paint (Dirt) (1)");
    EXPECT_TRUE(header.HasClass("terrain-brush-bar-target-pinned")) << "a pinned header carries no pin mark";
    EXPECT_EQ(TargetList(bar).GetSelectedIndex(), 2);
    EXPECT_EQ(TargetList(bar).GetTooltip(),
              "Into: every stroke writes only Hand Paint (Dirt) (1). Where the brush is outside its area, the brush "
              "paints nothing. Pick Auto to choose the modifier by the brush position.");
    // The ring moves outside the area of the pin: the brush paints nothing there, and the header says so.
    bar.Refresh(kHandZone, ECS::EntityHandle(11u, 1), "Hand Paint (Dirt)", "Dirt");
    EXPECT_EQ(HeaderOf(bar), "Hand Paint (Dirt) (1) (outside its area)");
    EXPECT_EQ(TargetList(bar).GetTooltip(),
              "The brush is outside the area of Hand Paint (Dirt) (1), so it paints nothing here. Pick Auto to paint "
              "here.");

    // New: the next stroke makes one; the pin goes, so the stroke after it goes by Auto.
    PickTarget(bar, 4);
    EXPECT_TRUE(settings.IsNewZoneRequested());
    EXPECT_FALSE(settings.GetPinnedZone(kRun).IsValid());
    bar.Refresh(kHandZone, {}, "", "Dirt");
    EXPECT_EQ(HeaderOf(bar), "New Hand Paint (Dirt)");
    EXPECT_TRUE(header.HasClass("terrain-brush-bar-target-armed")) << "an armed New does not draw in the accent";
    EXPECT_FALSE(header.HasClass("terrain-brush-bar-target-pinned"));
    EXPECT_EQ(TargetList(bar).GetSelectedIndex(), -1) << "the action row became the value";

    // Another row drops New.
    PickTarget(bar, 0);
    EXPECT_FALSE(settings.IsNewZoneRequested());
    EXPECT_FALSE(settings.GetPinnedZone(kRun).IsValid());
    bar.Refresh(kHandZone, ECS::EntityHandle(11u, 1), "Hand Paint (Dirt)", "Dirt");
    EXPECT_EQ(HeaderOf(bar), "Auto: Hand Paint (Dirt)");
    EXPECT_FALSE(header.HasClass("terrain-brush-bar-target-armed"));
    PickTarget(bar, 3);
    PickTarget(bar, 4);
    PickTarget(bar, 1);
    EXPECT_FALSE(settings.IsNewZoneRequested()) << "a modifier picked after New left New pending";
    EXPECT_EQ(settings.GetPinnedZone(kRun), ECS::EntityHandle(11u, 1));
    // A pin belongs to the handle run of its pick: the list of another run does not show it.
    bar.SetModifiers(modifiers, ECS::EntityHandleRun{kRun.WorldId, kRun.Epoch + 1u});
    bar.Refresh(kHandZone, ECS::EntityHandle(11u, 1), "Hand Paint (Dirt)", "Dirt");
    EXPECT_EQ(HeaderOf(bar), "Auto: Hand Paint (Dirt)") << "a pin of an earlier run names a modifier of this one";
}

TEST(TerrainBrushBar, OverAnotherTerrainTheHeaderNamesThePinnedModifierWithItsTerrain)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    bar.Bind(&settings);
    settings.PinZone(ECS::EntityHandle(31u, 1), kRun);
    // The list over the other terrain: its own modifier, then the pinned modifier of the first terrain.
    const std::vector<TerrainBrushBar::Modifier> modifiers{{ECS::EntityHandle(32u, 1), "Hand Sculpt"},
                                                           {ECS::EntityHandle(31u, 1), "Hand Sculpt", "Terrain 1"}};
    bar.SetModifiers(modifiers, kRun);
    bar.Refresh(kHandZone, ECS::EntityHandle(32u, 1), "Hand Sculpt", "");

    EXPECT_EQ(HeaderOf(bar), "Hand Sculpt on Terrain 1");
    EXPECT_TRUE(TargetList(bar).GetHeaderLabel()->HasClass("terrain-brush-bar-target-pinned"));
    EXPECT_EQ(TargetList(bar).GetTooltip(), "Hand Sculpt belongs to Terrain 1, so the brush paints nothing here. "
                                            "Pick Auto, or a modifier of this terrain, to paint here.");
}

TEST(TerrainBrushBar, TheTargetListKeepsItsWidthAndItsRowsWhileTheRingMovesAndRebuildsWhenAModifierComesOrGoes)
{
    TerrainBrushBar bar;
    TerrainBrushSettings settings;
    bar.Bind(&settings);
    std::vector<TerrainBrushBar::Modifier> modifiers{{ECS::EntityHandle(21u, 1), "Hand Sculpt"}};
    bar.SetModifiers(modifiers, kRun);
    bar.Refresh(kHandZone, ECS::EntityHandle(21u, 1), "Hand Sculpt", "");
    const uint64_t version = bar.GetContentVersion();

    bar.Refresh(kHandZone, {}, "", "");
    EXPECT_EQ(HeaderOf(bar), "Auto: new Hand Sculpt");
    bar.Refresh(kHandZone, ECS::EntityHandle(21u, 1), "Hand Sculpt", "");
    EXPECT_EQ(bar.GetContentVersion(), version) << "the plate fits itself again each time the ring moves";

    // A pin that the list does not hold (its modifier was deleted) reads as Auto until the brush ends it.
    settings.PinZone(ECS::EntityHandle(21u, 1), kRun);
    modifiers.push_back({ECS::EntityHandle(22u, 1), "Hand Sculpt (1)"});
    bar.SetModifiers(modifiers, kRun);
    bar.Refresh(kHandZone, ECS::EntityHandle(21u, 1), "Hand Sculpt", "");
    EXPECT_EQ(OpenTargetList(bar).size(), 4u);
    EXPECT_EQ(HeaderOf(bar), "Hand Sculpt");
    bar.SetModifiers(std::span(modifiers).subspan(1), kRun);
    bar.Refresh(kHandZone, ECS::EntityHandle(22u, 1), "Hand Sculpt (1)", "");
    EXPECT_EQ(OpenTargetList(bar).size(), 3u);
    EXPECT_EQ(HeaderOf(bar), "Auto: Hand Sculpt (1)");
}
