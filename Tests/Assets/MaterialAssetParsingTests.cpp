#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/MaterialXImport.h"
#include "Assets/Parsers/MaterialAssetParser.h"
#include "AssetCore/DepEdge.h"
#include "Engine/Build/TexturePackageCook.h"
#include "EngineLogCapture.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <nlohmann/json.hpp>

using namespace GameEngine;

#if defined(_MSC_VER)
#pragma warning(push)
// /analyze sometimes flags gtest EXPECT_* expansions in test code.
#pragma warning(disable : 6326) // Potential comparison of a constant with another constant
#endif

namespace
{

static void WriteTextFile(const std::filesystem::path& p, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary);
    ASSERT_TRUE(out.is_open()) << p.string();
    out << text;
}

static bool ErrorsContain(const MaterialAsset& m, const std::string& needle)
{
    for (const auto& e : m.GetErrors())
    {
        if (e.find(needle) != std::string::npos)
            return true;
    }
    return false;
}

// The bytes of `text`, as a file read into memory hands them to LoadFromData.
static Vector<uint8> BytesOf(std::string_view text)
{
    return Vector<uint8>(text.begin(), text.end());
}

// A flat OpenPBR-surface MaterialX document exercising several lobes (constant-value inputs).
static const char* kMtlxIridescentMetal = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39" colorspace="lin_rec709">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="base_color" type="color3" value="1.0, 0.78, 0.34"/>
    <input name="base_metalness" type="float" value="1.0"/>
    <input name="specular_roughness" type="float" value="0.18"/>
    <input name="coat_weight" type="float" value="0.6"/>
    <input name="thin_film_weight" type="float" value="1.0"/>
    <input name="thin_film_thickness" type="float" value="0.42"/>
    <input name="emission_luminance" type="float" value="500.0"/>
  </open_pbr_surface>
</materialx>)MTLX";

// base_color driven by a flat <image> sibling (direct nodename link).
static const char* kMtlxTexturedFlat = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <image name="base_tex" type="color3">
    <input name="file" type="filename" value="textures/albedo.png" colorspace="srgb_texture"/>
  </image>
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="base_color" type="color3" nodename="base_tex"/>
  </open_pbr_surface>
</materialx>)MTLX";

// emission_color driven by an <image>, at 300 nits.
static const char* kMtlxTexturedEmission = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <image name="glow_tex" type="color3">
    <input name="file" type="filename" value="textures/glow.png" colorspace="srgb_texture"/>
  </image>
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="emission_color" type="color3" nodename="glow_tex"/>
    <input name="emission_luminance" type="float" value="300.0"/>
  </open_pbr_surface>
</materialx>)MTLX";

// A constant emission_color, at 300 nits.
static const char* kMtlxColoredEmission = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="emission_color" type="color3" value="1.0, 0.5, 0.25"/>
    <input name="emission_luminance" type="float" value="300.0"/>
  </open_pbr_surface>
</materialx>)MTLX";

// Normal via a <normalmap> pass-through node, and separate roughness/metalness images inside a
// <nodegraph> referenced by nodegraph+output.
static const char* kMtlxSeparateMaps = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <image name="nrm_tex" type="vector3"><input name="file" type="filename" value="t/normal.png"/></image>
  <normalmap name="nrm" type="vector3"><input name="in" type="vector3" nodename="nrm_tex"/></normalmap>
  <nodegraph name="NG">
    <image name="rough_tex" type="float"><input name="file" type="filename" value="rough.png"/></image>
    <image name="metal_tex" type="float"><input name="file" type="filename" value="metal.png"/></image>
    <output name="rough_out" type="float" nodename="rough_tex"/>
    <output name="metal_out" type="float" nodename="metal_tex"/>
  </nodegraph>
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="geometry_normal" type="vector3" nodename="nrm"/>
    <input name="specular_roughness" type="float" nodegraph="NG" output="rough_out"/>
    <input name="base_metalness" type="float" nodegraph="NG" output="metal_out"/>
  </open_pbr_surface>
</materialx>)MTLX";

// A single packed image feeds both roughness and metalness (glTF MR convention).
static const char* kMtlxPackedMR = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <nodegraph name="NG">
    <image name="mr_tex" type="vector3"><input name="file" type="filename" value="mr.png"/></image>
    <output name="rough_out" type="float" nodename="mr_tex"/>
    <output name="metal_out" type="float" nodename="mr_tex"/>
  </nodegraph>
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="specular_roughness" type="float" nodegraph="NG" output="rough_out"/>
    <input name="base_metalness" type="float" nodegraph="NG" output="metal_out"/>
  </open_pbr_surface>
</materialx>)MTLX";

