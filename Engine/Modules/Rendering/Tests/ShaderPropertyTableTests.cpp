// Declared material properties: `// @property <type> <name> ["Display"] key=value flags`
// parsed by ParseDeclaredProperties and packed by BuildShaderPropertyTable. Grammar,
// greedy first-fit lane packing, the adapter/surface/vertex-modifier union and the
// error cases are pinned here; the composer's GE_Props emission is pinned in
// ShaderComposerPropertyEmissionTests.

#include <gtest/gtest.h>

#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/LegacyMaterialLanes.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Rendering/Materials/Shader/ShaderPropertyTableCache.h"

#include <cctype>
#include <clocale>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

ShaderPropertySource Surface(const std::string& text, const char* file = "surface.glsl")
{
    return ShaderPropertySource{text, file, ShaderPropertyOrigin::Surface};
}

ShaderPropertySource Adapter(const std::string& text)
{
    return ShaderPropertySource{text, "adapter_forward.glsl", ShaderPropertyOrigin::Adapter};
}

ShaderPropertySource Modifier(const std::string& text, const char* file = "modifier.glsl")
{
    return ShaderPropertySource{text, file, ShaderPropertyOrigin::VertexModifier};
}

std::string Errors(const ShaderPropertyTable& t)
{
    std::string out;
    for (const auto& e : t.Errors)
        out += e.Format("error") + "\n";
    return out;
}

const ShaderProperty& Prop(const ShaderPropertyTable& t, const char* name)
{
    const ShaderProperty* p = t.Find(name);
    if (!p)
        ADD_FAILURE() << "property '" << name << "' missing; errors: " << Errors(t);
    static const ShaderProperty kNull{};
    return p ? *p : kNull;
}

// The adapter's own four declarations, as shipped.
const char* kAdapterDecls =
    "// @property float alphaCutoff \"Alpha Cutoff\" default=0.5 range=0,1 visibleIf=alphaMode=Mask\n"
    "// @property float specularIor default=1.5 hidden\n"
    "// @property color transmissionColor default=1,1,1 hidden\n"
    "// @property float transmissionWeight default=0 hidden\n";

} // namespace

// ---- Grammar ----

TEST(ShaderPropertyGrammar, ParsesEveryScalarAndVectorType)
{
    const auto t = ParseDeclaredProperties(Surface(
        "// @property float f default=0.25\n"
        "// @property vec2 v2 default=1,2\n"
        "// @property vec3 v3 default=1,2,3\n"
        "// @property vec4 v4 default=1,2,3,4\n"
        "// @property color c default=0.1,0.2,0.3\n"
        "// @property color ca default=0.1,0.2,0.3,0.4\n"
        "// @property bool b default=true\n"
        "// @property int i default=7\n"
        "// @property enum e values=UV,WorldY,Radial default=WorldY\n"));
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    ASSERT_EQ(t.Properties.size(), 9u);
    EXPECT_EQ(Prop(t, "f").Type, ShaderPropertyType::Float);
    EXPECT_FLOAT_EQ(Prop(t, "f").Default[0], 0.25f);
    EXPECT_EQ(Prop(t, "v2").ComponentCount(), 2u);
    EXPECT_FLOAT_EQ(Prop(t, "v2").Default[1], 2.0f);
    EXPECT_EQ(Prop(t, "v3").ComponentCount(), 3u);
    EXPECT_EQ(Prop(t, "v4").ComponentCount(), 4u);
    EXPECT_FLOAT_EQ(Prop(t, "v4").Default[3], 4.0f);
    EXPECT_EQ(Prop(t, "c").ComponentCount(), 3u);
    EXPECT_STREQ(Prop(t, "c").GlslType(), "vec3");
    EXPECT_EQ(Prop(t, "ca").ComponentCount(), 4u);
    EXPECT_STREQ(Prop(t, "ca").GlslType(), "vec4");
    EXPECT_TRUE(Prop(t, "ca").HasAlpha);
    EXPECT_FLOAT_EQ(Prop(t, "b").Default[0], 1.0f);
    EXPECT_STREQ(Prop(t, "b").GlslType(), "bool");
    EXPECT_FLOAT_EQ(Prop(t, "i").Default[0], 7.0f);
    EXPECT_STREQ(Prop(t, "i").GlslType(), "int");
    ASSERT_EQ(Prop(t, "e").EnumValues.size(), 3u);
    EXPECT_EQ(Prop(t, "e").EnumValues[2], "Radial");
    EXPECT_FLOAT_EQ(Prop(t, "e").Default[0], 1.0f) << "enum default is the label's index";
    EXPECT_STREQ(Prop(t, "e").GlslType(), "int");
}

TEST(ShaderPropertyGrammar, ParsesEveryAttributeAndQuotedDisplayName)
{
    const auto t = ParseDeclaredProperties(Surface(
        "// @property float pulseSpeed \"Pulse Speed\" default=2.0 range=0,8 group=Pulse "
        "visibleIf=enablePulse tooltip=\"radians per second; 1.0 == full turn\"\n"
        "// @property bool enablePulse \"Enable Pulse\" default=false group=Pulse\n"
        "// @property color glow \"Glow\" default=2.4,0.9,0.2 hdr\n"
        "// @property float secret default=1 hidden\n"));
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    const ShaderProperty& p = Prop(t, "pulseSpeed");
    EXPECT_EQ(p.DisplayName, "Pulse Speed");
    EXPECT_FLOAT_EQ(p.Default[0], 2.0f);
    EXPECT_TRUE(p.HasRange);
    EXPECT_FLOAT_EQ(p.RangeMin, 0.0f);
    EXPECT_FLOAT_EQ(p.RangeMax, 8.0f);
    EXPECT_EQ(p.Group, "Pulse");
    EXPECT_EQ(p.VisibleIf, "enablePulse");
    EXPECT_EQ(p.Tooltip, "radians per second; 1.0 == full turn");
    EXPECT_FLOAT_EQ(Prop(t, "enablePulse").Default[0], 0.0f);
    EXPECT_TRUE(Prop(t, "glow").Hdr) << "a bare flag after a key=value is still a flag";
    EXPECT_FLOAT_EQ(Prop(t, "glow").Default[0], 2.4f);
    EXPECT_FLOAT_EQ(Prop(t, "glow").Default[2], 0.2f);
    EXPECT_TRUE(Prop(t, "secret").Hidden);
}

