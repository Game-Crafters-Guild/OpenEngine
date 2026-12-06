// visibleIf is the one piece of the declared-property inspector that is a small
// language: `name`, `name=value`, `name!=value`, resolved against the declared
// properties and then the document's own alphaMode / lightingModel. Getting it
// wrong hides an editable value with no error anywhere, so the rules are pinned
// here rather than left to a screenshot.

#include <gtest/gtest.h>

#include "Mathematics/Vector4.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"

#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

Rendering::ShaderPropertyTable Table()
{
    return Rendering::BuildShaderPropertyTable(
        {{"// @property bool  enableFresnel default=true\n"
          "// @property float fresnelPower  default=3 range=0,16 visibleIf=enableFresnel\n"
          "// @property enum  blendMode     values=Add,Multiply,Screen default=1\n"
          "// @property float amount        default=0.25\n",
          "surface.glsl", Rendering::ShaderPropertyOrigin::Surface}});
}

MaterialDocument Doc()
{
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.lightingModel = "StandardPBR";
    doc.alphaMode = MaterialAlphaMode::Opaque;
    return doc;
}

} // namespace

TEST(DeclaredPropertyValue, AnEmptyExpressionIsNoCondition)
{
    const Rendering::ShaderPropertyTable table = Table();
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("", table, Doc()));
}

TEST(DeclaredPropertyValue, ABareNameFollowsTheBoolItNames)
{
    const Rendering::ShaderPropertyTable table = Table();
    MaterialDocument doc = Doc();
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("enableFresnel", table, doc))
        << "the declared default is true, so the row shows before anything is authored";
    doc.properties["enableFresnel"] = false;
    EXPECT_FALSE(Rendering::EvaluateVisibleIf("enableFresnel", table, doc));
}

TEST(DeclaredPropertyValue, AnEnumComparesAgainstItsLabelNotItsIndex)
{
    const Rendering::ShaderPropertyTable table = Table();
    MaterialDocument doc = Doc();
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("blendMode=Multiply", table, doc)) << "default is index 1";
    EXPECT_FALSE(Rendering::EvaluateVisibleIf("blendMode=Add", table, doc));
    doc.properties["blendMode"] = static_cast<int32_t>(2);
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("blendMode=Screen", table, doc));
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("blendMode!=Multiply", table, doc));
}

TEST(DeclaredPropertyValue, ComparisonIsCaseInsensitive)
{
    const Rendering::ShaderPropertyTable table = Table();
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("blendMode=multiply", table, Doc()));
}

TEST(DeclaredPropertyValue, DocumentFieldsResolveWhenNoPropertyOwnsTheName)
{
    const Rendering::ShaderPropertyTable table = Table();
    MaterialDocument doc = Doc();
    EXPECT_FALSE(Rendering::EvaluateVisibleIf("alphaMode=Mask", table, doc));
    doc.alphaMode = MaterialAlphaMode::Mask;
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("alphaMode=Mask", table, doc));
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("lightingModel=StandardPBR", table, doc));
    EXPECT_FALSE(Rendering::EvaluateVisibleIf("lightingModel=Unlit", table, doc));
}

// Hiding a row the author cannot reach is worse than showing one that
// does nothing, so an expression naming nothing shows the row.
TEST(DeclaredPropertyValue, AnUnknownNameShowsTheRow)
{
    const Rendering::ShaderPropertyTable table = Table();
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("noSuchProperty", table, Doc()));
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("noSuchProperty=1", table, Doc()));
}

TEST(DeclaredPropertyValue, AFloatComparesByItsPrintedValue)
{
    const Rendering::ShaderPropertyTable table = Table();
    MaterialDocument doc = Doc();
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("amount=0.25", table, doc));
    doc.properties["amount"] = 0.5f;
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("amount!=0.25", table, doc));
    EXPECT_TRUE(Rendering::EvaluateVisibleIf("amount", table, doc)) << "non-zero is truthy";
    doc.properties["amount"] = 0.0f;
    EXPECT_FALSE(Rendering::EvaluateVisibleIf("amount", table, doc));
}

TEST(DeclaredPropertyValue, ReadDeclaredValueFallsBackToTheDeclaredDefault)
{
    const Rendering::ShaderPropertyTable table = Table();
    const Rendering::ShaderProperty* power = table.Find("fresnelPower");
    ASSERT_NE(power, nullptr);

    MaterialDocument doc = Doc();
    Mathematics::Vector4 value;
    EXPECT_FALSE(Rendering::ReadDeclaredValue(doc.properties, *power, value)) << "nothing authored";
    EXPECT_FLOAT_EQ(value[0], 3.0f);

    doc.properties["fresnelPower"] = 7.5f;
    EXPECT_TRUE(Rendering::ReadDeclaredValue(doc.properties, *power, value));
    EXPECT_FLOAT_EQ(value[0], 7.5f);
}

// A document written against a wider declaration than the surface now has must
// not write past the property's components.
TEST(DeclaredPropertyValue, AnOverlongAuthoredVectorIsClampedToTheDeclaredWidth)
{
    const Rendering::ShaderPropertyTable table = Rendering::BuildShaderPropertyTable(
        {{"// @property vec2 scrollSpeed default=0,0.2\n", "surface.glsl",
          Rendering::ShaderPropertyOrigin::Surface}});
    const Rendering::ShaderProperty* scroll = table.Find("scrollSpeed");
    ASSERT_NE(scroll, nullptr);

    MaterialDocument doc = Doc();
    doc.properties["scrollSpeed"] = std::vector<float>{1.0f, 2.0f, 3.0f, 4.0f};
    Mathematics::Vector4 value(9.0f, 9.0f, 9.0f, 9.0f);
    EXPECT_TRUE(Rendering::ReadDeclaredValue(doc.properties, *scroll, value));
    EXPECT_FLOAT_EQ(value[0], 1.0f);
    EXPECT_FLOAT_EQ(value[1], 2.0f);
    EXPECT_FLOAT_EQ(value[2], 0.0f) << "the declared default's third component, not the document's";
}