static std::string ReadTextFile(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Write a .mtlx into a fresh unique temp dir and return its path (the asset can then be loaded,
// edited, and re-written for round-trip checks). Collapses the per-test temp-dir boilerplate.
static std::filesystem::path WriteMtlx(const std::string& xml, const char* dirTag)
{
    const auto tmpRoot = TestUtils::MakeUniqueTempDirectory(dirTag);
    std::error_code ec;
    std::filesystem::remove_all(tmpRoot, ec);
    const auto mtlxPath = tmpRoot / "m.mtlx";
    WriteTextFile(mtlxPath, xml);
    return mtlxPath;
}
} // namespace

TEST(MaterialAssetParsing, RejectsNonJson)
{
    const auto tmpRoot = TestUtils::MakeUniqueTempDirectory("ge_material_parse_nonjson");
    const auto assetsRoot = tmpRoot / "Assets";
    std::error_code ec;
    std::filesystem::remove_all(tmpRoot, ec);
    std::filesystem::create_directories(assetsRoot, ec);

    const auto materialPath = assetsRoot / "Materials" / "Bad.material";
    WriteTextFile(materialPath, "not json");

    MaterialAsset mat(GUID{}, materialPath);
    EXPECT_FALSE(mat.Load());
    EXPECT_TRUE(ErrorsContain(mat, "expected JSON object"));
}

TEST(MaterialAssetParsing, RejectsWrongSchemaVersion)
{
    const auto tmpRoot = TestUtils::MakeUniqueTempDirectory("ge_material_parse_bad_schema");
    const auto assetsRoot = tmpRoot / "Assets";
    std::error_code ec;
    std::filesystem::remove_all(tmpRoot, ec);
    std::filesystem::create_directories(assetsRoot, ec);

    const auto materialPath = assetsRoot / "Materials" / "BadSchema.material";
    WriteTextFile(materialPath,
                  "{\n"
                  "  \"schemaVersion\": 1,\n"
                  "  \"materialName\": \"Bad\",\n"
                  "  \"surfaceShader\": \"Materials/Surfaces/unlit_solid.glsl\",\n"
                  "  \"properties\": {},\n"
                  "  \"textures\": {}\n"
                  "}\n");

    MaterialAsset mat(GUID{}, materialPath);
    EXPECT_FALSE(mat.Load());
    EXPECT_TRUE(ErrorsContain(mat, "unsupported schemaVersion"));
}

// A .material that is not JSON, or whose field holds a value of the wrong type, is refused with the
// place or the field named, and never throws: the web build has no exception catching.
TEST(MaterialAssetParsing, RefusesUnreadableJsonNamingThePlaceOrTheField)
{

    MaterialAsset truncated(GUID{}, "Materials/Truncated.material");
    EXPECT_FALSE(truncated.LoadFromData(BytesOf(R"({"shader": "StandardPBR", )")));
    EXPECT_TRUE(ErrorsContain(truncated, "the file is not JSON (parse error at line 1, column"));

    MaterialAsset mistyped(GUID{}, "Materials/Mistyped.material");
    EXPECT_FALSE(mistyped.LoadFromData(BytesOf(R"({"schemaVersion": 3, "doubleSided": "yes"})")));
    EXPECT_TRUE(ErrorsContain(mistyped, "'doubleSided' is a string; write it as true or false"));

    // An authored key in a field name is escaped and cut to 64 bytes, its length given: a line
    // break in it would split the log line, and its length is the author's.
    // The key as JSON text: "a", an escaped line break, "b", then 200 more characters.
    const std::string longKey = R"(a\nb)" + std::string(200, 'k');
    MaterialAsset longKeyed(GUID{}, "Materials/LongKey.material");
    EXPECT_FALSE(longKeyed.LoadFromData(
        BytesOf(R"({"schemaVersion": 3, "textures": {")" + longKey + R"(": {"guid": 5}}})")));
    EXPECT_TRUE(ErrorsContain(longKeyed, R"('textures.a\nb)" + std::string(52, 'k') +
                                             "'... (217 bytes) is a number; write it as a string"));
}

// A property value that a material cannot hold is refused with the property named, so no load
// gives a document without it and no save writes the file without it.
TEST(MaterialAssetParsing, RefusesAPropertyValueThatAMaterialCannotHold)
{
    struct Case
    {
        std::string Key;
        std::string Value;
        std::string Refusal;
    };
    const std::string forms = "write it as true or false, a number or an array of numbers";
    const std::string floatRange = "write it as a number from -3.4e+38 to 3.4e+38";
    const std::string wholeRange = "write it as a whole number from -2147483648 to 2147483647";
    const std::string pastFloat = std::format("{}", 2.0 * std::numeric_limits<float>::max());
    const std::string pastInt32 = std::format("{}", std::int64_t{std::numeric_limits<std::int32_t>::max()} + 1);
    const std::string belowInt32 = std::format("{}", std::int64_t{std::numeric_limits<std::int32_t>::min()} - 1);
    const std::string pastInt64 = std::format("{}", std::numeric_limits<std::uint64_t>::max());
    const Case cases[] = {
        {"enableTransmission", R"("true")", "'properties.enableTransmission' is a string; " + forms},
        {"enableTransmission", "null", "'properties.enableTransmission' is null; " + forms},
        {"enableTransmission", "{}", "'properties.enableTransmission' is an object; " + forms},
        {"baseColor", R"([1, "0.5", 0.25, 1])", "'properties.baseColor[1]' is a string; write it as a number"},
        {"metallic", pastFloat, "'properties.metallic' is " + pastFloat + "; " + floatRange},
        {"baseColor", "[1, " + pastFloat + ", 0.25, 1]", "'properties.baseColor[1]' is " + pastFloat + "; " + floatRange},
        {"layerIndex", pastInt32, "'properties.layerIndex' is " + pastInt32 + "; " + wholeRange},
        {"layerIndex", belowInt32, "'properties.layerIndex' is " + belowInt32 + "; " + wholeRange},
        {"layerIndex", pastInt64, "'properties.layerIndex' is " + pastInt64 + "; " + wholeRange},
    };
    for (const Case& testCase : cases)
    {
        SCOPED_TRACE(testCase.Key + ": " + testCase.Value);
        MaterialAsset material(GUID{}, "Materials/Mistyped.material");
        const bool loaded = material.LoadFromData(BytesOf(
            R"({"schemaVersion": 3, "lightingModel": "StandardPBR", "properties": {"roughness": 0.5, ")" +
            testCase.Key + "\": " + testCase.Value + "}}"));
        const nlohmann::json saved = SerializeMaterialDocument(material.GetDocument());
        const nlohmann::json::json_pointer property("/properties/" + testCase.Key);
        EXPECT_FALSE(loaded) << "a save writes " << saved.value(property, nlohmann::json()).dump();
        EXPECT_TRUE(ErrorsContain(material, testCase.Refusal)) << material.GetErrors().size() << " errors";
    }
}