TEST(ShaderPropertyGrammar, QuotedValueKeepsTrailingFlagWords)
{
    // A quoted value is verbatim: a flag word at its end is content, never a
    // flag. Unquoted values still shed trailing flags (the glow pin above).
    // "hidden" peeled out of a's tooltip would silently drop the row; "normal"
    // peeled out of b's would hard-reject the surface (texture-only flag).
    const auto t = ParseDeclaredProperties(Surface(
        "// @property float a tooltip=\"keep it hidden\" range=\"0,1\"\n"
        "// @property float b tooltip=\"looks normal\"\n"));
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_EQ(Prop(t, "a").Tooltip, "keep it hidden");
    EXPECT_FALSE(Prop(t, "a").Hidden);
    EXPECT_TRUE(Prop(t, "a").HasRange) << "a quoted range= is still a range";
    EXPECT_FLOAT_EQ(Prop(t, "a").RangeMax, 1.0f);
    EXPECT_EQ(Prop(t, "b").Tooltip, "looks normal");
}

TEST(ShaderPropertyGrammar, DisplayNameDerivesFromCamelCaseWhenAbsent)
{
    const auto t = ParseDeclaredProperties(Surface(
        "// @property float fresnelRimCap\n"
        "// @property float roughness\n"
        "// @property float ao\n"
        "// @property float detailUVScale\n"
        "// @property color sRGBTint\n"));
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_EQ(Prop(t, "fresnelRimCap").DisplayName, "Fresnel Rim Cap");
    EXPECT_EQ(Prop(t, "roughness").DisplayName, "Roughness");
    EXPECT_EQ(Prop(t, "ao").DisplayName, "AO");
    EXPECT_EQ(Prop(t, "detailUVScale").DisplayName, "Detail UV Scale");
    EXPECT_EQ(Prop(t, "sRGBTint").DisplayName, "sRGB Tint");
}

TEST(ShaderPropertyGrammar, DefaultsWithSpacesAfterCommasParse)
{
    const auto t = ParseDeclaredProperties(Surface("// @property color tint default=1, 0.5, 0.2 hdr\n"));
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_FLOAT_EQ(Prop(t, "tint").Default[1], 0.5f);
    EXPECT_TRUE(Prop(t, "tint").Hdr);
}

TEST(ShaderPropertyGrammar, IndentedDeclarationsAndOmittedDefaultsParse)
{
    const auto t = ParseDeclaredProperties(Surface(
        "    // @property float a\n"
        "\t// @property color c\n"));
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_FLOAT_EQ(Prop(t, "a").Default[0], 0.0f);
    EXPECT_FLOAT_EQ(Prop(t, "c").Default[0], 1.0f) << "an undefaulted color is white";
    EXPECT_FALSE(Prop(t, "c").HasAlpha);
}

TEST(ShaderPropertyGrammar, MidProseMentionAndSuffixedTagAreNotDeclarations)
{
    const auto t = ParseDeclaredProperties(Surface(
        "// Declare parameters with // @property float foo default=1 lines.\n"
        "// @propertyX float bar\n"
        "// see @property for the grammar\n"
        "float notAComment; // @property float baz\n"));
    EXPECT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_TRUE(t.Properties.empty());
}

TEST(ShaderPropertyGrammar, UnknownTypeIsAnErrorWithFileAndLine)
{
    const auto t = ParseDeclaredProperties(Surface("// header\n// @property flaot roughness default=0.5\n", "water.glsl"));
    ASSERT_TRUE(t.Rejected());
    ASSERT_EQ(t.Errors.size(), 1u);
    EXPECT_EQ(t.Errors[0].File, "water.glsl");
    EXPECT_EQ(t.Errors[0].Line, 2u);
    EXPECT_NE(t.Errors[0].Message.find("flaot"), std::string::npos);
    EXPECT_EQ(t.Errors[0].Format("error").rfind("water.glsl:2: error: ", 0), 0u);
}

TEST(ShaderPropertyGrammar, MalformedRangeUnknownAttributeAndBadTokenAreErrors)
{
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float a range=1\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float a range=1,0\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float a rnage=0,1\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float a Unquoted Display\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property vec3 a default=1,2\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float ge_secret\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float 9lives\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property enum e default=A\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float a hdr\n")).Rejected());
}

