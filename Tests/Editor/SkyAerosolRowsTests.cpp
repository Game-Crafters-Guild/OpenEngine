// The Sky Environment's Atmosphere aerosol rows (Sky/SkyAerosolRows): Preset lists the four named
// atmospheric presets (Pristine, Crisp day, Typical day, Hazy). Picking a preset sets both
// AerosolPreset and AerosolOpticalDepth across the selection in one undo step; editing the AOD
// slider or number field off the active preset switches Preset to Custom; mixed multi-select
// shows Mixed on Preset and the mixed dash on Optical depth; undo/redo and Escape cancel keep
// both controls synchronized.

#include "Sky/SkyEnvironment/SkyEnvironmentInspector.h"

#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Input/KeyCodes.h"
#include "InspectorRegistry.h"
#include "Rendering/Sky/SkyAerosol.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;

namespace SkyAerosolRowsTestDetail
{

using EditorTesting::FindFirst;

constexpr int kControlModifier = 0x0002;

std::string DropdownText(const Dropdown& dropdown)
{
    return dropdown.GetHeaderLabel() ? dropdown.GetHeaderLabel()->GetText() : std::string();
}

TextInput* EditorOf(FloatField& field)
{
    return FindFirst<TextInput>(field);
}

void TypeIntoField(FloatField& field, const std::string& text)
{
    TextInput* editor = EditorOf(field);
    ASSERT_NE(editor, nullptr);
    field.OnFocusChanged(true);
    editor->OnKey(Input::kKeyCode_A, kControlModifier, nullptr);
    for (const char ch : text)
        editor->OnChar(static_cast<unsigned char>(ch));
}

void PressKey(FloatField& field, int keyCode)
{
    TextInput* editor = EditorOf(field);
    ASSERT_NE(editor, nullptr);
    editor->OnKey(keyCode, 0, nullptr);
}

struct AerosolRowsHarness
{
    ECS::World World;
    Editor::EditorChangeNotifications Notifications;
    Editor::UndoRedoService Undo;
    UIElement Parent;
    ECS::EntityHandle Primary{};
    ECS::EntityHandle Secondary{};
    Dropdown* Preset = nullptr;
    Slider* AodSlider = nullptr;
    FloatField* AodField = nullptr;

    struct Options
    {
        Components::SkyEnvironment PrimarySky{};
        std::optional<Components::SkyEnvironment> SecondarySky;
        bool WithUndo = true;
    };

    AerosolRowsHarness() : AerosolRowsHarness(Options{}) {}

    explicit AerosolRowsHarness(bool multiSelect)
        : AerosolRowsHarness(Options{
              .PrimarySky = Components::SkyEnvironment{},
              .SecondarySky = multiSelect ? std::optional<Components::SkyEnvironment>(Components::SkyEnvironment{})
                                          : std::nullopt,
              .WithUndo = true,
          })
    {
    }

    explicit AerosolRowsHarness(const Options& options)
    {
        Primary = World.CreateEntity();
        World.AddComponentImmediate(Primary, options.PrimarySky);
        InspectorContext ctx{};
        ctx.Parent = &Parent;
        ctx.World = &World;
        ctx.Entity = Primary;
        ctx.ChangeNotifications = &Notifications;
        ctx.Undo = options.WithUndo ? &Undo : nullptr;
        if (options.SecondarySky.has_value())
        {
            Secondary = World.CreateEntity();
            World.AddComponentImmediate(Secondary, *options.SecondarySky);
            ctx.Entities = {Primary, Secondary};
        }
        AddSkyAerosolRows(&Parent, ctx);
        Preset = FindFirst<Dropdown>(Parent);
        AodSlider = FindFirst<Slider>(Parent);
        AodField = FindFirst<FloatField>(Parent);
    }

    const Components::SkyEnvironment& Sky(ECS::EntityHandle entity) const
    {
        return *World.GetComponent<Components::SkyEnvironment>(entity);
    }
};

} // namespace SkyAerosolRowsTestDetail

