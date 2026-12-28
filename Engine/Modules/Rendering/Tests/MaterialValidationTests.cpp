// ValidateMaterialAgainstMeta: which authored keys count as known, which warn, and what the
// warning says. FindIgnoredMaterialKeys: an adapter read the surface does not declare, set to a
// value other than its default, under the keyword that makes the adapter read it.

#include <gtest/gtest.h>

#include "Rendering/Materials/MaterialValidation.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"

#include <array>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

ShaderProperty Declared(const char* name, ShaderPropertyType type, bool hasLane)
{
    ShaderProperty p{};
    p.Name = name;
    p.Type = type;
    p.HasLane = hasLane;
    return p;
}

// An adapter read no producer declares: laneless, origin Adapter, a default.
ShaderProperty AdapterRead(const char* name, ShaderPropertyType type, std::array<float, 4> defaultValue)
{
    ShaderProperty property = Declared(name, type, false);
    property.Origin = ShaderPropertyOrigin::Adapter;
    property.Default = defaultValue;
    return property;
}

// The forward adapter's reads beside one surface declaration (tint), as the
// composer builds them for a surface that declares none of the adapter's names.
std::vector<ShaderProperty> DeclaredSurfaceTable()
{
    return {AdapterRead("alphaCutoff", ShaderPropertyType::Float, {0.5f, 0, 0, 0}),
            AdapterRead("specularIor", ShaderPropertyType::Float, {1.5f, 0, 0, 0}),
            AdapterRead("transmissionColor", ShaderPropertyType::Color, {1, 1, 1, 0}),
            AdapterRead("transmissionWeight", ShaderPropertyType::Float, {0, 0, 0, 0}),
            Declared("tint", ShaderPropertyType::Color, true)};
}

std::vector<std::string> Names(const std::vector<const ShaderProperty*>& properties)
{
    std::vector<std::string> names;
    for (const ShaderProperty* property : properties)
        names.push_back(property->Name);
    return names;
}

std::string Messages(const ValidationReport& r)
{
    std::string out;
    for (const auto& i : r.Issues)
        out += i.Code + ": " + i.Message + "\n";
    return out;
}

} // namespace

TEST(FindIgnoredMaterialKeys, ASetKeyTheSurfaceDoesNotDeclareIsIgnored)
{
    const MaterialPropertyMap properties{
        {"transmissionWeight", 1.0f}, {"specularIor", 1.33f}, {"tint", std::vector<float>{1, 0, 0}}};
    EXPECT_EQ(Names(FindIgnoredMaterialKeys(DeclaredSurfaceTable(), properties, MaterialKeyword::Transmission)),
              (std::vector<std::string>{"specularIor", "transmissionWeight"}));
}

TEST(FindIgnoredMaterialKeys, ASetKeyTheSurfaceDeclaresIsNotIgnored)
{
    std::vector<ShaderProperty> table = DeclaredSurfaceTable();
    for (ShaderProperty& property : table)
    {
        if (property.Name == "transmissionWeight" || property.Name == "specularIor")
        {
            property.Origin = ShaderPropertyOrigin::Surface;
            property.HasLane = true;
        }
    }
    const MaterialPropertyMap properties{{"transmissionWeight", 1.0f}, {"specularIor", 1.33f}};
    EXPECT_TRUE(FindIgnoredMaterialKeys(table, properties, MaterialKeyword::Transmission).empty());
}

TEST(FindIgnoredMaterialKeys, AKeyAtItsDefaultValueIsNotIgnored)
{
    // Within the tolerance a material file's decimal text needs.
    const MaterialPropertyMap properties{
        {"specularIor", 1.5f}, {"transmissionColor", std::vector<float>{1, 1, 1}}, {"alphaCutoff", 0.50001f}};
    EXPECT_TRUE(FindIgnoredMaterialKeys(DeclaredSurfaceTable(), properties, MaterialKeyword::Transmission).empty());
}

