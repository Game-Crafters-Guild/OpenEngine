#include "InspectorRegistry.h"
#include "Inspectors/AtmosphericCloudLayerInspector.h"
#include "Inspectors/EditWindows/EntityEditWindows.h"
#include "Inspectors/PostProcessEffects/BloomEffectInspector.h"
#include "Inspectors/PostProcessEffects/ColorFilterEffectInspector.h"
#include "Inspectors/PostProcessEffects/FilmSimulationEffectInspector.h"
#include "Inspectors/PostProcessEffects/HeightFogEffectInspector.h"
#include "Inspectors/PostProcessEffects/VolumetricFogEffectInspector.h"
#include "Inspectors/PostProcessEffects/VhsEffectInspector.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Panels/ColorPicker.h"

#include "Components/Rendering/PostProcessEffects/AtmosphericCloudLayer.h"
#include "Components/Rendering/PostProcessEffects/BloomEffect.h"
#include "Components/Rendering/PostProcessEffects/ColorFilterEffect.h"
#include "Components/Rendering/PostProcessEffects/FilmSimulationEffect.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Components/Rendering/PostProcessEffects/VolumetricFogEffect.h"
#include "Components/Rendering/PostProcessEffects/VhsEffect.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/Color.h"
#include "Types/StringId.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
using Bloom = Components::BloomEffect;
using Filter = Components::ColorFilterEffect;
using Cloud = Components::AtmosphericCloudLayer;
using Film = Components::FilmSimulationEffect;
using HeightFog = Components::HeightFogEffect;
using VolumeFog = Components::VolumetricFogEffect;
using Vhs = Components::VhsEffect;

constexpr std::uint32_t kRed = 0xFFFF0000u;
constexpr std::uint32_t kGreen = 0xFF00FF00u;
constexpr std::uint32_t kBlue = 0xFF0000FFu;
constexpr std::uint32_t kMixedColor = 0xFF33FF99u;
constexpr float kOtherValue = 0.25f;

// An effect color is a ColorLinear or three floats.
template<typename TColor>
void SetWhite(TColor& color)
{
    if constexpr (std::is_same_v<TColor, ColorLinear>)
        color.r = color.g = color.b = 1.0f;
    else
        color[0] = color[1] = color[2] = 1.0f;
}

template<typename TColor>
ColorLinear ToColorLinear(const TColor& color)
{
    if constexpr (std::is_same_v<TColor, ColorLinear>)
        return {color.r, color.g, color.b};
    else
        return {color[0], color[1], color[2]};
}

template<typename TComponent, auto TColor>
ECS::EntityHandle CreateComponent(ECS::World& world)
{
    TComponent component{};
    SetWhite(component.*TColor);
    if constexpr (std::is_same_v<TComponent, Bloom>)
    {
        component.DepthVeilEnabled = true;
        component.LensDirtEnabled = true;
    }
    if constexpr (std::is_same_v<TComponent, HeightFog>)
    {
        component.ColorMode = Components::HeightFogColorMode::FixedColor;
        component.FogGlowEnabled = true;
    }
    if constexpr (std::is_same_v<TComponent, VolumeFog>)
        component.FogGlowEnabled = true;
    return world.Create(Components::Transform{}, component).GetHandle();
}

template<typename TComponent, auto TColor>
ColorLinear ReadColor(const ECS::World& world, ECS::EntityHandle entity)
{
    return ToColorLinear(world.GetComponent<TComponent>(entity)->*TColor);
}

template<typename TComponent, auto TMember>
void SetOtherValue(ECS::World& world, ECS::EntityHandle entity)
{
    world.GetComponentForWrite<TComponent>(entity)->*TMember = kOtherValue;
}

template<typename TComponent, auto TMember>
float ReadOtherValue(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<TComponent>(entity)->*TMember;
}

struct PickerCase
{
    const char* Name;
    const char* Row;
    ECS::ComponentTypeId Inspected;
    void (*Register)();
    ECS::EntityHandle (*Create)(ECS::World&);
    ColorLinear (*Read)(const ECS::World&, ECS::EntityHandle);
    void (*SetOther)(ECS::World&, ECS::EntityHandle);
    float (*ReadOther)(const ECS::World&, ECS::EntityHandle);
    float Intensity;
};

