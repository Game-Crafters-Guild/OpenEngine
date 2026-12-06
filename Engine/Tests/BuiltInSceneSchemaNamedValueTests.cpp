#include <gtest/gtest.h>

#include "Components/Animation/ValueCurve.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"

#include <string>
#include <string_view>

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

TEST_F(BuiltInSchemaNamedValues, AValueCurveCustomCurveReadsInAnyAsciiCase)
{
    ASSERT_TRUE(Apply("ValueCurve", "curve", "CUSTOM"));
    EXPECT_EQ(Applied<Components::ValueCurve>().ShapeMode, Components::ValueCurveShapeMode::CubicBezier);
    ASSERT_TRUE(Apply("ValueCurve", "curve", "CUST\xD6M"));
    EXPECT_EQ(Applied<Components::ValueCurve>().ShapeMode, Components::ValueCurveShapeMode::KeyCurve);
}
} // namespace