TEST(FindIgnoredMaterialKeys, TransmissionKeysCountOnlyUnderTheTransmissionKeyword)
{
    const MaterialPropertyMap properties{
        {"transmissionWeight", 1.0f},
        {"transmissionColor", std::vector<float>{0.6f, 0.9f, 1.0f}},
        {"specularIor", 1.33f}};
    EXPECT_EQ(Names(FindIgnoredMaterialKeys(DeclaredSurfaceTable(), properties, MaterialKeyword::None)),
              (std::vector<std::string>{"specularIor"}));
}

TEST(FindIgnoredMaterialKeys, AlphaCutoffCountsOnlyUnderTheAlphaTestKeyword)
{
    const MaterialPropertyMap properties{{"alphaCutoff", 0.3f}};
    EXPECT_TRUE(FindIgnoredMaterialKeys(DeclaredSurfaceTable(), properties, MaterialKeyword::None).empty());
    EXPECT_EQ(Names(FindIgnoredMaterialKeys(DeclaredSurfaceTable(), properties, MaterialKeyword::AlphaTest)),
              (std::vector<std::string>{"alphaCutoff"}));
}

TEST(FindIgnoredMaterialKeys, ASurfaceWithoutDeclarationsIgnoresNothing)
{
    // Such a surface reads the adapter keys from the material's own lanes.
    std::vector<ShaderProperty> table = DeclaredSurfaceTable();
    table.pop_back();
    const MaterialPropertyMap properties{{"transmissionWeight", 1.0f}, {"specularIor", 1.33f}};
    EXPECT_TRUE(FindIgnoredMaterialKeys(table, properties, MaterialKeyword::Transmission).empty());
}

TEST(FindIgnoredMaterialKeys, VertexModifierDeclarationsOnUndeclaredSurfaceIgnoreNothing)
{
    std::vector<ShaderProperty> table = DeclaredSurfaceTable();
    table.pop_back();
    ShaderProperty modifierProp = Declared("amount", ShaderPropertyType::Float, true);
    modifierProp.Origin = ShaderPropertyOrigin::VertexModifier;
    table.push_back(std::move(modifierProp));

    const MaterialPropertyMap properties{
        {"transmissionWeight", 1.0f}, {"specularIor", 1.33f}, {"alphaCutoff", 0.3f}, {"amount", 0.2f}};
    EXPECT_TRUE(FindIgnoredMaterialKeys(
                    table, properties, MaterialKeyword::Transmission | MaterialKeyword::AlphaTest)
                    .empty());
}

TEST(FindIgnoredMaterialKeys, SurfacePropertyRedeclaredByVertexModifierStillFlagsIgnoredAdapterKeys)
{
    const ShaderPropertyTable built = BuildShaderPropertyTable(
        {ShaderPropertySource{"// @property float alphaCutoff default=0.5\n"
                              "// @property float specularIor default=1.5\n",
                              "adapter_forward.glsl", ShaderPropertyOrigin::Adapter},
         ShaderPropertySource{"// @property float sharedParam default=0.5\n", "surface.glsl",
                              ShaderPropertyOrigin::Surface},
         ShaderPropertySource{"// @property float sharedParam default=0.25\n", "modifier.glsl",
                              ShaderPropertyOrigin::VertexModifier}});
    ASSERT_FALSE(built.Rejected());
    const MaterialPropertyMap properties{{"sharedParam", 0.75f}, {"specularIor", 1.33f}};
    EXPECT_EQ(Names(FindIgnoredMaterialKeys(built.Properties, properties, MaterialKeyword::None)),
              (std::vector<std::string>{"specularIor"}));
}

TEST(MaterialValidation, DeclaredKeysAreKnownAndProduceNoIssues)
{
    ShaderMeta meta{};
    meta.DeclaredProperties.push_back(Declared("tint", ShaderPropertyType::Color, true));
    meta.DeclaredProperties.push_back(Declared("pulseSpeed", ShaderPropertyType::Float, true));

    MaterialValidationInput in{};
    in.properties = {{"tint", std::vector<float>{1, 1, 1}}, {"pulseSpeed", 2.0f}};

    const auto report = ValidateMaterialAgainstMeta(meta, in);
    EXPECT_TRUE(report.Issues.empty()) << Messages(report);
}