template<typename TComponent, auto TColor, auto TOther>
PickerCase MakePickerCase(const char* name, const char* row, void (*registerInspector)(), float intensity)
{
    return {name, row, ECS::GetComponentTypeId<TComponent>(), registerInspector, CreateComponent<TComponent, TColor>,
            ReadColor<TComponent, TColor>, SetOtherValue<TComponent, TOther>, ReadOtherValue<TComponent, TOther>,
            intensity};
}

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

Label* FindColorValue(UIElement& row)
{
    for (const auto& field : row.GetChildren())
        if (field->HasClass("inspector-field"))
            for (const auto& control : field->GetChildren())
                if (auto* label = dynamic_cast<Label*>(control.get()); label && label->HasClass("inspector-text"))
                    return label;
    return nullptr;
}

class InspectorEffectColorPickerTests : public ::testing::TestWithParam<PickerCase>
{
protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }

    void SetUp() override
    {
        GetParam().Register();
        Entity = GetParam().Create(World);
        BuildInspector(true);
    }

    void BuildInspector(bool withUndo)
    {
        Root.RemoveAllChildren();
        InspectorContext context{};
        context.Parent = &Root;
        context.World = &World;
        context.Entity = Entity;
        context.Undo = withUndo ? &Undo : nullptr;
        context.OpenColorPickerWindow = [this](std::uint32_t argb, float intensity, ColorPickerCallbacks callbacks)
        {
            OpenedArgb = argb;
            OpenedIntensity = intensity;
            Editor::EditWindowScope* scope = callbacks.scope;
            Callbacks = scope->Bind(std::move(callbacks));
        };
        EditWindows.Serve(context);
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector(GetParam().Inspected);
        ASSERT_NE(inspector, nullptr);
        (*inspector)(context);
    }

    void OpenPicker(std::uint32_t expectedArgb = 0xFFFFFFFFu, float expectedIntensity = 1.0f)
    {
        Label* name = FindLabel(Root, GetParam().Row);
        ASSERT_NE(name, nullptr);
        UIElement* row = InspectorUI::RowOfControl(name);
        ASSERT_NE(row, nullptr);
        Label* value = FindColorValue(*row);
        ASSERT_NE(value, nullptr);
        UIEvent press{};
        press.Id = kEventMouseDown;
        press.Button = 0;
        value->DispatchEvent(press);
        ASSERT_TRUE(Callbacks);
        EXPECT_EQ(OpenedArgb, expectedArgb);
        EXPECT_FLOAT_EQ(OpenedIntensity, expectedIntensity);
    }

    void ExpectColor(float red, float green, float blue)
    {
        const ColorLinear actual = GetParam().Read(World, Entity);
        EXPECT_FLOAT_EQ(actual.r, red);
        EXPECT_FLOAT_EQ(actual.g, green);
        EXPECT_FLOAT_EQ(actual.b, blue);
    }

    ECS::World World;
    ECS::EntityHandle Entity{};
    Editor::UndoRedoService Undo;
    Editor::EntityEditWindows EditWindows;
    UIElement Root;
    std::optional<ColorPickerCallbacks> Callbacks;
    std::uint32_t OpenedArgb = 0;
    float OpenedIntensity = 0.0f;
};

TEST_P(InspectorEffectColorPickerTests, PreviewAndApplyResumeAfterRepeatedSettlementAndInspectorRebuild)
{
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    const float intensity = GetParam().Intensity;
    Callbacks->onValueChanging(kRed, intensity);
    Undo.CommitPendingEdit();
    Undo.MarkSaved(&World);
    BuildInspector(true);
    Callbacks->onValueChanging(kGreen, intensity);
    EXPECT_FALSE(Undo.IsAtSavedRevision(&World));
    Undo.CommitPendingEdit();
    Callbacks->onApply(kBlue, intensity);
    ASSERT_EQ(Undo.GetUndoCount(), 3u);
    ExpectColor(0.0f, 0.0f, intensity);
    Undo.Undo();
    ExpectColor(0.0f, intensity, 0.0f);
    Undo.Undo();
    ExpectColor(intensity, 0.0f, 0.0f);
    EXPECT_TRUE(Undo.IsAtSavedRevision(&World));
    Undo.Redo();
    Undo.Redo();
    ExpectColor(0.0f, 0.0f, intensity);
}