// Every byte as the first and as a later byte of a name, in the "C" locale. The tag reader splits a line at the space
// bytes, at '=' and at a leading quote, so those bytes never reach the name test and are left out.
TEST(ShaderPropertyGrammar, APropertyNameIsAnAsciiIdentifierInTheCLocale)
{
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        if (std::isspace(byte) || c == '=' || c == '"' || c == '\'')
            continue;
        const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        for (const std::string& name : {std::string(1, c) + "a", std::string("a") + c})
        {
            const bool identifier = letter || c == '_' || (digit && name[0] == 'a');
            const auto t = ParseDeclaredProperties(Surface("// @property float " + name + "\n"));
            if (identifier)
            {
                EXPECT_FALSE(t.Rejected()) << "byte " << byte << ": " << Errors(t);
                EXPECT_NE(t.Find(name), nullptr) << "byte " << byte;
            }
            else
            {
                ASSERT_TRUE(t.Rejected()) << "byte " << byte;
                EXPECT_NE(t.Errors[0].Message.find("is not a valid GLSL identifier"), std::string::npos)
                    << "byte " << byte << ": " << Errors(t);
            }
        }
    }
}

// A name with a Latin-1 letter is refused in a Latin-1 locale too: a GLSL name is ASCII.
TEST(ShaderPropertyGrammar, ANameWithALatin1LetterIsRefusedInALatin1Locale)
{
    const std::string previous = std::setlocale(LC_CTYPE, nullptr);
    bool latin1 = false;
    for (const char* name : {"en_US.ISO8859-1", "en_US.ISO-8859-1", ".1252"})
        if (!latin1 && std::setlocale(LC_CTYPE, name) != nullptr)
            latin1 = true;
    const auto t = ParseDeclaredProperties(Surface("// @property float caf\xE9\n// @property float \xE9t\xE9\n"));
    std::setlocale(LC_CTYPE, previous.c_str());
    if (!latin1)
        GTEST_SKIP() << "this machine has no Latin-1 locale";
    ASSERT_EQ(t.Errors.size(), 2u) << Errors(t);
    for (const auto& error : t.Errors)
        EXPECT_NE(error.Message.find("is not a valid GLSL identifier"), std::string::npos) << Errors(t);
}

TEST(ShaderPropertyGrammar, ReservedPrefixesAreErrorsInTheirOwnCase)
{
    for (const char* name : {"ge_secret", "GE_secret", "gl_secret"})
    {
        const auto t = ParseDeclaredProperties(Surface(std::string("// @property float ") + name + "\n"));
        ASSERT_TRUE(t.Rejected()) << name;
        EXPECT_NE(t.Errors[0].Message.find("reserved prefix"), std::string::npos) << name;
    }
    for (const char* name : {"Ge_secret", "gL_secret", "ge", "glow"})
        EXPECT_FALSE(ParseDeclaredProperties(Surface(std::string("// @property float ") + name + "\n")).Rejected())
            << name;
}

// Lines count from 1 across CRLF ends and blank lines, and a last line without a line end is read.
TEST(ShaderPropertyGrammar, DeclarationsKeepTheirLineNumbersAcrossCrLfAndBlankLines)
{
    const auto t = ParseDeclaredProperties(Surface(
        "\r\n// @property float a\r\n\n\n// @property flaot b\r\n\r\n// @property float c"));
    ASSERT_EQ(t.Errors.size(), 1u) << Errors(t);
    EXPECT_EQ(t.Errors[0].Line, 5u);
    EXPECT_EQ(Prop(t, "a").SourceLine, 2u);
    EXPECT_EQ(Prop(t, "c").SourceLine, 7u);
}

TEST(ShaderPropertyGrammar, AnEmptyDefaultIsOneComponentThatIsNotANumber)
{
    const auto t = ParseDeclaredProperties(Surface("// @property float a default=\"\"\n"));
    ASSERT_TRUE(t.Rejected());
    EXPECT_NE(Errors(t).find("default component '' is not a number"), std::string::npos) << Errors(t);
}

TEST(ShaderPropertyGrammar, NonFiniteNumbersAreErrors)
{
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float a range=nan,inf\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property float a default=inf\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property vec2 a default=1,nan\n")).Rejected());
    EXPECT_TRUE(ParseDeclaredProperties(Surface("// @property color a default=1,1,1e39\n")).Rejected());
    EXPECT_FALSE(ParseDeclaredProperties(Surface("// @property float a default=-1e30 range=-1e30,1e30\n")).Rejected());
}

TEST(ShaderPropertyGrammar, NamesTheComposedProgramDefinesAreErrors)
{
    for (const char* name : {"Props", "Mat", "uBaseColor", "uParams3", "uParams24", "uUser0", "uUserColor"})
    {
        const auto t = ParseDeclaredProperties(Surface(std::string("// @property float ") + name + "\n"));
        ASSERT_TRUE(t.Rejected()) << name;
        EXPECT_NE(t.Errors[0].Message.find("reserved"), std::string::npos) << name;
    }
    // Macros are case-sensitive and a prefix is the whole word.
    EXPECT_FALSE(ParseDeclaredProperties(Surface("// @property float props\n")).Rejected());
    EXPECT_FALSE(ParseDeclaredProperties(Surface("// @property float uParticles\n")).Rejected());
}

TEST(ShaderPropertyGrammar, TexturePropertiesAreRejectedUntilTheyExist)
{
    const auto t = ParseDeclaredProperties(Surface("// @property texture2D albedoMap srgb\n"));
    ASSERT_TRUE(t.Rejected());
    EXPECT_NE(t.Errors[0].Message.find("@texture"), std::string::npos);
}

TEST(ShaderPropertyGrammar, DuplicateNameInOneFileIsAnError)
{
    const auto t = ParseDeclaredProperties(Surface(
        "// @property float a\n"
        "// @property float a\n"));
    ASSERT_TRUE(t.Rejected());
    EXPECT_EQ(t.Errors[0].Line, 2u);
}

// ---- Packing ----

