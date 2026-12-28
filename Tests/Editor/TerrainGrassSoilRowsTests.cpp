// Grass inspector rows for blade angles, tint and light blend heights, ground darkening and soil color.
//
// BOUNDARY: the inspector is built in process over a live World with a stub colour picker, and
// events go through UIElement::DispatchEvent, as in TerrainGrassRootColorRowTests. Hit-testing,
// UIManager routing and the native picker window are not covered.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Terrain/TerrainInspector.h"

#include "Components/Terrain/TerrainGrass.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Angle.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <optional>
#include <string>

using namespace GameEngine;
using Components::TerrainGrass;

namespace
{

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

class TerrainGrassSoilRowsTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void Build(const TerrainGrass& grass)
    {
        RegisterTerrainInspector();
        entity = world.Create(grass).GetHandle();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<TerrainGrass>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext ctx;
        ctx.Parent = &parent;
        ctx.World = &world;
        ctx.Entity = entity;
        ctx.Undo = &undo;
        ctx.OpenColorPickerWindow = [this](std::uint32_t argb, float, ColorPickerCallbacks callbacks)
        {
            openedArgb = argb;
            picker = std::move(callbacks);
        };
        (*inspector)(ctx);
    }

    // The float field of the row whose label reads `text`: the row is the label's cell's parent.
    FloatField* RowField(const std::string& text)
    {
        Label* label = FindLabel(parent, text);
        if (!label || !label->GetParent() || !label->GetParent()->GetParent())
            return nullptr;
        return FindFirst<FloatField>(*label->GetParent()->GetParent());
    }

    void ExpectHeightEdit(const char* label, float TerrainGrass::*height)
    {
        Build(TerrainGrass{});
        const float initial = Grass().*height;
        FloatField* field = RowField(label);
        ASSERT_NE(field, nullptr);
        field->OnFocusChanged(true);
        TextInput* input = FindFirst<TextInput>(*field);
        ASSERT_NE(input, nullptr);
        input->SetValue("");
        for (const char c : std::string("0.6"))
            input->OnChar(static_cast<unsigned int>(c));
        input->OnKey(Input::kKeyCode_Enter, 0, nullptr);
        EXPECT_FLOAT_EQ(field->GetValue(), 0.6f);
        EXPECT_FLOAT_EQ(Grass().*height, 0.6f);
        EXPECT_EQ(Grass().Preset, Components::TerrainGrassPreset::Custom);
        ASSERT_EQ(undo.GetUndoCount(), 1u);
        undo.Undo();
        EXPECT_FLOAT_EQ(Grass().*height, initial);
        EXPECT_EQ(Grass().Preset, Components::TerrainGrassPreset::Meadow);
    }

    const TerrainGrass& Grass() const { return *world.GetComponent<TerrainGrass>(entity); }

    ECS::World world{nullptr};
    ECS::EntityHandle entity{};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    std::optional<ColorPickerCallbacks> picker;
    std::uint32_t openedArgb = 0;
};

TEST_F(TerrainGrassSoilRowsTest, GrassOffersOnlyItsResponseToWind)
{
    Build(TerrainGrass{});
    EXPECT_NE(FindLabel(parent, "Wind Volumes set the direction, speed and gusts. Without one, the air is still."), nullptr);
    for (const auto* name : {"Wind Direction (deg)", "Gust Speed", "Gust Scale", "Wind Seed"})
        EXPECT_EQ(FindLabel(parent, name), nullptr) << name;
    for (const auto* name : {"Wind Strength", "Resting Lean", "Flutter Amount", "Flutter Speed"})
    {
        ASSERT_NE(RowField(name), nullptr) << name;
        EXPECT_TRUE(RowField(name)->IsEnabledInHierarchy()) << name;
    }
}

TEST_F(TerrainGrassSoilRowsTest, LightBlendHeightAcceptsALeadingZeroAndUndoesTheEdit)
{
    ExpectHeightEdit("Light Blend Height", &TerrainGrass::LightBlendHeight);
}