// The color picker stays open while another scene opens, and a person clicks in it.
TEST_P(InspectorEffectColorPickerTests, AnOpenPickerLeavesTheEffectOfAnotherScene)
{
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    Callbacks->onValueChanging(kRed, GetParam().Intensity);
    Undo.Clear();
    World.Clear();
    ASSERT_EQ(GetParam().Create(World), Entity) << "control: the other scene gives the handle to its own effect";
    Callbacks->onValueChanging(kGreen, GetParam().Intensity);
    Callbacks->onApply(kBlue, GetParam().Intensity);
    ExpectColor(1.0f, 1.0f, 1.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

TEST_P(InspectorEffectColorPickerTests, CancelRestoresTheSavedColorAndKeepsLaterComponentFields)
{
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    const float intensity = GetParam().Intensity;
    Callbacks->onValueChanging(kRed, intensity);
    Undo.CommitPendingEdit();
    Undo.MarkSaved(&World);
    GetParam().SetOther(World, Entity);
    Callbacks->onValueChanging(kGreen, intensity);
    Callbacks->onCancel();
    ExpectColor(intensity, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(GetParam().ReadOther(World, Entity), kOtherValue);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_TRUE(Undo.IsAtSavedRevision(&World));
}

TEST_P(InspectorEffectColorPickerTests, ApplyResumesAfterSavingAnUnchangedPicker)
{
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    Undo.CommitPendingEdit();
    Undo.MarkSaved(&World);
    Callbacks->onApply(kGreen, GetParam().Intensity);
    ASSERT_EQ(Undo.GetUndoCount(), 1u);
    Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f);
}

TEST_P(InspectorEffectColorPickerTests, PreviewAndApplyWorkWithoutAnUndoService)
{
    BuildInspector(false);
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    Callbacks->onValueChanging(kRed, GetParam().Intensity);
    ExpectColor(GetParam().Intensity, 0.0f, 0.0f);
    Callbacks->onApply(kBlue, GetParam().Intensity);
    ExpectColor(0.0f, 0.0f, GetParam().Intensity);
}

TEST_P(InspectorEffectColorPickerTests, CancelingAnUnchangedReopenedPickerPreservesThePreviousApply)
{
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    const float intensity = GetParam().Intensity;
    Callbacks->onApply(kMixedColor, intensity);
    BuildInspector(true);
    OpenPicker(kMixedColor, intensity);
    Callbacks->onCancel();
    ExpectColor(0.2f * intensity, intensity, 0.6f * intensity);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f);
    Undo.Redo();
    ExpectColor(0.2f * intensity, intensity, 0.6f * intensity);
}

TEST_P(InspectorEffectColorPickerTests, CancelingAReopenedPreviewRestoresTheAppliedColor)
{
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    const float intensity = GetParam().Intensity;
    Callbacks->onApply(kRed, intensity);
    BuildInspector(true);
    OpenPicker(kRed, intensity);
    Callbacks->onValueChanging(kBlue, intensity);
    ExpectColor(0.0f, 0.0f, intensity);
    Callbacks->onCancel();
    ExpectColor(intensity, 0.0f, 0.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f);
    Undo.Redo();
    ExpectColor(intensity, 0.0f, 0.0f);
}

INSTANTIATE_TEST_SUITE_P(EffectRows, InspectorEffectColorPickerTests, ::testing::Values(
    MakePickerCase<Bloom, &Bloom::Tint, &Bloom::Intensity>("BloomTint", "Tint", RegisterBloomEffectInspector, 1.0f),
    MakePickerCase<Bloom, &Bloom::DepthVeilTint, &Bloom::Intensity>("BloomVeilTint", "Veil Tint", RegisterBloomEffectInspector, 1.0f),
    MakePickerCase<Bloom, &Bloom::LensDirtVignetteColor, &Bloom::Intensity>("BloomVignette", "Vignette Color", RegisterBloomEffectInspector, 1.0f),
    MakePickerCase<Filter, &Filter::Color, &Filter::Intensity>("ColorFilter", "Color", RegisterColorFilterEffectInspector, 1.0f),
    MakePickerCase<Cloud, &Cloud::CloudColor, &Cloud::SkyFill>("AtmosphericCloud", "Cloud Color", RegisterAtmosphericCloudLayerInspector, 2.0f),
    MakePickerCase<Film, &Film::HalationTint, &Film::HalationIntensity>("FilmHalation", "Halation Tint", RegisterFilmSimulationEffectInspector, 2.0f),
    MakePickerCase<HeightFog, &HeightFog::Emissive, &HeightFog::Density>("HeightFogEmissive", "Emissive", RegisterHeightFogEffectInspector, 2.0f),
    MakePickerCase<HeightFog, &HeightFog::GradientLowColor, &HeightFog::Density>("HeightFogGradientLow", "Gradient Low", RegisterHeightFogEffectInspector, 2.0f),
    MakePickerCase<HeightFog, &HeightFog::GradientHighColor, &HeightFog::Density>("HeightFogGradientHigh", "Gradient High", RegisterHeightFogEffectInspector, 2.0f),
    MakePickerCase<HeightFog, &HeightFog::SunColor, &HeightFog::Density>("HeightFogSun", "Sun Color", RegisterHeightFogEffectInspector, 2.0f),
    MakePickerCase<HeightFog, &HeightFog::FogGlowTint, &HeightFog::Density>("HeightFogGlow", "Tint", RegisterHeightFogEffectInspector, 2.0f),
    MakePickerCase<VolumeFog, &VolumeFog::Albedo, &VolumeFog::Density>("VolumeFogAlbedo", "Albedo", RegisterVolumetricFogEffectInspector, 2.0f),
    MakePickerCase<VolumeFog, &VolumeFog::Emission, &VolumeFog::Density>("VolumeFogEmission", "Emission", RegisterVolumetricFogEffectInspector, 2.0f),
    MakePickerCase<VolumeFog, &VolumeFog::SunScatteringTint, &VolumeFog::Density>("VolumeFogSun", "Sun Tint", RegisterVolumetricFogEffectInspector, 2.0f),
    MakePickerCase<VolumeFog, &VolumeFog::AmbientScatteringTint, &VolumeFog::Density>("VolumeFogAmbient", "Ambient Tint", RegisterVolumetricFogEffectInspector, 2.0f),
    MakePickerCase<VolumeFog, &VolumeFog::GradientLowTint, &VolumeFog::Density>("VolumeFogGradientLow", "Gradient Low", RegisterVolumetricFogEffectInspector, 2.0f),
    MakePickerCase<VolumeFog, &VolumeFog::GradientHighTint, &VolumeFog::Density>("VolumeFogGradientHigh", "Gradient High", RegisterVolumetricFogEffectInspector, 2.0f),
    MakePickerCase<VolumeFog, &VolumeFog::FogGlowTint, &VolumeFog::Density>("VolumeFogGlow", "Tint", RegisterVolumetricFogEffectInspector, 2.0f),
    MakePickerCase<Vhs, &Vhs::DateBurnColor, &Vhs::Intensity>("VhsDateBurn", "Date Burn Color", RegisterVhsEffectInspector, 1.0f),
    MakePickerCase<Vhs, &Vhs::OverlayColor, &Vhs::Intensity>("VhsTransport", "Transport Color", RegisterVhsEffectInspector, 1.0f)),
    [](const ::testing::TestParamInfo<PickerCase>& parameter) { return parameter.param.Name; });

// The rows whose effect renders a color of any brightness.
class InspectorBrightEffectColorTests : public InspectorEffectColorPickerTests
{
};

TEST_P(InspectorBrightEffectColorTests, ABrightColorOpensThePickerAtItsBrightnessAndKeepsItWithAnotherHue)
{
    OpenPicker();
    ASSERT_TRUE(Callbacks);
    const float intensity = GetParam().Intensity;
    Callbacks->onApply(kRed, intensity);
    ExpectColor(intensity, 0.0f, 0.0f);
    BuildInspector(true);
    OpenPicker(kRed, intensity);
    Callbacks->onApply(kGreen, OpenedIntensity);
    ExpectColor(0.0f, intensity, 0.0f);
}

// The picker as its window wires it: each change is a preview, and the Apply button ends the session.
TEST_P(InspectorBrightEffectColorTests, ADraggedAndATypedBrightnessAreOneUndoStepEach)
{
    const auto openWindow = [this](ColorPicker& picker)
    {
        ColorPickerValue value = ColorPickerValueFromArgb(OpenedArgb);
        value.intensity = OpenedIntensity;
        picker.SetValue(value);
        picker.SetOnChange([this](const ColorPickerValue& changed)
                           { Callbacks->onValueChanging(ColorPickerValueToArgb(changed), changed.intensity); });
    };
    const auto apply = [this](const ColorPicker& picker)
    { Callbacks->onApply(ColorPickerValueToArgb(picker.GetValue()), picker.GetValue().intensity); };

    OpenPicker();
    ASSERT_TRUE(Callbacks);
    ColorPicker dragged;
    openWindow(dragged);
    std::vector<Slider*> sliders;
    EditorTesting::CollectAll<Slider>(dragged, sliders);
    ASSERT_EQ(sliders.size(), 2u);
    for (const float place : {2.0f, 3.0f, 4.0f})
        sliders[1]->SetValue(place);
    apply(dragged);
    ExpectColor(4.0f, 4.0f, 4.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 1u) << "a drag is not one step";

    BuildInspector(true);
    OpenPicker(0xFFFFFFFFu, 4.0f);
    ColorPicker typed;
    openWindow(typed);
    auto* field = dynamic_cast<FloatField*>(typed.FindById(HashStringId("colorpicker-hdr-value")));
    ASSERT_NE(field, nullptr);
    field->OnFocusChanged(true);
    auto* input = FindFirst<TextInput>(*field);
    ASSERT_NE(input, nullptr);
    input->OnKey(Input::kKeyCode_A, Input::kModControl, nullptr);
    for (const char letter : std::string("146"))
        input->OnChar(static_cast<unsigned char>(letter));
    input->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    apply(typed);
    ExpectColor(146.0f, 146.0f, 146.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 2u) << "a typed number is not one step";

    Undo.Undo();
    ExpectColor(4.0f, 4.0f, 4.0f);
    Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f);
}