// Default sky selects Crisp day and displays 0.06; the dropdown offers the four named presets only.
TEST(SkyAerosolRows, DefaultSkyShowsCrispDayAndFourNamedPresets)
{
    using namespace SkyAerosolRowsTestDetail;
    AerosolRowsHarness rows;
    ASSERT_NE(rows.Preset, nullptr);
    ASSERT_NE(rows.AodSlider, nullptr);
    ASSERT_NE(rows.AodField, nullptr);

    EXPECT_EQ(rows.Preset->GetSelectedIndex(), static_cast<int>(Rendering::SkyAerosolPreset::CrispDay));
    EXPECT_EQ(DropdownText(*rows.Preset), "Crisp day");
    EXPECT_FLOAT_EQ(rows.AodSlider->GetValue(), Rendering::SkyAerosol::kCrispDayOpticalDepth);
    EXPECT_FLOAT_EQ(rows.AodField->GetValue(), Rendering::SkyAerosol::kCrispDayOpticalDepth);

    const char* labels[4] = {"Pristine", "Crisp day", "Typical day", "Hazy"};
    const char* descriptions[4] = {
        "Deep blue sky, hard shadows",
        "Blue sky, clear shadows",
        "Paler sky, softer contrast",
        "Milky sky, faint shadows",
    };
    for (int i = 0; i < 4; ++i)
    {
        rows.Preset->SetSelectedIndexWithoutNotify(i);
        EXPECT_EQ(rows.Preset->GetSelectedLabel(), labels[i]);
        EXPECT_EQ(Rendering::SkyAerosolPresetDescription(static_cast<Rendering::SkyAerosolPreset>(i)), descriptions[i]);
    }
    rows.Preset->SetSelectedIndexWithoutNotify(4);
    EXPECT_EQ(rows.Preset->GetSelectedIndex(), -1) << "Custom is a state, not an entry in the dropdown";
}

// Picking a preset updates AerosolPreset and AerosolOpticalDepth on all selected skies in one undo
// step, and undo restores both controls and both entities.
TEST(SkyAerosolRows, PickingAPresetUpdatesSelectionInOneUndoStepAndUndoRestores)
{
    using namespace SkyAerosolRowsTestDetail;
    AerosolRowsHarness rows(/*multiSelect=*/true);
    ASSERT_NE(rows.Preset, nullptr);
    ASSERT_NE(rows.AodSlider, nullptr);

    rows.Preset->SetSelectedIndex(static_cast<int>(Rendering::SkyAerosolPreset::Hazy));
    EXPECT_EQ(rows.Undo.GetUndoCount(), 1u);
    for (const ECS::EntityHandle entity : {rows.Primary, rows.Secondary})
    {
        EXPECT_EQ(rows.Sky(entity).AerosolPreset, Rendering::SkyAerosolPreset::Hazy);
        EXPECT_FLOAT_EQ(rows.Sky(entity).AerosolOpticalDepth, Rendering::SkyAerosol::kHazyOpticalDepth);
    }
    EXPECT_EQ(DropdownText(*rows.Preset), "Hazy");
    EXPECT_FLOAT_EQ(rows.AodSlider->GetValue(), Rendering::SkyAerosol::kHazyOpticalDepth);

    rows.Undo.Undo();
    for (const ECS::EntityHandle entity : {rows.Primary, rows.Secondary})
    {
        EXPECT_EQ(rows.Sky(entity).AerosolPreset, Rendering::SkyAerosolPreset::CrispDay);
        EXPECT_FLOAT_EQ(rows.Sky(entity).AerosolOpticalDepth, Rendering::SkyAerosol::kCrispDayOpticalDepth);
    }
    EXPECT_EQ(DropdownText(*rows.Preset), "Crisp day");
    EXPECT_FLOAT_EQ(rows.AodSlider->GetValue(), Rendering::SkyAerosol::kCrispDayOpticalDepth);
}

