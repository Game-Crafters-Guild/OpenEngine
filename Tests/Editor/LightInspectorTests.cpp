#include <gtest/gtest.h>

#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "InspectorRegistry.h"
#include "Inspectors/LightInspector.h"
#include "Input/KeyCodes.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/LuxText.h"
#include "Rendering/Core/Device.h"
#include "UI/Controls/Checkbox.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

class LightInspectorColorResetTests : public ::testing::TestWithParam<bool>
{
protected:
    ECS::World World;
    Editor::UndoRedoService Undo;
    Editor::EditorChangeNotifications Notifications;
    UIElement Root;
};

TEST_P(LightInspectorColorResetTests, DoubleClickRefreshesTheColorRowWithoutRebuilding)
{
    Components::Light light{};
    light.Type = Components::LightType::Ambient;
    light.Color[0] = 0.25f;
    light.Color[1] = 0.50f;
    light.Color[2] = 0.75f;
    const ECS::EntityHandle entity = World.Create(light).GetHandle();

    RegisterLightInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>();
    ASSERT_NE(inspector, nullptr);
    InspectorContext context{};
    context.Parent = &Root;
    context.World = &World;
    context.Entity = entity;
    context.Undo = GetParam() ? &Undo : nullptr;
    context.ChangeNotifications = &Notifications;
    (*inspector)(context);

    Label* colorLabel = FindLabel(Root, "Color");
    Label* rgbLabel = FindLabel(Root, "(0.25, 0.50, 0.75)");
    ASSERT_NE(colorLabel, nullptr);
    ASSERT_NE(rgbLabel, nullptr);
    UIElement* field = rgbLabel->GetParent();
    ASSERT_NE(field, nullptr);
    ASSERT_EQ(field->GetChildren().size(), 2u);
    UIElement* swatch = field->GetChildren().front().get();
    EXPECT_EQ(swatch->Style().Get(Style::BackgroundColor), 0xFF4080BFu);

    UIEvent firstClick{};
    firstClick.Id = kEventMouseDown;
    firstClick.Button = 0;
    colorLabel->DispatchEvent(firstClick);
    EXPECT_EQ(rgbLabel->GetText(), "(0.25, 0.50, 0.75)");
    EXPECT_FALSE(Undo.CanUndo());

    // The handler measures whole milliseconds and rejects a zero-length interval.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    UIEvent secondClick{};
    secondClick.Id = kEventMouseDown;
    secondClick.Button = 0;
    colorLabel->DispatchEvent(secondClick);

    const auto* reset = World.GetComponent<Components::Light>(entity);
    ASSERT_NE(reset, nullptr);
    EXPECT_FLOAT_EQ(reset->Color[0], 1.0f);
    EXPECT_FLOAT_EQ(reset->Color[1], 1.0f);
    EXPECT_FLOAT_EQ(reset->Color[2], 1.0f);
    EXPECT_EQ(rgbLabel->GetText(), "(1.00, 1.00, 1.00)");
    EXPECT_EQ(swatch->Style().Get(Style::BackgroundColor), 0xFFFFFFFFu);

    if (GetParam())
    {
        ASSERT_EQ(Undo.GetUndoCount(), 1u);
        Undo.Undo();
        const auto* restored = World.GetComponent<Components::Light>(entity);
        ASSERT_NE(restored, nullptr);
        EXPECT_FLOAT_EQ(restored->Color[0], light.Color[0]);
        EXPECT_FLOAT_EQ(restored->Color[1], light.Color[1]);
        EXPECT_FLOAT_EQ(restored->Color[2], light.Color[2]);
        Undo.Redo();
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(entity)->Color[0], 1.0f);
    }
    else
    {
        EXPECT_FALSE(Undo.CanUndo());
    }
}

INSTANTIATE_TEST_SUITE_P(WithAndWithoutUndo, LightInspectorColorResetTests, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? "WithUndo" : "WithoutUndo";
                         });

class LightInspectorColorPickerTests : public ::testing::TestWithParam<bool>
{
protected:
    void SetUp() override
    {
        Components::Light light{};
        light.Type = Components::LightType::Ambient;
        Entity = World.Create(light).GetHandle();
        RegisterLightInspector();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext context{};
        context.Parent = &Root;
        context.World = &World;
        context.Entity = Entity;
        context.Undo = &Undo;
        context.ChangeNotifications = &Notifications;
        context.OpenColorPickerWindow = [this](std::uint32_t, float, ColorPickerCallbacks callbacks)
        {
            Picker = std::move(callbacks);
        };
        (*inspector)(context);
        Label* value = FindLabel(Root, "(1.00, 1.00, 1.00)");
        ASSERT_NE(value, nullptr);
        UIEvent press{};
        press.Id = kEventMouseDown;
        press.Button = 0;
        value->DispatchEvent(press);
        ASSERT_TRUE(Picker.has_value());
    }

