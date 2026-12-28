#include <gtest/gtest.h>

#include "Components/Animation/ValueCurve.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "TestTempDir.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
// A built-in schema reads a named value in any case of its ASCII letters. A byte over 127 is not a letter, so a
// name that holds one is not that name.
class BuiltInSchemaNamedValues : public testing::Test
{
  protected:
    void SetUp() override { Scene::EnsureBuiltInSchemasRegistered(); }

    // Applies `property = value` of the schema `component` to a new entity, which Applied then reads.
    bool Apply(std::string_view component, std::string_view property, std::string_view value)
    {
        m_Entity = m_World.CreateEntity();
        const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(component);
        EXPECT_NE(schema, nullptr) << component;
        std::string error;
        return schema && schema->ApplyProperty(m_World, m_Entity, m_Context, property, value, &error);
    }

    template <class Component>
    const Component& Applied()
    {
        const Component* component = m_World.GetComponent<Component>(m_Entity);
        EXPECT_NE(component, nullptr);
        static const Component kNone{};
        return component ? *component : kNone;
    }

  private:
    ECS::World m_World;
    ECS::EntityHandle m_Entity{};
    Scene::SceneReadContext m_Context{};
};

TEST_F(BuiltInSchemaNamedValues, ASkyCurveModeReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("SkyEnvironment", "groundbrightnesscurvemode", "CUBICBEZIER"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().GroundBrightnessShapeMode,
              Components::SkyScalarCurveShapeMode::CubicBezier);
    ASSERT_TRUE(Apply("SkyEnvironment", "groundbrightnesscurvemode", "\"Bezier\""));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().GroundBrightnessShapeMode,
              Components::SkyScalarCurveShapeMode::CubicBezier);
    EXPECT_FALSE(Apply("SkyEnvironment", "groundbrightnesscurvemode", "CUBIC\xC9" "BEZIER"));
}

TEST_F(BuiltInSchemaNamedValues, ASunIlluminanceSourceReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("SkyEnvironment", "sunilluminancesource", "CURVE"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().SunIlluminanceSource, Components::SkySunIlluminanceSource::Curve);
    ASSERT_TRUE(Apply("SkyEnvironment", "sunilluminancesource", "\"cUrVe\""));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().SunIlluminanceSource, Components::SkySunIlluminanceSource::Curve);
    ASSERT_TRUE(Apply("SkyEnvironment", "sunilluminancesource", "CURV\xC9"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().SunIlluminanceSource, Components::SkySunIlluminanceSource::Light);
}

TEST_F(BuiltInSchemaNamedValues, ASunPathReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("SkyEnvironment", "sunpath", "CUSTOM"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().SunPath, Components::SkySunPathKind::Custom);
    ASSERT_TRUE(Apply("SkyEnvironment", "sunpath", "CUST\xD6M"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().SunPath, Components::SkySunPathKind::Earth);
}

TEST_F(BuiltInSchemaNamedValues, ASkyAerosolPresetReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("SkyEnvironment", "aerosolpreset", "PRISTINE"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().AerosolPreset, Rendering::SkyAerosolPreset::Pristine);
    EXPECT_FLOAT_EQ(Applied<Components::SkyEnvironment>().AerosolOpticalDepth,
                    Rendering::SkyAerosol::kPristineOpticalDepth);
    ASSERT_TRUE(Apply("SkyEnvironment", "aerosolpreset", "\"cRiSpDaY\""));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().AerosolPreset, Rendering::SkyAerosolPreset::CrispDay);
    ASSERT_TRUE(Apply("SkyEnvironment", "aerosolpreset", "typicalday"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().AerosolPreset, Rendering::SkyAerosolPreset::TypicalDay);
    ASSERT_TRUE(Apply("SkyEnvironment", "aerosolpreset", "HAZY"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().AerosolPreset, Rendering::SkyAerosolPreset::Hazy);
    ASSERT_TRUE(Apply("SkyEnvironment", "aerosolpreset", "Custom"));
    EXPECT_EQ(Applied<Components::SkyEnvironment>().AerosolPreset, Rendering::SkyAerosolPreset::Custom);
    EXPECT_FALSE(Apply("SkyEnvironment", "aerosolpreset", "HAZ\xC9"));
    EXPECT_FALSE(Apply("SkyEnvironment", "aerosolpreset", "Smoggy"));
}

TEST_F(BuiltInSchemaNamedValues, AValueCurveShapeModeReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("ValueCurve", "shapemode", "CUBICBEZIER"));
    EXPECT_EQ(Applied<Components::ValueCurve>().ShapeMode, Components::ValueCurveShapeMode::CubicBezier);
    EXPECT_FALSE(Apply("ValueCurve", "shapemode", "BEZI\xC9R"));
}

// A built-in easing name with separators is read without them: a byte that is not an ASCII letter or digit, a byte
// over 127 too, is dropped before the compare.
TEST_F(BuiltInSchemaNamedValues, AValueCurveEasingNameReadsInAnyAsciiCaseWithSeparators)
{
    ASSERT_TRUE(Apply("ValueCurve", "builtineasing", "quad_in_out"));
    EXPECT_EQ(Applied<Components::ValueCurve>().BuiltinEasing, Math::TweenEasing::QuadInOut);
    ASSERT_TRUE(Apply("ValueCurve", "builtineasing", "QUAD \xC9IN OUT"));
    EXPECT_EQ(Applied<Components::ValueCurve>().BuiltinEasing, Math::TweenEasing::QuadInOut);
}

TEST_F(BuiltInSchemaNamedValues, AValueCurveTargetReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("ValueCurve", "target", "TRANSFORMPOSITIONX"));
    EXPECT_EQ(Applied<Components::ValueCurve>().Target, Components::ValueCurveTarget::TransformPositionX);
    EXPECT_FALSE(Apply("ValueCurve", "target", "transformPosition\xD8"));
}