// A .material is parsed straight from the bytes it was read into: the whitespace an editor leaves
// around the document is skipped there, and the material loads as the bare document does.
TEST(MaterialAssetParsing, WhitespaceAroundTheDocumentLoadsTheSameMaterial)
{
    const std::string document = R"({"schemaVersion": 3, "materialName": "Padded", "lightingModel": "StandardPBR",)"
                                 R"( "surfaceShader": "surfaces/standard_surface.glsl", "doubleSided": true,)"
                                 R"( "properties": {"roughness": 0.25}})";

    MaterialAsset bare(GUID{}, "Materials/Bare.material");
    ASSERT_TRUE(bare.LoadFromData(BytesOf(document)));
    MaterialAsset padded(GUID{}, "Materials/Padded.material");
    ASSERT_TRUE(padded.LoadFromData(BytesOf(" \r\n\t" + document + "\n\n")))
        << (padded.GetErrors().empty() ? "" : padded.GetErrors().front());

    EXPECT_EQ(SerializeMaterialDocument(padded.GetDocument()).dump(),
              SerializeMaterialDocument(bare.GetDocument()).dump());
    EXPECT_TRUE(padded.GetDocument().doubleSided);
    EXPECT_FLOAT_EQ(std::get<float>(padded.GetDocument().properties.at("roughness")), 0.25f);
}

TEST(MaterialAssetParsing, MissingSurfaceShaderFailsFast)
{
    const auto tmpRoot = TestUtils::MakeUniqueTempDirectory("ge_material_parse_missing_surface");
    const auto assetsRoot = tmpRoot / "Assets";
    std::error_code ec;
    std::filesystem::remove_all(tmpRoot, ec);
    std::filesystem::create_directories(assetsRoot, ec);

    const auto materialPath = assetsRoot / "Materials" / "MissingSurface.material";
    WriteTextFile(materialPath,
                  "{\n"
                  "  \"schemaVersion\": 2,\n"
                  "  \"materialName\": \"MissingSurface\",\n"
                  "  \"lightingModel\": \"unlit\",\n"
                  "  \"properties\": {},\n"
                  "  \"textures\": {}\n"
                  "}\n");

    MaterialAsset mat(GUID{}, materialPath);
    EXPECT_FALSE(mat.Load());
    EXPECT_TRUE(ErrorsContain(mat, "missing required field 'surfaceShader'"));
}

TEST(MaterialAssetCompilation, LightingModelSelectsUnlitAdapter)
{
    const auto tmpRoot = TestUtils::MakeUniqueTempDirectory("ge_material_compile_unlit");
    const auto assetsRoot = tmpRoot / "Assets";
    std::error_code ec;
    std::filesystem::remove_all(tmpRoot, ec);
    std::filesystem::create_directories(assetsRoot, ec);

    // Provide a minimal surface shader file so compilation has something to include.
    const auto surfacePath = assetsRoot / "Materials" / "Surfaces" / "test_surface.glsl";
    WriteTextFile(surfacePath,
                  "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                  "  SurfaceOutput o = DefaultSurfaceOutput();\n"
                  "  o.baseColor = vec3(1.0, 0.0, 1.0);\n"
                  "  o.normalWS = normalize(sIn.normalWS);\n"
                  "  return o;\n"
                  "}\n");

    const auto materialPath = assetsRoot / "Materials" / "UnlitSelect.material";
    WriteTextFile(materialPath,
                  "{\n"
                  "  \"schemaVersion\": 2,\n"
                  "  \"materialName\": \"UnlitSelect\",\n"
                  "  \"lightingModel\": \"unlit\",\n"
                  "  \"surfaceShader\": \"Surfaces/test_surface.glsl\",\n"
                  "  \"properties\": {\"baseColor\": [1.0, 0.0, 1.0, 1.0]},\n"
                  "  \"textures\": {}\n"
                  "}\n");

    MaterialAsset mat(GUID{}, materialPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    Rendering::MaterialBuildContext ctx;
    ctx.AdapterShaderDir = TestPaths::StagedRenderingShadersDir();
    ctx.CacheRoot = tmpRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {assetsRoot};
    auto built = Rendering::BuildMaterialToShaderPackage(
        mat.GetDocument(), materialPath, mat.GetName(), ctx, Rendering::ShaderSourceKind::SpirV);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? "" : built.errors.front());
    ASSERT_NE(built.package, nullptr);

    // Composition is compiled in-memory (no _composed.frag written to disk); verify
    // the build produced + cached a shader package instead.
    EXPECT_FALSE(built.generatedShaderPkgPath.empty());
}