    ECS::World World;
    ECS::EntityHandle Entity;
    Editor::UndoRedoService Undo;
    Editor::EditorChangeNotifications Notifications;
    UIElement Root;
    std::optional<ColorPickerCallbacks> Picker;
};

TEST_P(LightInspectorColorPickerTests, ResumesAfterSettlementAndInspectorRebuild)
{
    Picker->onValueChanging(0xFFFF0000u, 1.0f);
    Undo.CommitPendingEdit();
    ASSERT_EQ(Undo.GetUndoCount(), 1u);
    Root.RemoveAllChildren();

    if (GetParam())
    {
        Picker->onApply(0xFF00FF00u, 1.0f);
        Undo.CommitPendingEdit();
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(Entity)->Color[1], 1.0f);
        ASSERT_EQ(Undo.GetUndoCount(), 2u);
        Undo.Undo();
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(Entity)->Color[0], 1.0f);
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(Entity)->Color[1], 0.0f);
        Undo.Redo();
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(Entity)->Color[1], 1.0f);
    }
    else
    {
        Picker->onValueChanging(0xFF00FF00u, 1.0f);
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(Entity)->Color[1], 1.0f);
        Picker->onCancel();
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(Entity)->Color[0], 1.0f);
        EXPECT_FLOAT_EQ(World.GetComponent<Components::Light>(Entity)->Color[1], 0.0f);
        EXPECT_FALSE(Undo.HasPendingEdit());
        ASSERT_EQ(Undo.GetUndoCount(), 1u);
    }
}

INSTANTIATE_TEST_SUITE_P(AfterSave, LightInspectorColorPickerTests, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Apply" : "Cancel"; });

TEST(LightInspectorLayoutTests, TemperatureControlsStaySynchronizedAndCommitOneUndoEntry)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    Editor::EditorChangeNotifications notifications;
    UIElement root;
    Components::Light light{};
    light.UseColorTemperature = true;
    light.ColorTemperature = 6500.0f;
    const ECS::EntityHandle entity = world.Create(light).GetHandle();

    RegisterLightInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>();
    ASSERT_NE(inspector, nullptr);
    InspectorContext context{};
    context.Parent = &root;
    context.World = &world;
    context.Entity = entity;
    context.Undo = &undo;
    context.ChangeNotifications = &notifications;
    (*inspector)(context);

    Label* label = FindLabel(root, "Color Temperature");
    ASSERT_NE(label, nullptr);
    UIElement* row = label->GetParent()->GetParent();
    ASSERT_EQ(row->GetChildren().size(), 2u);
    UIElement* field = row->GetChildren().back().get();
    ASSERT_TRUE(field->HasClass("inspector-field"));
    ASSERT_EQ(field->GetChildren().size(), 2u);
    auto* slider = dynamic_cast<Slider*>(field->GetChildren()[0].get());
    auto* number = dynamic_cast<FloatField*>(field->GetChildren()[1].get());
    ASSERT_NE(slider, nullptr);
    ASSERT_NE(number, nullptr);
    EXPECT_FLOAT_EQ(slider->GetValue(), 6500.0f);
    EXPECT_FLOAT_EQ(number->GetValue(), 6500.0f);
    EXPECT_FALSE(undo.CanUndo());

    slider->SetValue(7000.25f);
    EXPECT_FLOAT_EQ(slider->GetValue(), 7000.0f);
    EXPECT_FLOAT_EQ(number->GetValue(), 7000.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::Light>(entity)->ColorTemperature, 7000.0f);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_FLOAT_EQ(world.GetComponent<Components::Light>(entity)->ColorTemperature, 6500.0f);
    undo.Redo();
    EXPECT_FLOAT_EQ(world.GetComponent<Components::Light>(entity)->ColorTemperature, 7000.0f);
}

