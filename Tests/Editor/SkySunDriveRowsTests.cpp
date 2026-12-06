// The sky inspector's drive set as an author meets it: a "Custom illuminance curve" switch, and the
// switch for the light's colour shown only under the curve, where the colour is the author's to choose;
// from the light the sky always sets it, so no switch is shown for it. Turning the curve on is the
// same undo step as before.

#include <gtest/gtest.h>

#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Sky/SkySun/SkySunDriveRows.h"
#include "UI/Controls/EnumField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include "AssetCore/GUID.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Scripting/ScriptsConfig.h"

#include <cmath>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr const char* kSkyDrivesSunLight = "Sky drives sun light";
constexpr const char* kCustomCurve = "Custom illuminance curve";
constexpr const char* kSkySetsColor = "Sky sets the light's color";

// The text of the first label under `node`, or empty.
std::string FirstLabelText(UIElement& node)
{
    for (const auto& child : node.GetChildren())
    {
        if (auto* label = dynamic_cast<Label*>(child.get()))
            return label->GetText();
        const std::string found = FirstLabelText(*child);
        if (!found.empty())
            return found;
    }
    return {};
}

// The inspector row whose label reads `text`, or null.
UIElement* RowOf(UIElement& node, const std::string& text)
{
    for (const auto& child : node.GetChildren())
    {
        if (child->HasClass("inspector-row") && FirstLabelText(*child) == text)
            return child.get();
        if (UIElement* found = RowOf(*child, text))
            return found;
    }
    return nullptr;
}

template <typename TControl>
TControl* ControlUnder(UIElement& node)
{
    for (const auto& child : node.GetChildren())
    {
        if (auto* control = dynamic_cast<TControl*>(child.get()))
            return control;
        if (TControl* found = ControlUnder<TControl>(*child))
            return found;
    }
    return nullptr;
}

class SkySunDriveRowsTests : public ::testing::Test
{
  protected:
    ECS::World World;
    Editor::UndoRedoService Undo;
    UIElement Root;
    ECS::EntityHandle Sky;

    // A sky linked to a directional light it drives (or to none), with its illuminance from `source`,
    // and its rows.
    void Build(Components::SkySunIlluminanceSource source, bool linked = true)
    {
        const ECS::EntityHandle light = World.CreateEntity();
        Components::Light directional{};
        directional.Type = Components::LightType::Directional;
        World.AddComponentImmediate(light, directional);
        World.AddComponentImmediate(light, Components::Transform{});
        Components::SkyEnvironment authored{};
        authored.SunLight = linked ? light : ECS::EntityHandle{};
        authored.TimeOfDayDrivesSunLight = true;
        authored.SunIlluminanceSource = source;
        Sky = World.CreateEntity();
        World.AddComponentImmediate(Sky, authored);
        InspectorContext ctx{};
        ctx.Parent = &Root;
        ctx.World = &World;
        ctx.Entity = Sky;
        ctx.Undo = &Undo;
        ctx.GetWorld = [this] { return &World; };
        AddSkySunDriveRows(&Root, ctx);
        if (source == Components::SkySunIlluminanceSource::Curve)
            AddSkySunCurveRows(&Root, ctx, {}, std::make_shared<bool>(false));
    }
};

// The editor's engine with a rendering loop over render services that have no device: the sky system
// publishes its settings there, and the inspector's rows read them through EngineCore.
class SkySunCurvePlayheadTests : public ::testing::Test
{
  protected:
    std::filesystem::path Workspace;
    ECS::World World;
    UIElement Root;
    std::vector<std::function<void()>> FrameRefreshes;
    Engine::Renderer::RenderServices Render;
    Engine::Renderer::SkyEnvironmentSystem Sky{&Render};

    void SetUp() override
    {
        Workspace = std::filesystem::temp_directory_path() / ("sky-sun-playhead-" + GUID::Generate().ToString());
        std::filesystem::create_directories(Workspace / "Assets");
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore& engine = EngineCore::GetInstance();
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "SkySunCurvePlayheadTests";
        config.WorkspaceDirectory = Workspace.string();
        config.AssetDirectory = "Assets";
        ASSERT_TRUE(engine.Initialize(config));
        ASSERT_TRUE(engine.EnableRenderingLoop(&Render));
    }

    void TearDown() override
    {
        EngineCore::GetInstance().DisableRenderingLoop();
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(Workspace, ec);
    }
};

float FieldValue(UIElement& root, const char* label)
{
    UIElement* row = RowOf(root, label);
    FloatField* field = row ? ControlUnder<FloatField>(*row) : nullptr;
    return field ? field->GetValue() : -1.0f;
}
} // namespace

TEST_F(SkySunDriveRowsTests, FromTheLightTheColourSwitchIsNotShown)
{
    Build(Components::SkySunIlluminanceSource::Light);
    UIElement* curveRow = RowOf(Root, kCustomCurve);
    ASSERT_NE(curveRow, nullptr) << "the custom curve is a switch of its own";
    Toggle* curveSwitch = ControlUnder<Toggle>(*curveRow);
    ASSERT_NE(curveSwitch, nullptr);
    EXPECT_FALSE(curveSwitch->GetValue());
    EXPECT_TRUE(curveSwitch->IsEnabled());
    EXPECT_EQ(RowOf(Root, kSkySetsColor), nullptr) << "from the light the sky always sets the colour";
    EXPECT_EQ(ControlUnder<EnumField<Components::SkySunIlluminanceSource>>(Root), nullptr)
        << "no dropdown in the drive set";
}