TEST(ShaderPropertyPacking, DeclarationOrderFirstFitWithVec3ScalarSharingAndVec2Alignment)
{
    const auto t = BuildShaderPropertyTable({Surface(
        "// @property color tint default=1,1,1\n"      // lane 0 .xyz
        "// @property float power default=1\n"         // lane 0 .w
        "// @property vec2 scroll default=0,0\n"       // lane 1 .xy
        "// @property float a\n"                       // lane 1 .z
        "// @property vec2 tiling default=1,1\n"       // lane 2 .xy (pair aligned; .w of lane 1 is a single slot)
        "// @property float b\n"                       // lane 1 .w
        "// @property vec4 rect default=0,0,1,1\n"     // lane 3
        "// @property bool flag\n")});                 // lane 2 .z
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_TRUE(t.HasSurfaceDeclarations);

    EXPECT_EQ(Prop(t, "tint").Lane, 0u);
    EXPECT_EQ(Prop(t, "tint").Component, 0u);
    EXPECT_EQ(Prop(t, "tint").ByteOffset, 0u);
    EXPECT_EQ(Prop(t, "tint").ByteSize, 12u);
    EXPECT_EQ(Prop(t, "power").Lane, 0u);
    EXPECT_EQ(Prop(t, "power").Component, 3u) << "a scalar takes the vec3's free .w";
    EXPECT_EQ(Prop(t, "power").ByteOffset, 12u);
    EXPECT_EQ(Prop(t, "scroll").Lane, 1u);
    EXPECT_EQ(Prop(t, "scroll").Component, 0u);
    EXPECT_EQ(Prop(t, "a").Lane, 1u);
    EXPECT_EQ(Prop(t, "a").Component, 2u);
    EXPECT_EQ(Prop(t, "tiling").Lane, 2u) << "vec2 needs an 8-byte-aligned pair; lane 1 has only .w free";
    EXPECT_EQ(Prop(t, "tiling").Component, 0u);
    EXPECT_EQ(Prop(t, "b").Lane, 1u);
    EXPECT_EQ(Prop(t, "b").Component, 3u);
    EXPECT_EQ(Prop(t, "rect").Lane, 3u) << "vec4 waits for a whole lane";
    EXPECT_EQ(Prop(t, "rect").ByteOffset, 48u);
    EXPECT_EQ(Prop(t, "rect").ByteSize, 16u);
    EXPECT_EQ(Prop(t, "flag").Lane, 2u);
    EXPECT_EQ(Prop(t, "flag").Component, 2u);
    EXPECT_EQ(t.LanesUsed, 4u);
}

TEST(ShaderPropertyPacking, AppendingADeclarationKeepsEveryEarlierOffset)
{
    const std::string base =
        "// @property color tint\n"
        "// @property float power\n"
        "// @property vec2 scroll\n"
        "// @property float a\n";
    const auto before = BuildShaderPropertyTable({Surface(base)});
    const auto after = BuildShaderPropertyTable({Surface(base + "// @property vec4 extra\n// @property float tail\n")});
    ASSERT_FALSE(before.Rejected()) << Errors(before);
    ASSERT_FALSE(after.Rejected()) << Errors(after);
    ASSERT_EQ(after.Properties.size(), before.Properties.size() + 2);
    for (size_t i = 0; i < before.Properties.size(); ++i)
    {
        EXPECT_EQ(after.Properties[i].Name, before.Properties[i].Name);
        EXPECT_EQ(after.Properties[i].ByteOffset, before.Properties[i].ByteOffset) << before.Properties[i].Name;
        EXPECT_EQ(after.Properties[i].ByteSize, before.Properties[i].ByteSize) << before.Properties[i].Name;
    }
}

TEST(ShaderPropertyPacking, BudgetOverflowIsAnErrorNamingTheSurface)
{
    std::string src;
    for (uint32_t i = 0; i < kMaterialParamLaneCount; ++i)
        src += "// @property vec4 v" + std::to_string(i) + "\n";
    ASSERT_FALSE(BuildShaderPropertyTable({Surface(src)}).Rejected()) << "exactly the budget fits";
    src += "// @property float one_too_many\n";
    const auto t = BuildShaderPropertyTable({Surface(src, "big.glsl")});
    ASSERT_TRUE(t.Rejected());
    EXPECT_EQ(t.Errors[0].File, "big.glsl");
    EXPECT_EQ(t.Errors[0].Line, kMaterialParamLaneCount + 1);
    EXPECT_NE(t.Errors[0].Message.find("one_too_many"), std::string::npos);
    EXPECT_NE(t.Errors[0].Message.find(std::to_string(kMaterialParamLaneCount * 4)), std::string::npos);
}

TEST(ShaderPropertyPacking, FragmentationRejectionNamesThePackingNotTheBudget)
{
    // One vec3 per lane plus one more: fewer floats than the block holds, but a
    // vec3 must start a lane, so placement — not the float budget — is what fails.
    std::string src;
    for (uint32_t i = 0; i < kMaterialParamLaneCount + 1; ++i)
        src += "// @property vec3 v" + std::to_string(i) + "\n";
    const auto t = BuildShaderPropertyTable({Surface(src, "fragmented.glsl")});
    ASSERT_TRUE(t.Rejected());
    EXPECT_NE(t.Errors[0].Message.find("vec3"), std::string::npos) << t.Errors[0].Message;
    EXPECT_NE(t.Errors[0].Message.find("floats free"), std::string::npos) << t.Errors[0].Message;
    EXPECT_EQ(t.Errors[0].Message.find("more than"), std::string::npos)
        << "fragmentation is not a budget overflow\n" << t.Errors[0].Message;
}