TEST(MaterialAssetCompilation, DefaultsToStandardForwardAdapter)
{
    const auto tmpRoot = TestUtils::MakeUniqueTempDirectory("ge_material_compile_forward_default");
    const auto assetsRoot = tmpRoot / "Assets";
    std::error_code ec;
    std::filesystem::remove_all(tmpRoot, ec);
    std::filesystem::create_directories(assetsRoot, ec);

    const auto surfacePath = assetsRoot / "Materials" / "Surfaces" / "test_surface.glsl";
    WriteTextFile(surfacePath,
                  "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                  "  SurfaceOutput o = DefaultSurfaceOutput();\n"
                  "  o.normalWS = normalize(sIn.normalWS);\n"
                  "  return o;\n"
                  "}\n");

    const auto materialPath = assetsRoot / "Materials" / "ForwardSelect.material";
    WriteTextFile(materialPath,
                  "{\n"
                  "  \"schemaVersion\": 2,\n"
                  "  \"materialName\": \"ForwardSelect\",\n"
                  "  \"surfaceShader\": \"Surfaces/test_surface.glsl\",\n"
                  "  \"properties\": {},\n"
                  "  \"textures\": {}\n"
                  "}\n");

    MaterialAsset mat(GUID{}, materialPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    Rendering::MaterialBuildContext ctx;
    ctx.AdapterShaderDir = TestPaths::StagedRenderingShadersDir();
    ctx.CacheRoot = tmpRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {assetsRoot};
    auto built = Rendering::BuildMaterialToShaderPackage(
        mat.GetDocument(), materialPath, mat.GetName(), ctx, Rendering::ShaderSourceKind::SpirV);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? "" : built.errors.front());
    ASSERT_NE(built.package, nullptr);

    // Composition is compiled in-memory (no _composed.frag written to disk); verify
    // the build produced + cached a shader package instead.
    EXPECT_FALSE(built.generatedShaderPkgPath.empty());
}

// ---- MaterialX (.mtlx) OpenPBR import ----

TEST(MaterialXImport, OpenPbrSurface_MapsToStandardPBR)
{
    const auto mtlxPath = WriteMtlx(kMtlxIridescentMetal, "ge_mtlx_map");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    const MaterialDocument& doc = mat.GetDocument();
    EXPECT_EQ(doc.lightingModel, "StandardPBR");
    EXPECT_EQ(doc.surfaceShader, "Surfaces/standard_pbr.glsl");
    EXPECT_TRUE(doc.shaderLocked);
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("metallic")), 1.0f);
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("roughness")), 0.18f);
    EXPECT_TRUE(std::get<bool>(doc.properties.at("enableClearCoat")));
    // OpenPBR coat_darkening absent + coat present -> imported as 1.0 (not our 0.0 material default).
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("coatDarkening")), 1.0f);
    EXPECT_TRUE(std::get<bool>(doc.properties.at("enableIridescence")));
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("thinFilmThickness")), 420.0f);
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("emissionLuminance")), 500.0f); // nits, direct
}

TEST(MaterialXImport, EditedProperty_RoundTripsToMtlx)
{
    const auto mtlxPath = WriteMtlx(kMtlxIridescentMetal, "ge_mtlx_roundtrip");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load());
    MaterialDocument doc = mat.GetDocument(); // copy
    doc.properties["roughness"] = 0.7f;       // edit a supported property
    ASSERT_TRUE(WriteMaterialX(mtlxPath.string(), doc));

    // Re-import: the edit persisted in MaterialX form and the untouched lobes survived.
    MaterialAsset mat2(GUID{}, mtlxPath);
    ASSERT_TRUE(mat2.Load());
    const MaterialDocument& doc2 = mat2.GetDocument();
    EXPECT_FLOAT_EQ(std::get<float>(doc2.properties.at("roughness")), 0.7f);
    EXPECT_TRUE(std::get<bool>(doc2.properties.at("enableIridescence")));
    EXPECT_FLOAT_EQ(std::get<float>(doc2.properties.at("thinFilmThickness")), 420.0f);
}

TEST(MaterialXImport, TextureDirectLink_PopulatesAlbedoSlot)
{
    const auto mtlxPath = WriteMtlx(kMtlxTexturedFlat, "ge_mtlx_tex_flat");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    const MaterialDocument& doc = mat.GetDocument();
    // No AssetManager on this thread -> the resolved path is stored verbatim (GUID resolution is
    // exercised in the editor). The path is resolved relative to the .mtlx directory.
    ASSERT_TRUE(doc.textures.count("albedoMap")) << "albedoMap not populated";
    EXPECT_NE(doc.textures.at("albedoMap").find("albedo.png"), std::string::npos);
    // Texture-driven base colour neutralises the constant tint so the map is not darkened.
    const auto& bc = std::get<std::vector<float>>(doc.properties.at("baseColor"));
    EXPECT_FLOAT_EQ(bc[0], 1.0f);
    EXPECT_FLOAT_EQ(bc[1], 1.0f);
    EXPECT_FLOAT_EQ(bc[2], 1.0f);
}