TEST_F(SkySunDriveRowsTests, UnderTheCurveTheColourIsTheAuthorsSwitch)
{
    Build(Components::SkySunIlluminanceSource::Curve);
    UIElement* colourRow = RowOf(Root, kSkySetsColor);
    ASSERT_NE(colourRow, nullptr) << "under the curve the colour is a choice";
    Toggle* colour = ControlUnder<Toggle>(*colourRow);
    ASSERT_NE(colour, nullptr);
    EXPECT_TRUE(colour->GetValue()) << "on by default";
    EXPECT_TRUE(colour->IsEnabled());
    UIElement* curveRow = RowOf(Root, kCustomCurve);
    ASSERT_NE(curveRow, nullptr);
    EXPECT_TRUE(ControlUnder<Toggle>(*curveRow)->GetValue());
}

TEST_F(SkySunDriveRowsTests, TurningTheCurveOnIsOneUndoStep)
{
    Build(Components::SkySunIlluminanceSource::Light);
    UIElement* curveRow = RowOf(Root, kCustomCurve);
    ASSERT_NE(curveRow, nullptr);
    Toggle* curveSwitch = ControlUnder<Toggle>(*curveRow);
    ASSERT_NE(curveSwitch, nullptr);
    curveSwitch->SetValue(true);
    EXPECT_EQ(World.GetComponent<Components::SkyEnvironment>(Sky)->SunIlluminanceSource,
              Components::SkySunIlluminanceSource::Curve);
    Undo.Undo();
    EXPECT_EQ(World.GetComponent<Components::SkyEnvironment>(Sky)->SunIlluminanceSource,
              Components::SkySunIlluminanceSource::Light);
}

// The curve opens with no key selected: Hour and Value read the curve at the playhead, greyed, and
// take no input until a click selects a key.
TEST_F(SkySunDriveRowsTests, TheCurveOpensWithNoKeySelected)
{
    Build(Components::SkySunIlluminanceSource::Curve);
    for (const char* label : {"Hour", "Value"})
    {
        UIElement* row = RowOf(Root, label);
        ASSERT_NE(row, nullptr) << label;
        FloatField* field = ControlUnder<FloatField>(*row);
        ASSERT_NE(field, nullptr) << label;
        EXPECT_FALSE(field->IsEnabled()) << label << " takes input with no key selected";
        EXPECT_FALSE(ControlUnder<Label>(*row)->IsEnabled()) << label << "'s label reads as editable";
    }
}

// A row the sky cannot use (no light to drive) reads as disabled: its label greys with its control.
TEST_F(SkySunDriveRowsTests, ARowWithNoLightToDriveGreysItsLabel)
{
    Build(Components::SkySunIlluminanceSource::Light, false);
    UIElement* curveRow = RowOf(Root, kCustomCurve);
    ASSERT_NE(curveRow, nullptr);
    Label* label = ControlUnder<Label>(*curveRow);
    ASSERT_NE(label, nullptr);
    EXPECT_FALSE(ControlUnder<Toggle>(*curveRow)->IsEnabled());
    EXPECT_FALSE(label->IsEnabled()) << "the label of a disabled row keeps its enabled colour";

    // With no light linked the drive has nothing to drive, beside a card that says the sky follows a light.
    UIElement* driveRow = RowOf(Root, kSkyDrivesSunLight);
    ASSERT_NE(driveRow, nullptr);
    EXPECT_FALSE(ControlUnder<Toggle>(*driveRow)->IsEnabled()) << "the drive reads as live with no light linked";
}

// While the sky follows a light, the illuminance curve's playhead stands at the hour the sky publishes
// for that light, not at the stored hour (midnight here).
TEST_F(SkySunCurvePlayheadTests, ThePlayheadStandsAtTheFollowedLightsHour)
{
    const ECS::EntityHandle light = World.CreateEntity();
    Components::Light directional{};
    directional.Type = Components::LightType::Directional;
    World.AddComponentImmediate(light, directional);
    // Shines along +Z turned 62 degrees about +X: the sun stands 62 degrees up toward -Z.
    const Components::Transform pose = Components::Transform::FromTRS(
        Mathematics::WorldPosition{}, Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(1.0f, 0.0f, 0.0f), 1.0821f),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    World.AddComponentImmediate(light, pose);
    Components::WorldTransform posed{};
    posed.Basis = pose.Basis;
    posed.Version = 1u;
    World.AddComponentImmediate(light, posed);
    Components::SkyEnvironment midnight{};
    midnight.TimeOfDayHours = 0.0f;
    midnight.SunIlluminanceSource = Components::SkySunIlluminanceSource::Curve;
    const ECS::EntityHandle sky = World.CreateEntity();
    World.AddComponentImmediate(sky, midnight);
    Sky.Update(World, 0.0f);

    const auto* rendered = Render.GetFeature<Engine::Renderer::SkyRenderFeature>();
    ASSERT_TRUE(rendered && rendered->HasActiveSettings());
    const float lightsHour = rendered->GetSettings().timeOfDayHours;
    ASSERT_GT(std::abs(lightsHour), 1.0f) << "the light's hour is not the stored midnight";

    InspectorContext ctx{};
    ctx.Parent = &Root;
    ctx.World = &World;
    ctx.Entity = sky;
    ctx.GetWorld = [this] { return &World; };
    ctx.FrameRefreshCallbacks = &FrameRefreshes;
    AddSkySunCurveRows(&Root, ctx, {}, std::make_shared<bool>(false));
    EXPECT_FLOAT_EQ(FieldValue(Root, "Hour"), lightsHour) << "when the row is built";
    ASSERT_FALSE(FrameRefreshes.empty());
    for (const auto& refresh : FrameRefreshes)
        refresh();
    EXPECT_FLOAT_EQ(FieldValue(Root, "Hour"), lightsHour) << "after a frame refresh";
}