TEST(ShaderPropertyGrammar, KeywordAttributeIsRejectedUntilItIsWired)
{
    const auto t = ParseDeclaredProperties(Surface("// @property bool dissolve keyword=DISSOLVE\n"));
    ASSERT_TRUE(t.Rejected());
    EXPECT_NE(t.Errors[0].Message.find("GE_USER_DISSOLVE"), std::string::npos);
}

// ---- Union of producers ----

TEST(ShaderPropertyUnion, AdapterDeclarationsPackFirstOnlyWhenTheSurfaceDeclaresThem)
{
    const auto t = BuildShaderPropertyTable({Adapter(kAdapterDecls),
                                             Surface("// @property color tint\n"
                                                     "// @property float alphaCutoff default=0.3\n")});
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    ASSERT_EQ(t.Properties.size(), 5u) << "four adapter reads + tint; alphaCutoff merges into one slot";
    EXPECT_EQ(t.Properties[0].Name, "alphaCutoff") << "the shared slot sits at the adapter's position";
    EXPECT_TRUE(Prop(t, "alphaCutoff").HasLane);
    EXPECT_EQ(Prop(t, "alphaCutoff").Lane, 0u);
    EXPECT_EQ(Prop(t, "alphaCutoff").Component, 0u);
    EXPECT_FLOAT_EQ(Prop(t, "alphaCutoff").Default[0], 0.3f) << "the surface's declaration owns the metadata";
    EXPECT_FALSE(Prop(t, "specularIor").HasLane) << "an adapter read nobody stores is a constant";
    EXPECT_FALSE(Prop(t, "transmissionColor").HasLane);
    EXPECT_FALSE(Prop(t, "transmissionWeight").HasLane);
    EXPECT_FLOAT_EQ(Prop(t, "specularIor").Default[0], 1.5f);
    EXPECT_EQ(Prop(t, "tint").Lane, 1u) << "the vec3 starts the next lane; .w of lane 0 stays free";
}

TEST(ShaderPropertyUnion, AdapterOnlyDeclarationsMakeALegacyTable)
{
    const auto t = BuildShaderPropertyTable({Adapter(kAdapterDecls), Surface("SurfaceOutput EvaluateSurface(SurfaceInput s) {}\n")});
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_FALSE(t.HasSurfaceDeclarations);
    EXPECT_EQ(t.Properties.size(), 4u);
    for (const auto& p : t.Properties)
        EXPECT_FALSE(p.HasLane) << p.Name;
    EXPECT_EQ(t.LanesUsed, 0u);
}

TEST(ShaderPropertyUnion, VertexModifierDeclarationsFollowTheSurface)
{
    const auto t = BuildShaderPropertyTable({Adapter(kAdapterDecls),
                                             Surface("// @property float a \"Surface A\" default=0.75\n"),
                                             Modifier("// @property vec4 wind default=0,0,0,0\n"
                                                      "// @property float a \"Modifier A\" default=0.25\n")});
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_EQ(Prop(t, "a").Lane, 0u);
    EXPECT_EQ(Prop(t, "a").Origin, ShaderPropertyOrigin::Surface);
    EXPECT_EQ(Prop(t, "a").DisplayName, "Surface A");
    EXPECT_FLOAT_EQ(Prop(t, "a").Default[0], 0.75f);
    EXPECT_EQ(Prop(t, "wind").Lane, 1u);
    EXPECT_EQ(Prop(t, "wind").Origin, ShaderPropertyOrigin::VertexModifier);
    EXPECT_EQ(t.Properties.size(), 6u) << "a re-declared name merges into one slot";
}

TEST(ShaderPropertyUnion, SurfaceDeclarationWinsOverEarlierVertexModifierDeclaration)
{
    const ShaderPropertyTable table = BuildShaderPropertyTable(
        {Adapter(kAdapterDecls),
         Modifier("// @property float sharedParam \"Modifier Param\" default=0.25\n"),
         Surface("// @property float sharedParam \"Surface Param\" default=0.75\n")});
    ASSERT_FALSE(table.Rejected()) << Errors(table);
    EXPECT_TRUE(table.HasSurfaceDeclarations);
    EXPECT_EQ(Prop(table, "sharedParam").Origin, ShaderPropertyOrigin::Surface);
    EXPECT_EQ(Prop(table, "sharedParam").DisplayName, "Surface Param");
    EXPECT_FLOAT_EQ(Prop(table, "sharedParam").Default[0], 0.75f);
}

TEST(ShaderPropertyUnion, VertexModifierOnlyDeclarationsPreserveLegacySurfaceLanes)
{
    const ShaderPropertyTable table = BuildShaderPropertyTable(
        {Adapter(kAdapterDecls),
         Surface("SurfaceOutput EvaluateSurface(SurfaceInput s) { return DefaultSurfaceOutput(); }\n"),
         Modifier("// @property bool enabled default=false\n"
                  "// @property float amount default=0\n"
                  "// @property vec3 direction default=1,0,0\n")});
    ASSERT_FALSE(table.Rejected()) << Errors(table);
    EXPECT_FALSE(table.HasSurfaceDeclarations);
    EXPECT_FALSE(Prop(table, "alphaCutoff").HasLane);
    EXPECT_FALSE(Prop(table, "specularIor").HasLane);
    EXPECT_FALSE(Prop(table, "transmissionColor").HasLane);
    EXPECT_FALSE(Prop(table, "transmissionWeight").HasLane);

    EXPECT_TRUE(Prop(table, "enabled").HasLane);
    EXPECT_EQ(Prop(table, "enabled").Lane, kGenericLaneFirst);
    EXPECT_EQ(Prop(table, "enabled").Component, 0u);
    EXPECT_TRUE(Prop(table, "amount").HasLane);
    EXPECT_EQ(Prop(table, "amount").Lane, kGenericLaneFirst);
    EXPECT_EQ(Prop(table, "amount").Component, 1u);
    EXPECT_TRUE(Prop(table, "direction").HasLane);
    EXPECT_EQ(Prop(table, "direction").Lane, kGenericLaneFirst + 1u);
    EXPECT_EQ(Prop(table, "direction").Component, 0u);
    EXPECT_EQ(table.LanesUsed, kGenericLaneFirst + 2u);
}

