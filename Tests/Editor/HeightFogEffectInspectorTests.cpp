#include <gtest/gtest.h>

#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Input/KeyCodes.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/PostProcessEffects/HeightFogEffectInspector.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <string>

namespace
{
namespace HeightFogEffectInspectorTest
{

using namespace GameEngine;
using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

void TypeAndCommit(FloatField& field, const std::string& text)
{
    field.OnFocusChanged(true);
    TextInput* editor = FindFirst<TextInput>(field);
    ASSERT_NE(editor, nullptr);
    editor->SetValue("");
    for (const char letter : text)
        editor->OnChar(static_cast<unsigned char>(letter));
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
}

// Smooth Length accepts 0 for a hard distance-fog start and clamps negative input to 0.
TEST(HeightFogEffectInspectorTests, SmoothLengthAcceptsZeroAndClampsNegativesToZero)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    Editor::EditorChangeNotifications notifications;
    Components::HeightFogEffect fog{};
    fog.SmoothLength = 150.0f;
    const ECS::EntityHandle entity = world.Create(fog).GetHandle();

    RegisterHeightFogEffectInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::HeightFogEffect>();
    ASSERT_NE(inspector, nullptr);

    UIElement root;
    InspectorContext context{};
    context.Parent = &root;
    context.World = &world;
    context.Entity = entity;
    context.Undo = &undo;
    context.ChangeNotifications = &notifications;
    (*inspector)(context);

    Label* label = FindLabel(root, "Smooth Length");
    ASSERT_NE(label, nullptr);
    UIElement* row = InspectorUI::RowOfControl(label);
    ASSERT_NE(row, nullptr);
    FloatField* field = FindFirst<FloatField>(*row);
    ASSERT_NE(field, nullptr);
    ASSERT_FLOAT_EQ(field->GetValue(), 150.0f);

    // Negative input from a non-zero initial value clamps to 0.
    TypeAndCommit(*field, "-5");
    EXPECT_FLOAT_EQ(world.GetComponent<Components::HeightFogEffect>(entity)->SmoothLength, 0.0f);
    EXPECT_FLOAT_EQ(field->GetValue(), 0.0f);

    // Move to a positive value before testing an explicit 0 commit.
    TypeAndCommit(*field, "25");
    ASSERT_FLOAT_EQ(world.GetComponent<Components::HeightFogEffect>(entity)->SmoothLength, 25.0f);
    ASSERT_FLOAT_EQ(field->GetValue(), 25.0f);

    TypeAndCommit(*field, "0");
    EXPECT_FLOAT_EQ(world.GetComponent<Components::HeightFogEffect>(entity)->SmoothLength, 0.0f);
    EXPECT_FLOAT_EQ(field->GetValue(), 0.0f);

    // Move back to a positive value before verifying negative clamping again.
    TypeAndCommit(*field, "25");
    ASSERT_FLOAT_EQ(world.GetComponent<Components::HeightFogEffect>(entity)->SmoothLength, 25.0f);
    ASSERT_FLOAT_EQ(field->GetValue(), 25.0f);

    TypeAndCommit(*field, "-5");
    EXPECT_FLOAT_EQ(world.GetComponent<Components::HeightFogEffect>(entity)->SmoothLength, 0.0f);
    EXPECT_FLOAT_EQ(field->GetValue(), 0.0f);
}

// One fog in Fixed Color and, when asked for, a sky whose clock runs, with the fog's inspector built over them.
struct FixedColorFogFixture
{
    ECS::World World;
    Editor::UndoRedoService Undo;
    Editor::EditorChangeNotifications Notifications;
    ECS::EntityHandle Fog{};
    UIElement Root;

    FixedColorFogFixture(bool doesTheSunMove, bool useTimeOfDay = false)
    {
        Components::HeightFogEffect fog{};
        fog.ColorMode = Components::HeightFogColorMode::FixedColor;
        fog.UseTimeOfDay = useTimeOfDay;
        Fog = World.Create(fog).GetHandle();
        Components::SkyEnvironment sky{};
        sky.AnimateTimeOfDay = doesTheSunMove;
        World.Create(sky);

        RegisterHeightFogEffectInspector();
        InspectorContext context{};
        context.Parent = &Root;
        context.World = &World;
        context.Entity = Fog;
        context.Undo = &Undo;
        context.ChangeNotifications = &Notifications;
        (*InspectorRegistry::Get().TryGetComponentInspector<Components::HeightFogEffect>())(context);
    }

    const Components::HeightFogEffect& Effect() { return *World.GetComponent<Components::HeightFogEffect>(Fog); }
};

// The numbers of the fog's own light are scene values, so the row says how much light they are.
TEST(HeightFogEffectInspectorTests, TheEmissiveRowShowsItsLuminanceInNits)
{
    FixedColorFogFixture fixture(false);
    // The default color has a luminance of 0.5316, and 1.0 is 203 nits.
    const std::string expected = std::string("(0.48, 0.54, 0.60) · 108") + kNoBreakSpace + "nits";
    EXPECT_NE(FindLabel(fixture.Root, expected), nullptr);
}

TEST(HeightFogEffectInspectorTests, AFixedColorUnderAMovingSunSaysSoAndOffersSkyHorizon)
{
    FixedColorFogFixture fixture(true);
    auto* notice = FindFirst<EditorUI::InspectorNotice>(fixture.Root);
    ASSERT_NE(notice, nullptr) << "nothing says that the fixed color does not follow the sun";
    auto* action = FindFirst<Button>(*notice);
    ASSERT_NE(action, nullptr);

    UIEvent click{};
    click.Id = kEventButtonClick;
    action->DispatchEvent(click);
    EXPECT_EQ(fixture.Effect().ColorMode, Components::HeightFogColorMode::SkyHorizon);
    ASSERT_EQ(fixture.Undo.GetUndoCount(), 1u);
    fixture.Undo.Undo();
    EXPECT_EQ(fixture.Effect().ColorMode, Components::HeightFogColorMode::FixedColor);
}

TEST(HeightFogEffectInspectorTests, AFixedColorHasNoNoticeUnderAStillSunOrWithTheTimeOfDayLooks)
{
    FixedColorFogFixture still(false);
    EXPECT_EQ(FindFirst<EditorUI::InspectorNotice>(still.Root), nullptr);
    FixedColorFogFixture looks(true, true);
    EXPECT_EQ(FindFirst<EditorUI::InspectorNotice>(looks.Root), nullptr);
}

} // namespace HeightFogEffectInspectorTest
} // namespace