TEST(MaterialXImport, EmissionColor_ImportsAsTheEmissiveColor)
{
    const auto mtlxPath = WriteMtlx(kMtlxColoredEmission, "ge_mtlx_emission_color");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    const MaterialDocument& doc = mat.GetDocument();
    EXPECT_EQ(std::get<std::vector<float>>(doc.properties.at("emissive")), (std::vector<float>{1.0f, 0.5f, 0.25f}));
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("emissionLuminance")), 300.0f);
    EXPECT_FALSE(doc.textures.count("emissiveMap"));
}

// A texture on emission_color is the emission color: the surface multiplies it by a white color and
// the authored luminance.
TEST(MaterialXImport, TexturedEmissionColor_BindsTheMapUnderWhite)
{
    const auto mtlxPath = WriteMtlx(kMtlxTexturedEmission, "ge_mtlx_emission_tex");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    const MaterialDocument& doc = mat.GetDocument();
    ASSERT_TRUE(doc.textures.count("emissiveMap")) << "emissiveMap not populated";
    EXPECT_NE(doc.textures.at("emissiveMap").find("glow.png"), std::string::npos);
    EXPECT_EQ(std::get<std::vector<float>>(doc.properties.at("emissive")), (std::vector<float>{1.0f, 1.0f, 1.0f}));
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("emissionLuminance")), 300.0f);
}

TEST(MaterialXImport, SeparateRoughMetal_SwitchesToExtendedShader)
{
    const auto mtlxPath = WriteMtlx(kMtlxSeparateMaps, "ge_mtlx_tex_sep");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    const MaterialDocument& doc = mat.GetDocument();
    EXPECT_EQ(doc.surfaceShader, "Surfaces/standard_pbr_extended.glsl");
    ASSERT_TRUE(doc.textures.count("roughnessMap"));
    ASSERT_TRUE(doc.textures.count("metallicMap"));
    ASSERT_TRUE(doc.textures.count("normalMap"));
    EXPECT_NE(doc.textures.at("roughnessMap").find("rough.png"), std::string::npos);
    EXPECT_NE(doc.textures.at("metallicMap").find("metal.png"), std::string::npos);
    // The pass-through <normalmap> node is traced through to its backing <image>.
    EXPECT_NE(doc.textures.at("normalMap").find("normal.png"), std::string::npos);
    // Neutral factors so the maps drive roughness/metallic.
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("roughness")), 1.0f);
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("metallic")), 1.0f);
}

TEST(MaterialXImport, PackedRoughMetal_UsesCombinedSlotAndBaseShader)
{
    const auto mtlxPath = WriteMtlx(kMtlxPackedMR, "ge_mtlx_tex_packed");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    const MaterialDocument& doc = mat.GetDocument();
    // Same backing image -> the combined glTF metallic-roughness slot, base shader (batch-mergeable).
    EXPECT_EQ(doc.surfaceShader, "Surfaces/standard_pbr.glsl");
    ASSERT_TRUE(doc.textures.count("metallicRoughnessMap"));
    EXPECT_FALSE(doc.textures.count("roughnessMap"));
    EXPECT_FALSE(doc.textures.count("metallicMap"));
}

TEST(MaterialXImport, ThinWalled_DisablesThickTransmission)
{
    const char* kThin = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="transmission_weight" type="float" value="1.0"/>
    <input name="thin_walled" type="boolean" value="true"/>
  </open_pbr_surface>
</materialx>)MTLX";
    const char* kThick = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="transmission_weight" type="float" value="1.0"/>
  </open_pbr_surface>
</materialx>)MTLX";

    MaterialAsset thin(GUID{}, WriteMtlx(kThin, "ge_mtlx_thinwalled_thin"));
    ASSERT_TRUE(thin.Load());
    EXPECT_TRUE(std::get<bool>(thin.GetDocument().properties.at("enableTransmission")));
    EXPECT_FALSE(std::get<bool>(thin.GetDocument().properties.at("enableTransmissionThick")));

    MaterialAsset thick(GUID{}, WriteMtlx(kThick, "ge_mtlx_thinwalled_thick"));
    ASSERT_TRUE(thick.Load());
    // thin_walled defaults to false in OpenPBR -> volumetric -> our thick path.
    EXPECT_TRUE(std::get<bool>(thick.GetDocument().properties.at("enableTransmissionThick")));
}

TEST(MaterialXImport, CoatColor_ImportsAndRoundTrips)
{
    const char* kCoat = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="coat_weight" type="float" value="1.0"/>
    <input name="coat_color" type="color3" value="0.9, 0.1, 0.1"/>
  </open_pbr_surface>
</materialx>)MTLX";
    const auto mtlxPath = WriteMtlx(kCoat, "ge_mtlx_coatcolor");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());
    const auto& cc = std::get<std::vector<float>>(mat.GetDocument().properties.at("coatColor"));
    EXPECT_FLOAT_EQ(cc[0], 0.9f);
    EXPECT_FLOAT_EQ(cc[1], 0.1f);
    EXPECT_FLOAT_EQ(cc[2], 0.1f);

    // Round-trips back into the .mtlx (coat is enabled), then re-imports unchanged.
    ASSERT_TRUE(WriteMaterialX(mtlxPath.string(), mat.GetDocument()));
    const std::string out = ReadTextFile(mtlxPath);
    EXPECT_NE(out.find("coat_color"), std::string::npos);
    MaterialAsset mat2(GUID{}, mtlxPath);
    ASSERT_TRUE(mat2.Load());
    const auto& cc2 = std::get<std::vector<float>>(mat2.GetDocument().properties.at("coatColor"));
    EXPECT_FLOAT_EQ(cc2[0], 0.9f);
}