TEST(ShaderPropertyUnion, VertexModifierMatchingLegacyNameSharesItsLegacyLane)
{
    const ShaderPropertyTable table = BuildShaderPropertyTable(
        {Adapter(kAdapterDecls),
         Surface(""),
         Modifier("// @property vec4 baseColor default=1,1,1,1\n"
                  "// @property float alphaCutoff default=0.3\n"
                  "// @property float amount default=0\n")});
    ASSERT_FALSE(table.Rejected()) << Errors(table);
    EXPECT_FALSE(table.HasSurfaceDeclarations);

    EXPECT_TRUE(Prop(table, "baseColor").HasLane);
    EXPECT_EQ(Prop(table, "baseColor").Lane, 0u);
    EXPECT_EQ(Prop(table, "baseColor").Component, 0u);
    EXPECT_EQ(Prop(table, "baseColor").ByteSize, 16u);

    EXPECT_TRUE(Prop(table, "alphaCutoff").HasLane);
    EXPECT_EQ(Prop(table, "alphaCutoff").Lane, 4u);
    EXPECT_EQ(Prop(table, "alphaCutoff").Component, 1u);
    EXPECT_FLOAT_EQ(Prop(table, "alphaCutoff").Default[0], 0.3f);

    EXPECT_TRUE(Prop(table, "amount").HasLane);
    EXPECT_EQ(Prop(table, "amount").Lane, kGenericLaneFirst);
    EXPECT_EQ(Prop(table, "amount").Component, 0u);
}

TEST(ShaderPropertyUnion, VertexModifierMismatchedLegacyNameIsRejected)
{
    const ShaderPropertyTable narrowColor = BuildShaderPropertyTable(
        {Surface(""), Modifier("// @property color baseColor default=1,1,1\n", "mod_color.glsl")});
    ASSERT_TRUE(narrowColor.Rejected());
    EXPECT_EQ(narrowColor.Errors[0].File, "mod_color.glsl");
    EXPECT_NE(narrowColor.Errors[0].Message.find("baseColor"), std::string::npos);
    EXPECT_NE(narrowColor.Errors[0].Message.find("4"), std::string::npos);

    const ShaderPropertyTable intLane = BuildShaderPropertyTable(
        {Surface(""), Modifier("// @property int metallic default=0\n", "mod_int.glsl")});
    ASSERT_TRUE(intLane.Rejected());
    EXPECT_NE(intLane.Errors[0].Message.find("metallic"), std::string::npos);

    const ShaderPropertyTable boolLane = BuildShaderPropertyTable(
        {Surface(""), Modifier("// @property bool metallic default=false\n", "mod_bool.glsl")});
    ASSERT_TRUE(boolLane.Rejected());
    EXPECT_NE(boolLane.Errors[0].Message.find("metallic"), std::string::npos);
}

TEST(ShaderPropertyUnion, VertexModifierOverflowAfterLegacyLanesReportsAvailableBudget)
{
    constexpr uint32_t kModifierLaneBudget = kMaterialParamLaneCount - kGenericLaneFirst;
    std::string source;
    for (uint32_t laneIndex = 0; laneIndex < kModifierLaneBudget; ++laneIndex)
        source += "// @property vec4 v" + std::to_string(laneIndex) + "\n";
    ASSERT_FALSE(BuildShaderPropertyTable({Surface(""), Modifier(source)}).Rejected())
        << "all generic lanes fit a modifier";

    source += "// @property float overflowScalar\n";
    const ShaderPropertyTable overflow = BuildShaderPropertyTable({Surface(""), Modifier(source, "mod_big.glsl")});
    ASSERT_TRUE(overflow.Rejected());
    EXPECT_EQ(overflow.Errors[0].File, "mod_big.glsl");
    EXPECT_NE(overflow.Errors[0].Message.find("overflowScalar"), std::string::npos);
    EXPECT_NE(overflow.Errors[0].Message.find(std::to_string(kModifierLaneBudget * 4u)), std::string::npos);
    EXPECT_NE(overflow.Errors[0].Message.find(std::to_string(kGenericLaneFirst)), std::string::npos);

    std::string fragmentedSource = "// @property float leadScalar\n";
    for (uint32_t laneIndex = 0; laneIndex < kModifierLaneBudget; ++laneIndex)
        fragmentedSource += "// @property vec3 dir" + std::to_string(laneIndex) + "\n";
    const ShaderPropertyTable fragmented =
        BuildShaderPropertyTable({Surface(""), Modifier(fragmentedSource, "mod_frag.glsl")});
    ASSERT_TRUE(fragmented.Rejected());
    EXPECT_NE(fragmented.Errors[0].Message.find("floats free"), std::string::npos);
    EXPECT_NE(fragmented.Errors[0].Message.find("vec3"), std::string::npos);
}