INSTANTIATE_TEST_SUITE_P(EffectRows, InspectorBrightEffectColorTests, ::testing::Values(
    MakePickerCase<Film, &Film::HalationTint, &Film::HalationIntensity>("FilmHalation", "Halation Tint", RegisterFilmSimulationEffectInspector, 40.0f),
    MakePickerCase<HeightFog, &HeightFog::Emissive, &HeightFog::Density>("HeightFogEmissive", "Emissive", RegisterHeightFogEffectInspector, 40.0f),
    MakePickerCase<VolumeFog, &VolumeFog::Emission, &VolumeFog::Density>("VolumeFogEmission", "Emission", RegisterVolumetricFogEffectInspector, 40.0f)),
    [](const ::testing::TestParamInfo<PickerCase>& parameter) { return parameter.param.Name; });

// The same inspector build, for the number rows of an effect section.
class InspectorEffectSliderRowTests : public InspectorEffectColorPickerTests
{
};

TEST_P(InspectorEffectSliderRowTests, EscapeInAVolumetricFogSliderBoxPutsTheSliderBackAndAddsNoStep)
{
    const float start = World.GetComponent<VolumeFog>(Entity)->DepthDistribution;
    UIElement* row = InspectorUI::RowOfControl(FindLabel(Root, "Depth Distribution"));
    ASSERT_NE(row, nullptr);
    auto* slider = FindFirst<Slider>(*row);
    auto* box = FindFirst<FloatField>(*row);
    ASSERT_NE(slider, nullptr);
    ASSERT_NE(box, nullptr);
    auto* text = FindFirst<TextInput>(*box);
    ASSERT_NE(text, nullptr);
    text->OnFocusChanged(true);
    text->OnKey(Input::kKeyCode_A, Input::kModControl, nullptr);
    text->OnChar(static_cast<unsigned int>('3'));
    ASSERT_FLOAT_EQ(slider->GetValue(), 3.0f) << "typing previews into the slider";

    text->OnKey(Input::kKeyCode_Escape, 0, nullptr);

    EXPECT_FLOAT_EQ(World.GetComponent<VolumeFog>(Entity)->DepthDistribution, start);
    EXPECT_FLOAT_EQ(slider->GetValue(), start);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

INSTANTIATE_TEST_SUITE_P(EffectRows, InspectorEffectSliderRowTests, ::testing::Values(
    MakePickerCase<VolumeFog, &VolumeFog::Albedo, &VolumeFog::Density>("VolumeFog", "Albedo", RegisterVolumetricFogEffectInspector, 2.0f)),
    [](const ::testing::TestParamInfo<PickerCase>& parameter) { return parameter.param.Name; });
} // namespace