TEST(MaterialXImport, ThinWalled_RoundTrips)
{
    const char* kThin = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="transmission_weight" type="float" value="1.0"/>
    <input name="thin_walled" type="boolean" value="true"/>
  </open_pbr_surface>
</materialx>)MTLX";
    const auto mtlxPath = WriteMtlx(kThin, "ge_mtlx_thinwalled_rt");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load());
    ASSERT_FALSE(std::get<bool>(mat.GetDocument().properties.at("enableTransmissionThick")));

    ASSERT_TRUE(WriteMaterialX(mtlxPath.string(), mat.GetDocument()));
    EXPECT_NE(ReadTextFile(mtlxPath).find("thin_walled"), std::string::npos); // thick/thin choice persists

    MaterialAsset mat2(GUID{}, mtlxPath);
    ASSERT_TRUE(mat2.Load());
    EXPECT_FALSE(std::get<bool>(mat2.GetDocument().properties.at("enableTransmissionThick")));
}

TEST(MaterialXImport, RoughnessOnlyTexture_DielectricUsesExtendedRoughnessMap)
{
    // A roughness texture with the default (zero) metalness is a dielectric — it imports to the
    // extended surface with only roughnessMap; metallic stays 0 (the extended metallicMap default),
    // which is exactly correct. (Non-zero uniform metalness without a metal map is the warned gap.)
    const char* kRoughOnly = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <nodegraph name="NG">
    <image name="rough_tex" type="float"><input name="file" type="filename" value="r.png"/></image>
    <output name="rough_out" type="float" nodename="rough_tex"/>
  </nodegraph>
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="specular_roughness" type="float" nodegraph="NG" output="rough_out"/>
  </open_pbr_surface>
</materialx>)MTLX";
    const auto mtlxPath = WriteMtlx(kRoughOnly, "ge_mtlx_roughonly");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());
    const MaterialDocument& doc = mat.GetDocument();
    EXPECT_EQ(doc.surfaceShader, "Surfaces/standard_pbr_extended.glsl");
    ASSERT_TRUE(doc.textures.count("roughnessMap"));
    EXPECT_FALSE(doc.textures.count("metallicMap"));
    EXPECT_FALSE(doc.textures.count("metallicRoughnessMap"));
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("roughness")), 1.0f); // map drives it
    EXPECT_FLOAT_EQ(std::get<float>(doc.properties.at("metallic")), 0.0f);  // dielectric, correct
}

TEST(MaterialXImport, MinimalDoc_RoundTripsWithoutDefaultChurn)
{
    const char* kMinimal = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="base_color" type="color3" value="0.1, 0.2, 0.3"/>
    <input name="base_metalness" type="float" value="1.0"/>
  </open_pbr_surface>
</materialx>)MTLX";
    const auto mtlxPath = WriteMtlx(kMinimal, "ge_mtlx_churn");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load());
    ASSERT_TRUE(WriteMaterialX(mtlxPath.string(), mat.GetDocument()));

    const std::string out = ReadTextFile(mtlxPath);
    // Authored inputs survive.
    EXPECT_NE(out.find("base_color"), std::string::npos);
    EXPECT_NE(out.find("base_metalness"), std::string::npos);
    // Default-valued, unauthored inputs are NOT written (no churn).
    EXPECT_EQ(out.find("specular_ior"), std::string::npos);
    EXPECT_EQ(out.find("fuzz_color"), std::string::npos);
    EXPECT_EQ(out.find("coat_roughness"), std::string::npos);
    EXPECT_EQ(out.find("subsurface_color"), std::string::npos);
    EXPECT_EQ(out.find("thin_film_ior"), std::string::npos);
}

#if defined(_MSC_VER)
#pragma warning(pop)
#endif


// ---- Textures that the file names by their path only ----

namespace
{

// A project of one material and the files that it can name.
class MaterialTexturePaths : public testing::Test
{
  protected:
    void SetUp() override
    {
        WriteTextFile(m_Assets / "Textures" / "bark.png", "a picture");
        WriteTextFile(m_Assets / "Textures" / "notes.txt", "no picture");
        WriteTextFile(m_Root.Path() / "outside.png", "a picture outside the project");
        ASSERT_TRUE(m_Manager.Initialize(m_Assets, nullptr, m_Root.Path() / "AssetDatabase.assetdb",
                                         m_Root.Path() / ".Cache" / "AssetDatabase"));
    }
    void TearDown() override { m_Manager.Shutdown(); }

    // The document of a material in the project whose albedo map is `albedoMap`, a JSON value.
    MaterialDocument Load(const std::string& albedoMap, const std::filesystem::path& folder)
    {
        const std::filesystem::path file = folder / "Bark.material";
        WriteTextFile(file, R"({"schemaVersion": 3, "lightingModel": "StandardPBR", "textures": {"albedoMap": )" +
                                albedoMap + "}}");
        const AssetManager::ScopedThreadAssetManager loading(&m_Manager);
        MaterialAsset material(GUID::Generate(), file);
        EXPECT_TRUE(material.Load()) << albedoMap;
        return material.GetDocument();
    }
    MaterialDocument Load(const std::string& albedoMap) { return Load(albedoMap, m_Assets / "Materials"); }