TEST(ShaderPropertyUnion, MultipleVertexModifiersPackAfterLegacyLanesWithoutCollision)
{
    const ShaderPropertyTable table = BuildShaderPropertyTable(
        {Surface(""),
         Modifier("// @property vec2 swayA default=0,0\n", "mod_a.glsl"),
         Modifier("// @property vec2 swayB default=1,1\n// @property vec3 axis default=0,1,0\n", "mod_b.glsl")});
    ASSERT_FALSE(table.Rejected()) << Errors(table);
    EXPECT_FALSE(table.HasSurfaceDeclarations);
    EXPECT_EQ(Prop(table, "swayA").Lane, kGenericLaneFirst);
    EXPECT_EQ(Prop(table, "swayA").Component, 0u);
    EXPECT_EQ(Prop(table, "swayB").Lane, kGenericLaneFirst);
    EXPECT_EQ(Prop(table, "swayB").Component, 2u);
    EXPECT_EQ(Prop(table, "axis").Lane, kGenericLaneFirst + 1u);
    EXPECT_EQ(Prop(table, "axis").Component, 0u);
}

TEST(ShaderPropertyUnion, SameNameDifferentTypeIsAnErrorAtTheSecondDeclaration)
{
    const auto t = BuildShaderPropertyTable({Adapter(kAdapterDecls),
                                             Surface("// header\n// @property vec3 alphaCutoff\n", "s.glsl")});
    ASSERT_TRUE(t.Rejected());
    EXPECT_EQ(t.Errors[0].File, "s.glsl");
    EXPECT_EQ(t.Errors[0].Line, 2u);
    EXPECT_NE(t.Errors[0].Message.find("adapter_forward.glsl:1"), std::string::npos);
}

TEST(ShaderDeformationEnvelope, ReadsMetersAndTheScaleProperty)
{
    const ShaderPropertyTable t = BuildShaderPropertyTable(
        {Surface("// @property float roughness default=0.5\n"),
         Modifier("// @property float treeWindScale default=0 range=0,0.25\n"
                  "// @deformationEnvelope 1.9 scaledBy=treeWindScale\n")});
    ASSERT_FALSE(t.Rejected()) << Errors(t);
    EXPECT_TRUE(t.DeformationEnvelope.Usable()) << t.DeformationEnvelope.Refusal;
    EXPECT_FLOAT_EQ(t.DeformationEnvelope.Meters, 1.9f);
    EXPECT_EQ(t.DeformationEnvelope.ScaledBy, "treeWindScale");
    EXPECT_EQ(t.DeformationEnvelope.SourceLine, 2u);
    EXPECT_EQ(t.DeformationEnvelope.ModifierFile, "modifier.glsl");

    const ShaderPropertyTable silent = BuildShaderPropertyTable({Surface(""), Modifier("vec3 ModifyVertex();\n")});
    EXPECT_FALSE(silent.DeformationEnvelope.Declared);
    EXPECT_EQ(silent.DeformationEnvelope.ModifierFile, "modifier.glsl");
}

// A declaration culling cannot trust is refused with the fix in the message and a
// zero margin; the shader itself still builds.
TEST(ShaderDeformationEnvelope, RefusesWhatCullingCannotTrustWithoutRejectingTheShader)
{
    struct Case
    {
        const char* Declaration;
        const char* Fix;
    };
    const Case cases[] = {
        {"// @deformationEnvelope -0.3\n", "is not a distance in meters"},
        {"// @deformationEnvelope inf\n", "is not a distance in meters"},
        {"// @deformationEnvelope nan\n", "is not a distance in meters"},
        {"// @deformationEnvelope\n", "is not a distance in meters"},
        {"// @deformationEnvelope 0.3 0.4\n", "is not a distance in meters"},
        {"// @deformationEnvelope 0.3 scaledBy=\n", "is not a distance in meters"},
        {"// @deformationEnvelope 0.3 scaledBy=gust\n", "Add '// @property float gust'"},
        {"// @deformationEnvelope 0.3 scaledBy=windOn\n", "scaledBy takes a float or vector property"},
        {"// @deformationEnvelope 0.3\n// @deformationEnvelope 0.4\n", "on lines 2 and 3; keep one"},
    };
    for (const Case& c : cases)
    {
        SCOPED_TRACE(c.Declaration);
        const ShaderPropertyTable t = BuildShaderPropertyTable(
            {Surface("// @property float roughness default=0.5\n"),
             Modifier(std::string("// @property bool windOn default=true\n") + c.Declaration)});
        EXPECT_FALSE(t.Rejected()) << Errors(t);
        EXPECT_TRUE(t.DeformationEnvelope.Declared);
        EXPECT_FALSE(t.DeformationEnvelope.Usable());
        EXPECT_NE(t.DeformationEnvelope.Refusal.find(c.Fix), std::string::npos) << t.DeformationEnvelope.Refusal;
        EXPECT_NE(t.DeformationEnvelope.Refusal.find("modifier.glsl"), std::string::npos);
    }
}

// A surface that declares nothing is read by lane name, so scaledBy may name a
// lane; once the surface declares its properties, the lanes are gone.
TEST(ShaderDeformationEnvelope, ScaledByReachesLaneNamesOnlyOnAnUndeclaredSurface)
{
    const char* modifier = "// @deformationEnvelope 1.21 scaledBy=windStrength\n";
    const ShaderPropertyTable lanes = BuildShaderPropertyTable({Surface(""), Modifier(modifier)});
    EXPECT_TRUE(lanes.DeformationEnvelope.Usable()) << lanes.DeformationEnvelope.Refusal;

    const ShaderPropertyTable declared = BuildShaderPropertyTable(
        {Surface("// @property float roughness default=0.5\n"), Modifier(modifier)});
    EXPECT_FALSE(declared.DeformationEnvelope.Usable());

    const ShaderPropertyTable modifierWithDecls = BuildShaderPropertyTable(
        {Surface(""), Modifier(std::string("// @property bool enabled default=false\n") + modifier)});
    EXPECT_TRUE(modifierWithDecls.DeformationEnvelope.Usable()) << modifierWithDecls.DeformationEnvelope.Refusal;
}