// Editing Aerosol optical depth off the active preset switches Preset to Custom in one undo step,
// and undo restores the preset cleanly.
TEST(SkyAerosolRows, EditingOpticalDepthSwitchesToCustomAndUndoRestoresPreset)
{
    using namespace SkyAerosolRowsTestDetail;
    AerosolRowsHarness rows;
    ASSERT_NE(rows.Preset, nullptr);
    ASSERT_NE(rows.AodSlider, nullptr);
    ASSERT_NE(rows.AodField, nullptr);

    rows.AodSlider->SetValue(0.35f);
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Custom);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, 0.35f);
    EXPECT_EQ(rows.Preset->GetSelectedIndex(), -1);
    EXPECT_EQ(DropdownText(*rows.Preset), "Custom");
    EXPECT_FLOAT_EQ(rows.AodField->GetValue(), 0.35f);
    EXPECT_EQ(rows.Undo.GetUndoCount(), 1u);

    rows.Undo.Undo();
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::CrispDay);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, Rendering::SkyAerosol::kCrispDayOpticalDepth);
    EXPECT_EQ(DropdownText(*rows.Preset), "Crisp day");
}

// Typing a value starting with '0' (such as "0.35") must never overwrite the in-progress text
// with the clamped minimum "0.005" mid-keystroke; committing Enter writes 0.35 in one undo step.
TEST(SkyAerosolRows, TypingZeroPrefixedOpticalDepthDoesNotOverwriteTheFieldMidKeystroke)
{
    using namespace SkyAerosolRowsTestDetail;
    AerosolRowsHarness rows;
    ASSERT_NE(rows.AodField, nullptr);
    ASSERT_NE(rows.AodSlider, nullptr);
    ASSERT_NE(rows.Preset, nullptr);

    TypeIntoField(*rows.AodField, "0");
    EXPECT_EQ(EditorOf(*rows.AodField)->GetValue(), "0")
        << "typing the leading '0' of '0.35' must not rewrite the field text to the lower bound";

    for (const char ch : std::string_view(".35"))
        EditorOf(*rows.AodField)->OnChar(static_cast<unsigned char>(ch));
    EXPECT_EQ(EditorOf(*rows.AodField)->GetValue(), "0.35");

    PressKey(*rows.AodField, Input::kKeyCode_Enter);
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Custom);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, 0.35f);
    EXPECT_FLOAT_EQ(rows.AodSlider->GetValue(), 0.35f);
    EXPECT_FLOAT_EQ(rows.AodField->GetValue(), 0.35f);
    EXPECT_EQ(DropdownText(*rows.Preset), "Custom");
    EXPECT_EQ(rows.Undo.GetUndoCount(), 1u);
}

// Focusing and re-committing Pristine (0.005328, displayed to three decimals as "0.005") keeps
// Pristine and its exact optical depth rather than flipping Preset to Custom.
TEST(SkyAerosolRows, FocusingAndRecommittingPristineKeepsPristinePreset)
{
    using namespace SkyAerosolRowsTestDetail;
    Components::SkyEnvironment pristine{};
    pristine.AerosolPreset = Rendering::SkyAerosolPreset::Pristine;
    pristine.AerosolOpticalDepth = Rendering::SkyAerosol::kPristineOpticalDepth;
    AerosolRowsHarness rows(AerosolRowsHarness::Options{.PrimarySky = pristine});
    ASSERT_NE(rows.AodField, nullptr);
    ASSERT_NE(rows.Preset, nullptr);

    rows.AodField->OnFocusChanged(true);
    TextInput* editor = EditorOf(*rows.AodField);
    ASSERT_NE(editor, nullptr);
    EXPECT_EQ(editor->GetValue(), "0.005");

    // Touch and revert the text so Enter commits the displayed digits.
    PressKey(*rows.AodField, Input::kKeyCode_Right);
    editor->OnChar('0');
    PressKey(*rows.AodField, Input::kKeyCode_Backspace);
    PressKey(*rows.AodField, Input::kKeyCode_Enter);
    rows.AodField->OnFocusChanged(false);

    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Pristine);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, Rendering::SkyAerosol::kPristineOpticalDepth);
    EXPECT_EQ(DropdownText(*rows.Preset), "Pristine");

    // Typing "0.005" while starting from another preset still switches to Custom at 0.005.
    rows.Preset->SetSelectedIndex(static_cast<int>(Rendering::SkyAerosolPreset::Hazy));
    TypeIntoField(*rows.AodField, "0.005");
    PressKey(*rows.AodField, Input::kKeyCode_Enter);
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Custom);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, 0.005f);
}