    std::string GuidOf(const std::filesystem::path& file) const
    {
        return m_Manager.GetRegistry().GetAssetGUID(file).ToString();
    }

    TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge-material-texture-paths")};
    std::filesystem::path m_Assets = m_Root.Path() / "Assets";
    AssetManager m_Manager;
};

nlohmann::json SavedAlbedoMap(const MaterialDocument& document)
{
    return SerializeMaterialDocument(document).at("textures").at("albedoMap");
}

} // namespace

TEST_F(MaterialTexturePaths, ATextureNamedByItsPathOnlyTakesTheGuidOfItsFile)
{
    for (const char* albedoMap : {R"({"path": "Textures/bark.png"})", R"("Textures/bark.png")",
                                        R"({"guid": "", "path": "Textures/bark.png"})"})
    {
        SCOPED_TRACE(albedoMap);
        const MaterialDocument document = Load(albedoMap);
        const std::string guid = GuidOf(m_Assets / "Textures" / "bark.png");
        ASSERT_FALSE(GUID(guid).IsNull()) << "the load did not register the picture";
        EXPECT_EQ(document.textures.at("albedoMap"), guid);
        EXPECT_EQ(SavedAlbedoMap(document), nlohmann::json({{"guid", guid}, {"path", "Textures/bark.png"}}));
    }
}

TEST_F(MaterialTexturePaths, APathWithoutATextureStaysTheReference)
{
    const std::string outside = nlohmann::json(PathToUtf8(m_Root.Path() / "outside.png")).dump();
    const std::vector<std::string> paths{R"("Textures/lost.png")", R"("Textures/notes.txt")", R"("Textures")", outside};
    std::vector<std::string> log;
    {
        TestLog::ScopedEngineLogCapture capture(&log);
        for (const std::string& path : paths)
        {
            SCOPED_TRACE(path);
            const MaterialDocument document = Load(R"({"tiling": [2.0, 3.0], "path": )" + path + "}");
            EXPECT_EQ(nlohmann::json(document.textures.at("albedoMap")).dump(), path);
            const nlohmann::json saved = SavedAlbedoMap(document);
            EXPECT_EQ(saved.at("path").dump(), path);
            EXPECT_FALSE(saved.contains("guid")) << saved.dump();
            EXPECT_EQ(saved.at("tiling"), nlohmann::json({2.0, 3.0}));
        }
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(log, "Asset file does not exist"), 0u)
        << "the load asked the registry for a file that is not there";
}

TEST(MaterialAssetParsing, ATexturePathIsNoGuidAndNoImageOfTheModel)
{
    EXPECT_TRUE(IsTexturePath("Textures/bark.png"));
    for (const char* other : {"", "__embedded:3", "00000000-0000-0000-0000-000000000000",
                              "12345678-9abc-def0-1234-56789abcdef0", "123456789abcdef0123456789abcdef0"})
        EXPECT_FALSE(IsTexturePath(other)) << other;

    MaterialDocument document{};
    document.textures["albedoMap"] = "123456789abcdef0123456789abcdef0";
    document.texturePaths["albedoMap"] = "Textures/bark.png";
    EXPECT_EQ(SavedAlbedoMap(document), nlohmann::json({{"guid", "123456789abcdef0123456789abcdef0"},
                                                        {"path", "Textures/bark.png"}}));
}

// A package and the project can each hold a file at the same path. A package's material means its own.
TEST_F(MaterialTexturePaths, AMaterialOfAPackageTakesThePackagesTexture)
{
    const std::filesystem::path package = m_Root.Path() / "Package";
    WriteTextFile(package / "Textures" / "bark.png", "the package's picture");
    AssetSourceDesc source{};
    source.Alias = "kit";
    source.Root = package;
    source.RequiresScan = false;
    source.RegisterFileWatcher = false;
    ASSERT_TRUE(m_Manager.RegisterSource(source));

    const std::string reference = R"({"path": "Textures/bark.png"})";
    const std::string ofPackage = Load(reference, package / "Materials").textures.at("albedoMap");
    const std::string ofProject = Load(reference).textures.at("albedoMap");
    EXPECT_EQ(ofPackage, GuidOf(package / "Textures" / "bark.png"));
    EXPECT_EQ(ofProject, GuidOf(m_Assets / "Textures" / "bark.png"));
    EXPECT_NE(ofPackage, ofProject);
}

// The image of a MaterialX document is a file inside the folder the document belongs to: a leading '/' means that
// folder, and a path that walks out of it is not imported. With no AssetManager the folder is the document's own.
TEST(MaterialXImport, AnImagePathStaysInsideTheFolderOfItsDocument)
{
    static const char* kMtlx = R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <image name="base_tex" type="color3">
    <input name="file" type="filename" value="../../escaped.png" colorspace="srgb_texture"/>
  </image>
  <image name="glow_tex" type="color3">
    <input name="file" type="filename" value="/textures/glow.png" colorspace="srgb_texture"/>
  </image>
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="base_color" type="color3" nodename="base_tex"/>
    <input name="emission_color" type="color3" nodename="glow_tex"/>
  </open_pbr_surface>
</materialx>)MTLX";
    const auto mtlxPath = WriteMtlx(kMtlx, "ge_mtlx_tex_inside");

    MaterialAsset mat(GUID{}, mtlxPath);
    ASSERT_TRUE(mat.Load()) << (mat.GetErrors().empty() ? "" : mat.GetErrors().front());

    const MaterialDocument& doc = mat.GetDocument();
    EXPECT_FALSE(doc.textures.count("albedoMap")) << doc.textures.at("albedoMap");
    ASSERT_TRUE(doc.textures.count("emissiveMap"));
    EXPECT_EQ(PathFromUtf8(doc.textures.at("emissiveMap")),
              (mtlxPath.parent_path() / "textures" / "glow.png").lexically_normal());
}