// An unknown target name is refused, leaves the stored target unchanged, and lists every valid name.
TEST_F(BuiltInSchemaNamedValues, AValueCurveTargetRejectsPostProcessExposureAndListsValidTargets)
{
    constexpr std::string_view kExpectedError =
        "ValueCurve.target must be one of: none, transformPositionX, transformPositionY, transformPositionZ, "
        "transformScaleX, transformScaleY, transformScaleZ, lightIntensity, postProcessWeight";

    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("ValueCurve");
    ASSERT_NE(schema, nullptr);

    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(entity.IsValid());

    const Scene::SceneReadContext readContext{};
    std::string error;
    ASSERT_TRUE(schema->ApplyProperty(world, entity, readContext, "target", "postProcessWeight", &error)) << error;

    constexpr auto kRejectedInputs = std::to_array<std::string_view>({
        "postProcessExposure",
        "postprocessexposure",
        "POSTPROCESSEXPOSURE",
        "\"postProcessExposure\"",
        "notATarget",
    });
    for (const std::string_view rejected : kRejectedInputs)
    {
        error.clear();
        EXPECT_FALSE(schema->ApplyProperty(world, entity, readContext, "target", rejected, &error)) << rejected;
        EXPECT_EQ(world.GetComponent<Components::ValueCurve>(entity)->Target,
                  Components::ValueCurveTarget::PostProcessWeight)
            << rejected;
        EXPECT_EQ(error, kExpectedError) << rejected;
    }

    EXPECT_FALSE(schema->ApplyProperty(world, entity, readContext, "target", "postProcessExposure", nullptr));
    EXPECT_EQ(world.GetComponent<Components::ValueCurve>(entity)->Target,
              Components::ValueCurveTarget::PostProcessWeight);
}