TEST_F(TerrainGrassSoilRowsTest, GroundTintHeightAcceptsALeadingZeroAndUndoesTheEdit)
{
    ExpectHeightEdit("Ground Tint Height", &TerrainGrass::GroundTintHeight);
}

TEST_F(TerrainGrassSoilRowsTest, BladeAnglesRoundOnlyTheDisplayedDegrees)
{
    const TerrainGrass initial{};
    Build(initial);
    const auto checkAngle = [this](const char* label, const char* display, float radians)
    {
        FloatField* field = RowField(label);
        ASSERT_NE(field, nullptr);
        TextInput* input = FindFirst<TextInput>(*field);
        ASSERT_NE(input, nullptr);
        EXPECT_EQ(input->GetValue(), display) << label;
        field->OnFocusChanged(true);
        field->OnFocusChanged(false);
        EXPECT_FLOAT_EQ(field->GetValue(), Mathematics::ToDegrees(radians)) << label;
    };
    checkAngle("Blade Tilt (deg)", "14.3", initial.BladeTilt);
    checkAngle("Blade Bend (deg)", "20.1", initial.BladeBend);
    checkAngle("Tuft Fan (deg)", "14.3", initial.TuftFan);
    EXPECT_EQ(Grass().BladeTilt, initial.BladeTilt);
    EXPECT_EQ(Grass().BladeBend, initial.BladeBend);
    EXPECT_EQ(Grass().TuftFan, initial.TuftFan);
    EXPECT_EQ(Grass().Preset, initial.Preset);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

TEST_F(TerrainGrassSoilRowsTest, TuftFanEditsDegreesAndUndoesTheAngleAndPresetTogether)
{
    const TerrainGrass initial{};
    Build(initial);
    FloatField* field = RowField("Tuft Fan (deg)");
    ASSERT_NE(field, nullptr);
    field->SetValue(30.0f);
    field->NotifyValueChanging();
    field->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Grass().TuftFan, Mathematics::ToRadians(30.0f));
    EXPECT_EQ(Grass().Preset, Components::TerrainGrassPreset::Custom);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_FLOAT_EQ(Grass().TuftFan, initial.TuftFan);
    EXPECT_EQ(Grass().Preset, initial.Preset);
}

TEST_F(TerrainGrassSoilRowsTest, DarkenGroundShowsThePercentAndWritesTheFraction)
{
    TerrainGrass grass{};
    grass.GroundDarkening = 0.55f;
    Build(grass);
    FloatField* field = RowField("Darken Ground");
    ASSERT_NE(field, nullptr) << "the grass settings show no Darken Ground row";
    EXPECT_FLOAT_EQ(field->GetValue(), 55.0f);
    field->SetValue(30.0f);
    field->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Grass().GroundDarkening, 0.30f);
    field->SetValue(250.0f);
    field->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Grass().GroundDarkening, 1.0f) << "Darken Ground left its 0 to 100% range";
}

TEST_F(TerrainGrassSoilRowsTest, TheSoilColorRowOpensAtTheSoilAndApplyAuthorsIt)
{
    Build(TerrainGrass{});
    Label* caption = FindLabel(parent, "Soil");
    ASSERT_NE(caption, nullptr) << "the grass settings show no Soil Color swatch";
    UIEvent e{};
    e.Id = kEventMouseDown;
    e.Button = 0;
    e.Target = caption;
    e.CurrentTarget = caption;
    caption->DispatchEvent(e);
    ASSERT_TRUE(picker.has_value()) << "the Soil caption did not open the picker";
    EXPECT_EQ(openedArgb, TerrainGrass{}.SoilColor);
    picker->onApply(0xFF203040u, 1.0f);
    EXPECT_EQ(Grass().SoilColor, 0xFF203040u);
}

} // namespace