TEST(LightInspectorLayoutTests, SkyDrivenIntensityReadoutRefreshesWithoutRebuilding)
{
    ECS::World world;
    UIElement root;
    Components::Light light{};
    light.Intensity = 1000.0f;
    light.IntensityUnit = Components::LightUnit::Lux;
    const ECS::EntityHandle entity = world.Create(light, Components::Transform{}).GetHandle();
    Components::SkyEnvironment sky{};
    sky.SunLight = entity;
    sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Curve;
    world.Create(sky);

    RegisterLightInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>();
    ASSERT_NE(inspector, nullptr);
    std::vector<std::function<void()>> refresh;
    InspectorContext context{};
    context.Parent = &root;
    context.World = &world;
    context.Entity = entity;
    context.GetWorld = [world = &world] { return world; };
    context.SimulationRefreshCallbacks = &refresh;
    (*inspector)(context);

    Label* label = FindLabel(root, "Intensity");
    ASSERT_NE(label, nullptr);
    UIElement* row = label->GetParent()->GetParent();
    ASSERT_EQ(row->GetChildren().size(), 2u);
    UIElement* field = row->GetChildren().back().get();
    ASSERT_TRUE(field->HasClass("inspector-field-inline-action"));
    ASSERT_EQ(field->GetChildren().size(), 2u);
    auto* value = dynamic_cast<Label*>(field->GetChildren()[0].get());
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->GetText(), FormatLux(1000.0f));
    EXPECT_FALSE(value->IsEnabled());
    ASSERT_NE(FindLabel(*field, "set by the sky"), nullptr);
    ASSERT_FALSE(refresh.empty());

    light.Intensity = 2500.0f;
    world.AddComponentImmediate(entity, light);
    for (const auto& update : refresh)
        update();
    EXPECT_EQ(value->GetText(), FormatLux(2500.0f));
    EXPECT_EQ(field->GetChildren()[0].get(), value);
}

TEST(LightInspectorLayoutTests, SkyDrivenLightNoticeStatesCrispDayRuleAndColorRowShowsOwnerOnly)
{
    ECS::World world;
    UIElement root;
    Components::Light light{};
    light.Type = Components::LightType::Directional;
    light.Intensity = 100000.0f;
    light.IntensityUnit = Components::LightUnit::Lux;
    light.Color[0] = 0.72f;
    light.Color[1] = 0.66f;
    light.Color[2] = 0.58f;
    const ECS::EntityHandle entity = world.Create(light, Components::Transform{}).GetHandle();
    Components::SkyEnvironment sky{};
    sky.SunLight = entity;
    sky.SunIlluminanceSource = Components::SkySunIlluminanceSource::Light;
    world.Create(sky);

    RegisterLightInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>();
    ASSERT_NE(inspector, nullptr);
    InspectorContext context{};
    context.Parent = &root;
    context.World = &world;
    context.Entity = entity;
    (*inspector)(context);

    constexpr const char* kExpectedNotice =
        "Sky Environment sets this light's direction and color from the time of day. "
        "Intensity is the overhead sun on a crisp day. The sky's Atmosphere preset makes it weaker or stronger.";
    auto* notice = FindFirst<EditorUI::InspectorNotice>(root);
    ASSERT_NE(notice, nullptr);
    EXPECT_NE(FindLabel(*notice, kExpectedNotice), nullptr);

    UIElement* colorRow = EditorTesting::FindLabelRow(root, "Color");
    ASSERT_NE(colorRow, nullptr);
    ASSERT_EQ(colorRow->GetChildren().size(), 2u);
    UIElement* colorField = colorRow->GetChildren().back().get();
    ASSERT_EQ(colorField->GetChildren().size(), 2u);
    auto* colorValue = dynamic_cast<Label*>(colorField->GetChildren()[1].get());
    ASSERT_NE(colorValue, nullptr);
    EXPECT_EQ(colorValue->GetText(), "set by the sky");
    EXPECT_FALSE(colorValue->IsEnabled());
    EXPECT_EQ(FindLabel(*colorField, "(0.72, 0.66, 0.58)"), nullptr);
}

// A number row of the light inspector that the shared typed rows build, by its label and the value it reads.
struct LightNumberRow
{
    const char* TestName = "";
    const char* Label = "";
    const char* Typed = "";
    double TypedValue = 0.0;
    double (*Read)(const Components::Light& light) = nullptr;
};

double LightIntensity(const Components::Light& light)
{
    return light.Intensity;
}

double LightCascadeCount(const Components::Light& light)
{
    return light.CascadeCount;
}

const LightNumberRow kLightNumberRows[] = {
    {"IntensityFloatRow", "Intensity", "5", 5.0, &LightIntensity},
    {"CascadeCountIntRow", "Cascade Count", "3", 3.0, &LightCascadeCount},
};