namespace
{

// A MaterialX document whose base color is the image at `file`.
std::string MtlxWithImage(const std::string& file)
{
    return R"MTLX(<?xml version="1.0"?>
<materialx version="1.39">
  <image name="base_tex" type="color3">
    <input name="file" type="filename" value=")MTLX" +
           file + R"MTLX(" colorspace="srgb_texture"/>
  </image>
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="base_color" type="color3" nodename="base_tex"/>
  </open_pbr_surface>
</materialx>)MTLX";
}

class TargetPaths final : public DepEdgeSink
{
  public:
    explicit TargetPaths(std::filesystem::path sourceRoot) : DepEdgeSink(std::move(sourceRoot)) {}
    void Emit(DepEdge edge) override { Paths.push_back(edge.TargetPath); }
    std::vector<std::string> Paths;
};

} // namespace

// A MaterialX document belongs to the root of its asset source. "../Textures/bark.png" from a document in a folder of
// the source takes the GUID of its file; the same spelling from a document at the root of the source is not imported.
TEST_F(MaterialTexturePaths, AMaterialXImageWalksUpInsideTheAssetSourceOfItsDocument)
{
    const auto load = [this](const std::filesystem::path& file) {
        WriteTextFile(file, MtlxWithImage("../Textures/bark.png"));
        const AssetManager::ScopedThreadAssetManager loading(&m_Manager);
        MaterialAsset material(GUID::Generate(), file);
        EXPECT_TRUE(material.Load()) << (material.GetErrors().empty() ? "" : material.GetErrors().front());
        return material.GetDocument();
    };
    const MaterialDocument inside = load(m_Assets / "Materials" / "Bark.mtlx");
    const MaterialDocument outside = load(m_Assets / "Bark.mtlx");
    ASSERT_TRUE(inside.textures.count("albedoMap"));
    EXPECT_EQ(inside.textures.at("albedoMap"), GuidOf(m_Assets / "Textures" / "bark.png"));
    EXPECT_FALSE(outside.textures.count("albedoMap")) << outside.textures.at("albedoMap");
}

// The dependency scan of a MaterialX document names the same images that its import takes: one inside the asset
// source is an edge, and one outside it is none.
TEST_F(MaterialTexturePaths, TheDependencyScanOfAMaterialXDocumentNamesOnlyImagesInsideItsAssetSource)
{
    const auto scan = [this](const std::filesystem::path& file) {
        WriteTextFile(file, MtlxWithImage("../Textures/bark.png"));
        AssetMetadata metadata;
        metadata.Path = file;
        TargetPaths sink(m_Manager.GetRegistry().GetSourceRootOf(file));
        EXPECT_TRUE(MaterialAssetParser().ExtractDependencies(GUID::Generate(), metadata, sink));
        return sink.Paths;
    };
    EXPECT_EQ(scan(m_Assets / "Materials" / "Bark.mtlx"),
              std::vector<std::string>{PathToUtf8(m_Assets / "Textures" / "bark.png")});
    EXPECT_TRUE(scan(m_Assets / "Bark.mtlx").empty());
}

// The export's cook parses a MaterialX document with no AssetManager on the thread, so that the parse registers
// nothing. "../Textures/bark.png" from a document in a folder of the asset source still binds its picture as color,
// and an image that no asset holds stays without a GUID.
TEST_F(MaterialTexturePaths, TheCookBindsAMaterialXImageThatWalksUpInsideTheAssetSourceOfItsDocument)
{
    const std::filesystem::path bark = m_Assets / "Textures" / "bark.png";
    const GUID barkGuid = m_Manager.GetRegistry().GetOrCreateAssetGUID(bark);
    ASSERT_FALSE(barkGuid.IsNull());
    const auto cook = [&](const std::string& image) {
        const std::filesystem::path relative = std::filesystem::path("Materials") / "Bark.mtlx";
        WriteTextFile(m_Assets / relative, MtlxWithImage(image));
        AssetManifest manifest;
        manifest.entries.push_back({barkGuid, AssetType::Texture, bark, "Textures/bark.png", "project"});
        manifest.entries.push_back({GUID::Generate(), AssetType::Material, m_Assets / relative, relative, "project"});
        return CollectPackagedTextureBindings(m_Assets, manifest, m_Manager);
    };
    const auto bindings = cook("../Textures/bark.png");
    const PackagedTextureBinding* binding = bindings.Find(barkGuid);
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->Usage, TextureCookUsage::Color);
    EXPECT_TRUE(cook("../Textures/never.png").Empty());
    EXPECT_TRUE(m_Manager.GetRegistry().GetAssetGUID(m_Assets / "Textures" / "never.png").IsNull());
}