// scaledBy names an ASCII identifier: a letter or '_' first, then letters, digits and '_'.
TEST(ShaderDeformationEnvelope, ScaledByIsAnAsciiIdentifierAfterTheExactKey)
{
    const ShaderPropertyTable read = BuildShaderPropertyTable(
        {Surface("// @property float _wind2 default=0.5\n"),
         Modifier("// @deformationEnvelope 0.5 scaledBy=_wind2\n")});
    EXPECT_TRUE(read.DeformationEnvelope.Usable()) << read.DeformationEnvelope.Refusal;
    EXPECT_EQ(read.DeformationEnvelope.ScaledBy, "_wind2");

    for (const char* clause : {"scaledBy=2wind", "scaledBy=w\xC3\xA9", "scaledby=wind"})
    {
        SCOPED_TRACE(clause);
        const ShaderPropertyTable t = BuildShaderPropertyTable(
            {Surface("// @property float wind default=0.5\n"),
             Modifier(std::string("// @deformationEnvelope 0.5 ") + clause + "\n")});
        EXPECT_FALSE(t.DeformationEnvelope.Usable());
        EXPECT_NE(t.DeformationEnvelope.Refusal.find("is not a distance in meters"), std::string::npos)
            << t.DeformationEnvelope.Refusal;
    }
}

// The declaration's text drops space, tab and CR at its ends and keeps \v and \f; the refusal quotes that text.
TEST(ShaderDeformationEnvelope, RefusalQuotesTheTextWithoutSpaceTabOrCrAtItsEnds)
{
    const ShaderPropertyTable kept =
        BuildShaderPropertyTable({Surface(""), Modifier("// @deformationEnvelope \v-0.3\f \t\r\n")});
    EXPECT_NE(kept.DeformationEnvelope.Refusal.find("'@deformationEnvelope \v-0.3\f'"), std::string::npos)
        << kept.DeformationEnvelope.Refusal;

    const ShaderPropertyTable dropped =
        BuildShaderPropertyTable({Surface(""), Modifier("// @deformationEnvelope \t -0.3 \t\r\n")});
    EXPECT_NE(dropped.DeformationEnvelope.Refusal.find("'@deformationEnvelope -0.3'"), std::string::npos)
        << dropped.DeformationEnvelope.Refusal;
}

TEST(ShaderDeformationEnvelope, ReadsCrLfLinesAndALastLineWithoutLineEnd)
{
    const ShaderPropertyTable crLf = BuildShaderPropertyTable(
        {Surface(""), Modifier("// header\r\n// @deformationEnvelope 0.5\r\n// tail")});
    EXPECT_TRUE(crLf.DeformationEnvelope.Usable()) << crLf.DeformationEnvelope.Refusal;
    EXPECT_FLOAT_EQ(crLf.DeformationEnvelope.Meters, 0.5f);
    EXPECT_EQ(crLf.DeformationEnvelope.SourceLine, 2u);

    const ShaderPropertyTable lastLine =
        BuildShaderPropertyTable({Surface(""), Modifier("// header\n// @deformationEnvelope 0.75")});
    EXPECT_TRUE(lastLine.DeformationEnvelope.Usable()) << lastLine.DeformationEnvelope.Refusal;
    EXPECT_FLOAT_EQ(lastLine.DeformationEnvelope.Meters, 0.75f);
    EXPECT_EQ(lastLine.DeformationEnvelope.SourceLine, 2u);
}

namespace
{

void WriteShader(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

} // namespace

// Material registration resolves a table per material, so a hit must touch no
// file. Removing the surface from disk shows where a hit comes from.
TEST(ShaderPropertyTableCache, AHitReadsNoFileUntilAnEditIsAnnounced)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("shader_property_table_cache_" +
                           std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::remove_all(root);
    fs::create_directories(root);
    ShaderPropertyTableInputs inputs{};
    inputs.AdapterPath = root / "adapter_forward.glsl";
    inputs.SurfacePath = root / "surface.glsl";
    WriteShader(inputs.AdapterPath, kAdapterDecls);
    WriteShader(inputs.SurfacePath, "// @property color tint\n");
    NotifyShaderSourcesChanged();
    ShaderPropertyTableCache& cache = ShaderPropertyTableCache::Instance();

    const auto first = cache.Resolve(inputs);
    ASSERT_FALSE(first->Rejected()) << Errors(*first);
    ASSERT_NE(first->Find("tint"), nullptr);

    fs::remove(inputs.SurfacePath);
    EXPECT_EQ(cache.Resolve(inputs), first) << "a hit is served from memory, not from the file";

    NotifyShaderSourcesChanged();
    EXPECT_TRUE(cache.Resolve(inputs)->Rejected()) << "an announced edit reads the surface again";

    WriteShader(inputs.SurfacePath, "// @property float roughness\n");
    const auto recreated = cache.Resolve(inputs);
    ASSERT_FALSE(recreated->Rejected()) << Errors(*recreated);
    EXPECT_NE(recreated->Find("roughness"), nullptr) << "a failed read is not stored";

    std::error_code ec;
    fs::remove_all(root, ec);
}