TEST(MaterialValidation, AnIgnoredKeyWarnsWithTheDeclareFixIt)
{
    ShaderMeta meta{};
    meta.DeclaredProperties = DeclaredSurfaceTable();

    MaterialValidationInput in{};
    in.properties = {{"tint", std::vector<float>{1, 1, 1}}, {"transmissionWeight", 1.0f}};
    in.materialKeywords = MaterialKeyword::Transmission;
    in.surfaceShader = "water.glsl";

    const auto report = ValidateMaterialAgainstMeta(meta, in);
    ASSERT_EQ(report.Issues.size(), 1u) << Messages(report);
    EXPECT_EQ(report.Issues[0].Code, "IgnoredMaterialProperty");
    EXPECT_EQ(report.Issues[0].Severity, IssueSeverity::Warning);
    EXPECT_EQ(report.Issues[0].Message,
              "The shader uses 0 for \"transmissionWeight\"; the material says 1. "
              "To use the material's value, add this line to water.glsl: // @property float transmissionWeight");
}

TEST(MaterialValidation, AdapterKeysTheShaderDoesNotIgnoreStaySilent)
{
    // The fill's values with transmission off: the shader loses no value.
    ShaderMeta meta{};
    meta.DeclaredProperties = DeclaredSurfaceTable();

    MaterialValidationInput in{};
    in.properties = {{"specularIor", 1.5f},
                     {"transmissionColor", std::vector<float>{1, 1, 1}},
                     {"transmissionWeight", 1.0f}};

    const auto report = ValidateMaterialAgainstMeta(meta, in);
    EXPECT_TRUE(report.Issues.empty()) << Messages(report);
}

TEST(MaterialValidation, UnknownKeySuggestsNearestDeclaredNameNotALanelessOne)
{
    ShaderMeta meta{};
    meta.DeclaredProperties.push_back(Declared("pulseSpeed", ShaderPropertyType::Float, true));
    meta.DeclaredProperties.push_back(AdapterRead("specularIor", ShaderPropertyType::Float, {1.5f, 0, 0, 0}));

    MaterialValidationInput in{};
    in.properties = {{"pulseSpede", 1.0f}, {"specularIol", 1.0f}};

    const auto report = ValidateMaterialAgainstMeta(meta, in);
    ASSERT_EQ(report.Issues.size(), 2u) << Messages(report);
    const std::string all = Messages(report);
    EXPECT_NE(all.find("Unknown key: pulseSpede. Did you mean pulseSpeed?"), std::string::npos) << all;
    EXPECT_EQ(all.find("Did you mean specularIor"), std::string::npos)
        << "a laneless name is not authorable, so it is no typo suggestion\n" << all;
}

// The block never calls a key that turns transmission on unknown: without it the shader reads less.
TEST(MaterialValidation, AKeyThatSwitchesTransmissionOnIsNeverUnknown)
{
    ShaderMeta meta{};
    meta.DeclaredProperties = DeclaredSurfaceTable();

    MaterialValidationInput in{};
    in.properties = {{"tint", std::vector<float>{1, 1, 1}},
                     {"enableTransmission", true},
                     {"enableTransmissionThick", false}};
    in.materialKeywords = MaterialKeyword::Transmission;

    const auto report = ValidateMaterialAgainstMeta(meta, in);
    EXPECT_TRUE(report.Issues.empty()) << Messages(report);
}

// The material parser stores "enableTransmission": 1 as an integer, and only a bool turns transmission on.
TEST(MaterialValidation, ASwitchKeyThatIsNotABoolIsReported)
{
    ShaderMeta meta{};
    meta.DeclaredProperties = DeclaredSurfaceTable();

    MaterialValidationInput in{};
    in.properties = {{"tint", std::vector<float>{1, 1, 1}}, {"enableTransmission", int32_t(1)}};

    const auto report = ValidateMaterialAgainstMeta(meta, in);
    ASSERT_EQ(report.Issues.size(), 1u) << Messages(report);
    EXPECT_EQ(report.Issues[0].Code, "SwitchKeyNotABool");
    EXPECT_EQ(report.Issues[0].Message, "enableTransmission takes true or false; another value counts as false.");
}