// Two directional lights whose values differ in every row, with the first light as the primary entity.
class LightInspectorNumberRowTests : public ::testing::TestWithParam<LightNumberRow>
{
protected:
    void Render()
    {
        for (const uint32_t index : {1u, 2u})
        {
            Components::Light light{};
            light.Type = Components::LightType::Directional;
            light.Intensity = static_cast<float>(index);
            light.CascadeCount = index;
            Entities.push_back(World.Create(light).GetHandle());
            StartValues.push_back(Read(Entities.back()));
        }
        RegisterLightInspector();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext context{};
        context.Parent = &Root;
        context.World = &World;
        context.Entity = Entities.front();
        context.Entities = Entities;
        context.Undo = &Undo;
        (*inspector)(context);

        RowLabel = FindLabel(Root, GetParam().Label);
        ASSERT_NE(RowLabel, nullptr) << "no row " << GetParam().Label;
        TextEditor = FindFirst<TextInput>(*RowLabel->GetParent()->GetParent());
        ASSERT_NE(TextEditor, nullptr);
        Field = TextEditor->GetParent();
        ShownAtStart = TextEditor->GetValue();
    }

    double Read(ECS::EntityHandle entity) const { return GetParam().Read(*World.GetComponent<Components::Light>(entity)); }

    void TearDown() override { InspectorDrag::ClearLabelDragState(); }

    static void Dispatch(UIElement& element, EventId id, float x = 0.0f)
    {
        UIEvent event{};
        event.Id = id;
        event.Button = 0;
        event.X = x;
        element.DispatchEvent(event);
    }

    // Focus as the user gives it: the field selects its whole text, so typed characters replace it.
    void FocusAndType()
    {
        Dispatch(*Field, kEventFocusIn);
        for (const char letter : std::string(GetParam().Typed))
            TextEditor->OnChar(static_cast<unsigned int>(letter));
    }

    ECS::World World;
    Editor::UndoRedoService Undo;
    UIElement Root;
    std::vector<ECS::EntityHandle> Entities;
    std::vector<double> StartValues;
    std::string ShownAtStart;
    Label* RowLabel = nullptr;
    UIElement* Field = nullptr;
    TextInput* TextEditor = nullptr;
};

TEST_P(LightInspectorNumberRowTests, EscapeAfterTypingKeepsEachValueAndAddsNoStep)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    FocusAndType();
    for (const ECS::EntityHandle entity : Entities)
        EXPECT_EQ(Read(entity), GetParam().TypedValue) << "typing previews into every light";

    TextEditor->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    Dispatch(*Field, kEventFocusOut);

    for (std::size_t index = 0; index < Entities.size(); ++index)
        EXPECT_EQ(Read(Entities[index]), StartValues[index]) << "light " << index;
    EXPECT_EQ(TextEditor->GetValue(), ShownAtStart);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