// Pressing Escape while typing without an UndoRedoService must still restore the starting optical
// depth (instead of installing an empty cancel wrapper that swallows Escape).
TEST(SkyAerosolRows, EscapeCancelWithoutUndoRestoresStartOpticalDepth)
{
    using namespace SkyAerosolRowsTestDetail;
    AerosolRowsHarness rows(AerosolRowsHarness::Options{.WithUndo = false});
    ASSERT_NE(rows.AodField, nullptr);
    ASSERT_NE(rows.AodSlider, nullptr);

    TypeIntoField(*rows.AodField, "0.35");
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, 0.35f);

    PressKey(*rows.AodField, Input::kKeyCode_Escape);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, Rendering::SkyAerosol::kCrispDayOpticalDepth);
    EXPECT_FLOAT_EQ(rows.AodField->GetValue(), Rendering::SkyAerosol::kCrispDayOpticalDepth);
    EXPECT_FLOAT_EQ(rows.AodSlider->GetValue(), Rendering::SkyAerosol::kCrispDayOpticalDepth);
}

// Mixed multi-selection shows Mixed on Preset and the mixed dash on Optical depth; selecting even
// the primary entity's own preset unifies the whole selection, and external edits to secondary
// entities refresh the mixed display.
TEST(SkyAerosolRows, MixedMultiSelectionShowsMixedAndPickingPrimaryPresetUnifiesBoth)
{
    using namespace SkyAerosolRowsTestDetail;
    Components::SkyEnvironment primarySky{};
    primarySky.AerosolPreset = Rendering::SkyAerosolPreset::Hazy;
    primarySky.AerosolOpticalDepth = Rendering::SkyAerosol::kHazyOpticalDepth;

    Components::SkyEnvironment secondarySky{};
    secondarySky.AerosolPreset = Rendering::SkyAerosolPreset::CrispDay;
    secondarySky.AerosolOpticalDepth = Rendering::SkyAerosol::kCrispDayOpticalDepth;

    AerosolRowsHarness rows(AerosolRowsHarness::Options{
        .PrimarySky = primarySky,
        .SecondarySky = secondarySky,
        .WithUndo = true,
    });
    ASSERT_NE(rows.Preset, nullptr);
    ASSERT_NE(rows.AodField, nullptr);

    EXPECT_EQ(rows.Preset->GetSelectedIndex(), -1);
    EXPECT_EQ(DropdownText(*rows.Preset), "Mixed");
    EXPECT_TRUE(rows.AodField->IsMixed());

    // Picking Primary's own preset ("Hazy") must fire and unify Secondary to Hazy too.
    rows.Preset->SetSelectedIndex(static_cast<int>(Rendering::SkyAerosolPreset::Hazy));
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Hazy);
    EXPECT_EQ(rows.Sky(rows.Secondary).AerosolPreset, Rendering::SkyAerosolPreset::Hazy);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Secondary).AerosolOpticalDepth, Rendering::SkyAerosol::kHazyOpticalDepth);
    EXPECT_EQ(DropdownText(*rows.Preset), "Hazy");
    EXPECT_FALSE(rows.AodField->IsMixed());
    EXPECT_EQ(rows.Undo.GetUndoCount(), 1u);

    // An external change on Secondary must refresh the rows back to Mixed.
    auto* sec = rows.World.GetComponentForWrite<Components::SkyEnvironment>(rows.Secondary);
    ASSERT_NE(sec, nullptr);
    sec->AerosolPreset = Rendering::SkyAerosolPreset::Pristine;
    sec->AerosolOpticalDepth = Rendering::SkyAerosol::kPristineOpticalDepth;
    rows.Notifications.NotifyComponentChange<Components::SkyEnvironment>(
        &rows.World, rows.Secondary, Editor::EditorChangeNotifications::ChangeKind::Commit);

    EXPECT_EQ(rows.Preset->GetSelectedIndex(), -1);
    EXPECT_EQ(DropdownText(*rows.Preset), "Mixed");
    EXPECT_TRUE(rows.AodField->IsMixed());
}