// Every valid target saves as its canonical name and loads back in canonical, upper, and quoted form.
TEST_F(BuiltInSchemaNamedValues, AValueCurveTargetRoundTripsEveryValidNameAndWritesInvalidAsNone)
{
    struct ExpectedTarget
    {
        Components::ValueCurveTarget Target;
        std::string_view Name;
        std::string_view Label;
    };
    constexpr auto kExpectedTargets = std::to_array<ExpectedTarget>({
        {Components::ValueCurveTarget::None, "none", "None"},
        {Components::ValueCurveTarget::TransformPositionX, "transformPositionX", "Transform · Position · X"},
        {Components::ValueCurveTarget::TransformPositionY, "transformPositionY", "Transform · Position · Y"},
        {Components::ValueCurveTarget::TransformPositionZ, "transformPositionZ", "Transform · Position · Z"},
        {Components::ValueCurveTarget::TransformScaleX, "transformScaleX", "Transform · Scale · X"},
        {Components::ValueCurveTarget::TransformScaleY, "transformScaleY", "Transform · Scale · Y"},
        {Components::ValueCurveTarget::TransformScaleZ, "transformScaleZ", "Transform · Scale · Z"},
        {Components::ValueCurveTarget::LightIntensity, "lightIntensity", "Light · Intensity"},
        {Components::ValueCurveTarget::PostProcessWeight, "postProcessWeight", "Post Process · Blend Weight"},
    });

    const ECS::FieldInfo* targetField =
        ECS::ComponentFieldRegistry::FindField(ECS::GetComponentTypeId<Components::ValueCurve>(), "Target");
    ASSERT_NE(targetField, nullptr);
    ASSERT_EQ(targetField->EnumNames.size(), kExpectedTargets.size());
    for (std::size_t index = 0; index < kExpectedTargets.size(); ++index)
    {
        EXPECT_EQ(targetField->EnumNames[index].Value, static_cast<std::int64_t>(kExpectedTargets[index].Target));
        EXPECT_TRUE(EqualsIgnoreCase(targetField->EnumNames[index].Name, kExpectedTargets[index].Name));
        EXPECT_EQ(targetField->EnumNames[index].Label, kExpectedTargets[index].Label);
    }

    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("ValueCurve");
    ASSERT_NE(schema, nullptr);

    constexpr std::string_view kTargetPrefix = "ValueCurve.target = ";
    for (const ExpectedTarget& expected : kExpectedTargets)
    {
        ECS::World world;
        const ECS::EntityHandle savedEntity = world.CreateEntity();
        Components::ValueCurve curve{};
        curve.Target = expected.Target;
        world.AddComponentImmediate(savedEntity, curve);

        std::vector<std::string> lines;
        schema->Serialize(world, savedEntity, Scene::SceneWriteContext::ForWorld(world), lines);
        const auto targetLine = std::find_if(lines.begin(), lines.end(), [kTargetPrefix](const std::string& line)
                                             { return line.starts_with(kTargetPrefix); });
        ASSERT_NE(targetLine, lines.end()) << expected.Name;
        const std::string writtenName = targetLine->substr(kTargetPrefix.size());
        EXPECT_EQ(writtenName, expected.Name);

        const std::string upperName = ToUpperAscii(writtenName);
        const std::string quotedName = "\"" + writtenName + "\"";
        for (const std::string& input : {writtenName, upperName, quotedName})
        {
            const ECS::EntityHandle loadedEntity = world.CreateEntity();
            std::string error;
            ASSERT_TRUE(schema->ApplyProperty(world, loadedEntity, Scene::SceneReadContext{}, "target", input, &error))
                << input << ": " << error;
            EXPECT_EQ(world.GetComponent<Components::ValueCurve>(loadedEntity)->Target, expected.Target) << input;
        }
    }

    ECS::World outOfRangeWorld;
    const ECS::EntityHandle invalidEntity = outOfRangeWorld.CreateEntity();
    Components::ValueCurve invalidCurve{};
    invalidCurve.Target = static_cast<Components::ValueCurveTarget>(kExpectedTargets.size());
    outOfRangeWorld.AddComponentImmediate(invalidEntity, invalidCurve);

    std::vector<std::string> invalidLines;
    schema->Serialize(outOfRangeWorld, invalidEntity, Scene::SceneWriteContext::ForWorld(outOfRangeWorld), invalidLines);
    const auto invalidLine = std::find_if(invalidLines.begin(), invalidLines.end(),
                                          [kTargetPrefix](const std::string& line)
                                          { return line.starts_with(kTargetPrefix); });
    ASSERT_NE(invalidLine, invalidLines.end());
    EXPECT_EQ(invalidLine->substr(kTargetPrefix.size()), "none");
}

// A scene file with postProcessExposure keeps loading, records the skip with the valid target list,
// and preserves the authored line.
TEST_F(BuiltInSchemaNamedValues, AValueCurveSceneLoadRecordsAndPreservesRefusedTarget)
{
    constexpr std::string_view kExpectedError =
        "ValueCurve.target must be one of: none, transformPositionX, transformPositionY, transformPositionZ, "
        "transformScaleX, transformScaleY, transformScaleZ, lightIntensity, postProcessWeight";

    const TestUtils::ScopedTempDir tempDir(TestUtils::MakeUniqueTempDirectory("value_curve_target"));
    const std::filesystem::path scenePath = tempDir.Path() / "refused_target.scene";
    {
        std::ofstream output(scenePath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output.is_open());
        output << "[scene name=\"RefusedValueCurveTarget\" version=1]\n\n"
               << "[entity id=\"curve\"]\n"
               << "ValueCurve.loop = true\n"
               << "ValueCurve.target = postProcessExposure\n";
        ASSERT_TRUE(output.good());
    }

    ECS::World world;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ASSERT_EQ(readResult.Degradation.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& skip = readResult.Degradation.skips.front();
    EXPECT_EQ(skip.component, "ValueCurve");
    EXPECT_EQ(skip.field, "target");
    EXPECT_EQ(skip.entityId, "curve");
    EXPECT_TRUE(skip.preserved);
    EXPECT_EQ(skip.message, kExpectedError);

    int curveCount = 0;
    world.Query<ECS::Read<Components::ValueCurve>>().Each(
        [&curveCount](const Components::ValueCurve& curve)
        {
            ++curveCount;
            EXPECT_TRUE(curve.Loop);
            EXPECT_EQ(curve.Target, Components::ValueCurveTarget::None);
        });
    EXPECT_EQ(curveCount, 1);
}

TEST_F(BuiltInSchemaNamedValues, AValueCurveCustomCurveReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("ValueCurve", "curve", "CUSTOM"));
    EXPECT_EQ(Applied<Components::ValueCurve>().ShapeMode, Components::ValueCurveShapeMode::CubicBezier);
    ASSERT_TRUE(Apply("ValueCurve", "curve", "CUST\xD6M"));
    EXPECT_EQ(Applied<Components::ValueCurve>().ShapeMode, Components::ValueCurveShapeMode::KeyCurve);
}
} // namespace