TEST_P(LightInspectorNumberRowTests, ALabelDragThenEscapeKeepsEachValueAndAddsNoStep)
{
    constexpr float kDragDistancePx = 40.0f;
    ASSERT_NO_FATAL_FAILURE(Render());
    Dispatch(*RowLabel, kEventMouseDown);
    Dispatch(*RowLabel, kEventMouseMove, kDragDistancePx);
    ASSERT_EQ(Read(Entities[0]), Read(Entities[1])) << "the drag previews into every light";

    Dispatch(*RowLabel, kEventMouseCancel);

    for (std::size_t index = 0; index < Entities.size(); ++index)
        EXPECT_EQ(Read(Entities[index]), StartValues[index]) << "light " << index;
    EXPECT_EQ(TextEditor->GetValue(), ShownAtStart);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

TEST_P(LightInspectorNumberRowTests, EnterAfterTypingWritesTheValueToEachLightAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    FocusAndType();

    TextEditor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    Dispatch(*Field, kEventFocusOut);

    for (const ECS::EntityHandle entity : Entities)
        EXPECT_EQ(Read(entity), GetParam().TypedValue);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
}

INSTANTIATE_TEST_SUITE_P(EachTypedRowKind, LightInspectorNumberRowTests, ::testing::ValuesIn(kLightNumberRows),
    [](const ::testing::TestParamInfo<LightNumberRow>& info) { return std::string(info.param.TestName); });

enum class SunInspectorBuild
{
    Built,
    NoDevice,
    NoRayQuery,
    NoRenderingLoop,
};

// Builds the inspector of a shadow-casting directional light into `root`, over render services on a headless device
// whose shadow filter is `quality`. With `needsRayQuery`, a device that cannot run the Ray Traced mode builds nothing.
SunInspectorBuild BuildShadowCastingSunInspector(UIElement& root, Engine::Renderer::ShadowFilterQuality quality,
                                                 bool needsRayQuery)
{
    auto& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
    {
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        if (!engine.Initialize(config))
            return SunInspectorBuild::NoRenderingLoop;
    }
    Rendering::DeviceDesc desc{};
#if defined(__APPLE__)
    desc.preferredAPI = Rendering::GraphicsAPI::Metal;
#else
    desc.preferredAPI = Rendering::GraphicsAPI::Vulkan;
#endif
    desc.enableDebugLayer = false;
    desc.enableDynamicRendering = true;
    auto device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return SunInspectorBuild::NoDevice;
    if (needsRayQuery && !device->GetCapabilities().supportsRayQuery)
    {
        device->Shutdown();
        return SunInspectorBuild::NoRayQuery;
    }

    bool loopEnabled = false;
    {
        Engine::Renderer::RenderServices services;
        if (services.Initialize(device.get()))
        {
            services.EnsureFeature<Engine::Renderer::ShadowMapRenderFeature>().SetFilterQuality(quality);
            loopEnabled = engine.EnableRenderingLoop(&services);
        }
        if (loopEnabled)
        {
            ECS::World world;
            Components::Light light{};
            light.Type = Components::LightType::Directional;
            light.CastsShadows = true;
            const ECS::EntityHandle entity = world.Create(light).GetHandle();
            RegisterLightInspector();
            if (InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>())
            {
                InspectorContext context{};
                context.Parent = &root;
                context.World = &world;
                context.Entity = entity;
                (*inspector)(context);
            }
            engine.DisableRenderingLoop();
        }
        services.Shutdown();
    }
    device->Shutdown();
    return loopEnabled ? SunInspectorBuild::Built : SunInspectorBuild::NoRenderingLoop;
}

// The Ray Traced shadow mode softens its mask with the light's Angular Diameter under any filter, so a directional
// light shows the row whenever the device can run that mode, also under a filter that does not read it.
TEST(LightInspectorShadowRowTests, AngularDiameterShowsUnderAnyFilterWhenTheRayTracedModeCanRun)
{
    UIElement root;
    const SunInspectorBuild build =
        BuildShadowCastingSunInspector(root, Engine::Renderer::ShadowFilterQuality::Grid3x3, /*needsRayQuery=*/true);
    if (build == SunInspectorBuild::NoDevice)
        GTEST_SKIP() << "No headless GPU device available";
    if (build == SunInspectorBuild::NoRayQuery)
        GTEST_SKIP() << "The device cannot run the Ray Traced shadow mode";
    ASSERT_EQ(build, SunInspectorBuild::Built) << "the rendering loop did not start over the test's render services";

    ASSERT_NE(FindLabel(root, "Filter Quality"), nullptr) << "the inspector built no shadow rows";
    EXPECT_NE(FindLabel(root, "Angular Diameter (deg)"), nullptr)
        << "a 3x3 Grid PCF light hides Angular Diameter, which the Ray Traced mode reads";
}

// Under the PCSS filter the receiver-plane bias is a boolean row like the light's other ones: the shared toggle row,
// with the switch at the row's end (InspectorDrag::AddToggleRow), and no checkbox.
TEST(LightInspectorShadowRowTests, ThePcssReceiverPlaneBiasRowIsAToggleRow)
{
    UIElement root;
    const SunInspectorBuild build =
        BuildShadowCastingSunInspector(root, Engine::Renderer::ShadowFilterQuality::PCSS, /*needsRayQuery=*/false);
    if (build == SunInspectorBuild::NoDevice)
        GTEST_SKIP() << "No headless GPU device available";
    ASSERT_EQ(build, SunInspectorBuild::Built) << "the rendering loop did not start over the test's render services";

    Label* label = FindLabel(root, "PCSS Receiver Plane Bias");
    ASSERT_NE(label, nullptr) << "the PCSS filter shows no receiver-plane bias row";
    UIElement* row = label->GetParent() ? label->GetParent()->GetParent() : nullptr;
    ASSERT_NE(row, nullptr);
    EXPECT_TRUE(row->HasClass("inspector-toggle-row")) << "the row is not the shared toggle row";
    EXPECT_NE(FindFirst<Toggle>(*row), nullptr) << "the row has no switch";
    EXPECT_EQ(FindFirst<Checkbox>(root), nullptr) << "the Light inspector still builds a checkbox";
}

} // namespace