// Typing Hazy's own depth ("0.3" or "0.30", which previews 0.005 on the leading '0' before
// reaching 0.30) or dragging the slider away from Hazy and back to 0.30 must keep
// AerosolPreset == Hazy on commit rather than sticking at Custom from the intermediate preview.
TEST(SkyAerosolRows, EditingOpticalDepthOffPresetAndBackKeepsStartPreset)
{
    using namespace SkyAerosolRowsTestDetail;
    Components::SkyEnvironment hazy{};
    hazy.AerosolPreset = Rendering::SkyAerosolPreset::Hazy;
    hazy.AerosolOpticalDepth = Rendering::SkyAerosol::kHazyOpticalDepth;
    AerosolRowsHarness rows(AerosolRowsHarness::Options{.PrimarySky = hazy});
    ASSERT_NE(rows.Preset, nullptr);
    ASSERT_NE(rows.AodSlider, nullptr);
    ASSERT_NE(rows.AodField, nullptr);

    // Typing "0.3" and "0.30" passes through '0' (previewing 0.005 / Custom) before reaching 0.30.
    for (const char* typed : {"0.3", "0.30"})
    {
        TypeIntoField(*rows.AodField, typed);
        PressKey(*rows.AodField, Input::kKeyCode_Enter);
        EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Hazy) << typed;
        EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, 0.30f) << typed;
        EXPECT_EQ(DropdownText(*rows.Preset), "Hazy") << typed;
        EXPECT_EQ(rows.Preset->GetSelectedIndex(), static_cast<int>(Rendering::SkyAerosolPreset::Hazy)) << typed;
    }

    // Dragging the slider off Hazy (to 0.45) and back to 0.30 before committing also keeps Hazy.
    rows.AodSlider->SetValueWithoutNotify(0.45f);
    rows.AodSlider->NotifyValueChanging();
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Custom);
    rows.AodSlider->SetValueWithoutNotify(Rendering::SkyAerosol::kHazyOpticalDepth);
    rows.AodSlider->NotifyValueChanging();
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Hazy);
    rows.AodSlider->NotifyValueChanged();
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Hazy);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, Rendering::SkyAerosol::kHazyOpticalDepth);
    EXPECT_EQ(DropdownText(*rows.Preset), "Hazy");
    EXPECT_EQ(rows.Preset->GetSelectedIndex(), static_cast<int>(Rendering::SkyAerosolPreset::Hazy));
}

// Multi-selection tracks each selected sky's own start preset: with a Hazy primary and a Pristine
// extra, typing Pristine's optical depth (0.005328) sets primary to Custom and keeps extra Pristine.
TEST(SkyAerosolRows, MultiSelectOpticalDepthEditKeepsEachSkysStartPreset)
{
    using namespace SkyAerosolRowsTestDetail;
    Components::SkyEnvironment hazy{};
    hazy.AerosolPreset = Rendering::SkyAerosolPreset::Hazy;
    hazy.AerosolOpticalDepth = Rendering::SkyAerosol::kHazyOpticalDepth;
    Components::SkyEnvironment pristine{};
    pristine.AerosolPreset = Rendering::SkyAerosolPreset::Pristine;
    pristine.AerosolOpticalDepth = Rendering::SkyAerosol::kPristineOpticalDepth;
    AerosolRowsHarness rows(AerosolRowsHarness::Options{.PrimarySky = hazy, .SecondarySky = pristine});
    ASSERT_NE(rows.AodField, nullptr);

    TypeIntoField(*rows.AodField, "0.005328");
    PressKey(*rows.AodField, Input::kKeyCode_Enter);
    EXPECT_EQ(rows.Sky(rows.Primary).AerosolPreset, Rendering::SkyAerosolPreset::Custom);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Primary).AerosolOpticalDepth, Rendering::SkyAerosol::kPristineOpticalDepth);
    EXPECT_EQ(rows.Sky(rows.Secondary).AerosolPreset, Rendering::SkyAerosolPreset::Pristine);
    EXPECT_FLOAT_EQ(rows.Sky(rows.Secondary).AerosolOpticalDepth, Rendering::SkyAerosol::kPristineOpticalDepth);
    EXPECT_EQ(DropdownText(*rows.Preset), "Mixed");
}
