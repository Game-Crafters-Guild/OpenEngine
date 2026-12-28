// Declared properties in the composed shader: ShaderComposer replaces the
// adapters' `// GE_DECLARED_PROPERTIES` marker with the program's GE_Props struct,
// the Props accessor and GE_LoadDeclaredProperties(), which reads every packed
// lane (or a compile-time constant for an adapter read no producer stores). A
// declaration error is a compose failure whose lines carry file:line.

#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Source/Materials/Shader/AdapterMaterialReads.h"
#include "TestUtils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

void WriteFile(const fs::path& p, const std::string& contents)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << contents;
}

struct TempMaterialDir
{
    fs::path Root;
    explicit TempMaterialDir(const char* prefix)
    {
        static std::atomic<uint32_t> counter{0};
        Root = fs::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) +
                "_" + std::to_string(counter.fetch_add(1)));
        fs::create_directories(Root);
    }
    ~TempMaterialDir()
    {
        std::error_code ec;
        fs::remove_all(Root, ec);
    }
};

ComposedShaderSource ComposeSurface(const TempMaterialDir& dir, const std::string& surfaceSource,
                                    std::vector<std::string>& errors, const std::string& vertexModifier = {})
{
    WriteFile(dir.Root / "props_surface.glsl", surfaceSource);
    if (!vertexModifier.empty())
        WriteFile(dir.Root / "props_modifier.glsl", vertexModifier);

    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "props_surface.glsl";
    if (!vertexModifier.empty())
        doc.vertexModifier = "props_modifier.glsl";

    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.lightingModel = LightingModel::kStandardPBR;
    if (!vertexModifier.empty())
        key.materialKeywords = key.materialKeywords | MaterialKeyword::HasVertexMod;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = Tests::GetAdapterShaderDir();
    return ShaderComposer::Compose(doc, key, dir.Root, ctx, &errors);
}

// A shader file of the authored tree, or empty when the file does not open.
std::string ReadShaderSource(const char* relativePath)
{
    std::ifstream file(Tests::GetRenderingShadersDir() / relativePath, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// The text of `struct SurfaceOutput { ... };`, or empty when `source` has none.
std::string SurfaceOutputStruct(const std::string& source)
{
    const size_t begin = source.find("struct SurfaceOutput");
    if (begin == std::string::npos)
        return {};
    return source.substr(begin, source.find("};", begin) - begin);
}

// The defines that the keyword adds to a variant's preamble (GenerateDefines).
std::vector<std::string> KeywordDefines(MaterialKeyword keyword)
{
    ShaderVariantKey base{};
    ShaderVariantKey keyed{};
    keyed.materialKeywords = keyword;
    const std::vector<std::string> baseDefines = GenerateDefines(base, "StandardPBR");
    std::vector<std::string> defines;
    for (const std::string& define : GenerateDefines(keyed, "StandardPBR"))
        if (std::find(baseDefines.begin(), baseDefines.end(), define) == baseDefines.end())
            defines.push_back(define);
    return defines;
}

// True when the `#if` line `condition` is true only while `define` is defined: `#ifdef define`, or
// `defined(define)` without a `!` before it.
bool ConditionRequires(const std::string& condition, const std::string& define)
{
    if (condition == "#ifdef " + define)
        return true;
    const std::string term = "defined(" + define + ")";
    for (size_t at = condition.find(term); at != std::string::npos; at = condition.find(term, at + 1))
        if (at == 0 || condition[at - 1] != '!')
            return true;
    return false;
}

// For each `Props.<name>` read in `source` outside a `//` comment, the conditions of the `#if` blocks
// that hold it. An `#ifndef` or an `#else` holds no condition that a define turns on.
std::vector<std::vector<std::string>> ConditionsOfEachRead(const std::string& source, const std::string& name)
{
    std::vector<std::vector<std::string>> reads;
    std::vector<std::string> open;
    std::istringstream lines(source);
    std::string line;
    while (std::getline(lines, line))
    {
        while (!line.empty() && (line.back() == '\\' || line.back() == '\r'))
        {
            const bool continues = line.back() == '\\';
            line.pop_back();
            std::string next;
            if (continues && std::getline(lines, next))
                line += next;
        }
        const size_t first = line.find_first_not_of(" \t");
        const std::string trimmed = first == std::string::npos ? std::string() : line.substr(first);
        if (trimmed.rfind("#ifndef", 0) == 0)
            open.push_back({});
        else if (trimmed.rfind("#if", 0) == 0)
            open.push_back(trimmed);
        else if (trimmed.rfind("#elif", 0) == 0 && !open.empty())
            open.back() = "#if" + trimmed.substr(5);
        else if (trimmed.rfind("#else", 0) == 0 && !open.empty())
            open.back().clear();
        else if (trimmed.rfind("#endif", 0) == 0 && !open.empty())
            open.pop_back();
        const std::string code = line.substr(0, line.find("//"));
        const std::string read = "Props." + name;
        for (size_t at = code.find(read); at != std::string::npos; at = code.find(read, at + 1))
        {
            const size_t end = at + read.size();
            if (end < code.size() && (std::isalnum(static_cast<unsigned char>(code[end])) || code[end] == '_'))
                continue;
            reads.push_back(open);
        }
    }
    return reads;
}

// True when one of `conditions` is true only while one of `defines` is defined.
bool AnyConditionRequires(const std::vector<std::string>& conditions, const std::vector<std::string>& defines)
{
    for (const std::string& condition : conditions)
        for (const std::string& define : defines)
            if (ConditionRequires(condition, define))
                return true;
    return false;
}

// The keywords whose defines hold every read in `readConditions`.
std::vector<MaterialKeyword> KeywordsHoldingEveryRead(const std::vector<std::vector<std::string>>& readConditions)
{
    constexpr uint32_t kKeywordBits = 64;
    std::vector<MaterialKeyword> keywords;
    for (uint32_t bit = 0; bit < kKeywordBits; ++bit)
    {
        const MaterialKeyword keyword = static_cast<MaterialKeyword>(uint64_t(1) << bit);
        const std::vector<std::string> defines = KeywordDefines(keyword);
        if (defines.empty())
            continue;
        bool holdsEveryRead = true;
        for (const std::vector<std::string>& conditions : readConditions)
            holdsEveryRead = holdsEveryRead && AnyConditionRequires(conditions, defines);
        if (holdsEveryRead)
            keywords.push_back(keyword);
    }
    return keywords;
}

const char* kDeclaredSurface =
    "// @property color tint \"Tint\" default=1,0.55,0.2 hdr\n"
    "// @property float power default=2 range=0,8\n"
    "// @property vec2 scroll default=0,0.2\n"
    "// @property bool flag default=true\n"
    "// @property int count default=3\n"
    "// @property enum axis values=UV,WorldY,Radial default=WorldY\n"
    "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
    "    SurfaceOutput o = DefaultSurfaceOutput();\n"
    "    o.baseColor = Props.tint * Props.power * (Props.flag ? 1.0 : 0.5) * float(Props.count) * float(Props.axis);\n"
    "    o.baseColor.xy += Props.scroll;\n"
    "    return o;\n"
    "}\n";

} // namespace

TEST(ComposeDeclaredProperties, EmitsStructAccessorAndLaneReadsPerType)
{
    TempMaterialDir dir("ge_props_emit");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir, kDeclaredSurface, errors);
    for (const auto& e : errors)
        ADD_FAILURE() << e;
    ASSERT_TRUE(result.IsValid());
    const std::string& fs = result.fragmentSource;

    EXPECT_NE(fs.find("struct GE_Props\n{\n"), std::string::npos);
    EXPECT_NE(fs.find("    vec3 tint;\n"), std::string::npos);
    EXPECT_NE(fs.find("    float power;\n"), std::string::npos);
    EXPECT_NE(fs.find("    vec2 scroll;\n"), std::string::npos);
    EXPECT_NE(fs.find("    bool flag;\n"), std::string::npos);
    EXPECT_NE(fs.find("    int count;\n"), std::string::npos);
    EXPECT_NE(fs.find("    int axis;\n"), std::string::npos);
    EXPECT_NE(fs.find("#define Props ge_Props\n"), std::string::npos);
    EXPECT_NE(fs.find("void GE_LoadDeclaredProperties()\n"), std::string::npos);

    // Greedy first-fit: tint .xyz of lane 0, power in its .w, scroll on lane 1 .xy,
    // flag .z, count .w, axis on lane 2 .x. Bool compares, int/enum bit-cast.
    EXPECT_NE(fs.find("ge_Props.tint = ge_MatData.uParams[0].xyz;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.power = ge_MatData.uParams[0].w;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.scroll = ge_MatData.uParams[1].xy;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.flag = (ge_MatData.uParams[1].z != 0.0);"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.count = floatBitsToInt(ge_MatData.uParams[1].w);"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.axis = floatBitsToInt(ge_MatData.uParams[2].x);"), std::string::npos);

    // The marker is gone and the adapter's own lines stay addressable.
    EXPECT_EQ(fs.find("// GE_DECLARED_PROPERTIES\n"), std::string::npos);
    EXPECT_NE(fs.find("#line "), std::string::npos);

    ASSERT_NE(result.declaredProperties, nullptr);
    EXPECT_TRUE(result.declaredProperties->HasSurfaceDeclarations);
    EXPECT_NE(result.declaredProperties->Find("tint"), nullptr);
}

TEST(ComposeDeclaredProperties, AdapterReadsUndeclaredByTheSurfaceBecomeConstants)
{
    TempMaterialDir dir("ge_props_const");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir, kDeclaredSurface, errors);
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    const std::string& fs = result.fragmentSource;
    EXPECT_NE(fs.find("ge_Props.alphaCutoff = 0.5;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.specularIor = 1.5;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.transmissionColor = vec3(1.0, 1.0, 1.0);"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.transmissionWeight = 0.0;"), std::string::npos);
    EXPECT_EQ(fs.find("ge_Props.alphaCutoff = ge_MatData"), std::string::npos);
    EXPECT_EQ(fs.find("GE_SEED_DECLARED_SURFACE_OUTPUT"), std::string::npos)
        << "a surface that declares no seed key composes no seed";
}

// A surface that declares an adapter read which is also a SurfaceOutput field gets it in
// DefaultSurfaceOutput() without writing it; the keys it does not declare keep the
// constants DefaultSurfaceOutput() sets.
TEST(ComposeDeclaredProperties, DeclaredSurfaceOutputKeysSeedTheDefaultOutput)
{
    TempMaterialDir dir("ge_props_seed");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "// @property float transmissionWeight default=0 range=0,1\n"
                                       "// @property float specularIor default=1.5\n"
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n",
                                       errors);
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    const std::string& fs = result.fragmentSource;
    EXPECT_NE(fs.find("#define GE_SEED_DECLARED_SURFACE_OUTPUT\n"), std::string::npos);
    EXPECT_NE(fs.find("void GE_SeedDeclaredSurfaceOutput(inout SurfaceOutput o)\n{\n"
                      "    o.specularIor = Props.specularIor;\n"
                      "    o.transmissionWeight = Props.transmissionWeight;\n}\n"),
              std::string::npos)
        << "one copy per declared seed key, none for the undeclared transmissionColor";
    EXPECT_EQ(result.vertexSource.find("GE_SeedDeclaredSurfaceOutput"), std::string::npos)
        << "the vertex adapter has no SurfaceOutput";
}

// kAdapterMaterialReads lists the adapter's own `@property` lines. SeedsSurfaceOutput is true exactly
// for a SurfaceOutput field, and a surface that declares every read gets a seed copy for exactly those.
TEST(ComposeDeclaredProperties, TheAdapterReadListMatchesTheAdapterAndDrivesTheSeed)
{
    const std::string adapter = ReadShaderSource("Adapters/adapter_forward.glsl");
    ASSERT_FALSE(adapter.empty()) << "Shaders/Adapters/adapter_forward.glsl is missing";
    const std::string surfaceOutput = SurfaceOutputStruct(ReadShaderSource("Includes/surface_io.glsl"));
    ASSERT_FALSE(surfaceOutput.empty()) << "Shaders/Includes/surface_io.glsl has no struct SurfaceOutput";
    const ShaderPropertyTable reads =
        ParseDeclaredProperties({adapter, "adapter_forward.glsl", ShaderPropertyOrigin::Adapter});
    ASSERT_TRUE(reads.Errors.empty());
    ASSERT_EQ(reads.Properties.size(), kAdapterMaterialReads.size());
    std::string surface;
    for (size_t index = 0; index < kAdapterMaterialReads.size(); ++index)
    {
        const ShaderProperty& read = reads.Properties[index];
        EXPECT_EQ(read.Name, kAdapterMaterialReads[index].Name)
            << "adapter line " << read.SourceLine << ": list it in kAdapterMaterialReads";
        EXPECT_EQ(kAdapterMaterialReads[index].SeedsSurfaceOutput,
                  surfaceOutput.find(" " + read.Name + ";") != std::string::npos)
            << read.Name << ": SeedsSurfaceOutput is true exactly when SurfaceOutput has the field";
        surface += "// @property " + std::string(ShaderPropertyTypeName(read.Type)) + " " + read.Name + "\n";
    }
    surface += "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n";

    TempMaterialDir dir("ge_props_seed_all");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir, surface, errors);
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    for (const AdapterMaterialRead& read : kAdapterMaterialReads)
    {
        const std::string copy = "    o." + std::string(read.Name) + " = Props." + std::string(read.Name) + ";\n";
        EXPECT_EQ(result.fragmentSource.find(copy) != std::string::npos, read.SeedsSurfaceOutput) << read.Name;
    }
}

// The adapter reads a read that seeds no SurfaceOutput field only in its own `#if` blocks: ReadUnder is
// the one keyword whose define holds every read, or None when no keyword does. A seeded read reaches the
// shading through its SurfaceOutput field, so the adapter's blocks do not hold its gate.
TEST(ComposeDeclaredProperties, TheReadListsKeywordIsTheOneTheAdapterReadsUnder)
{
    const std::string adapter = ReadShaderSource("Adapters/adapter_forward.glsl");
    ASSERT_FALSE(adapter.empty()) << "Shaders/Adapters/adapter_forward.glsl is missing";
    size_t checked = 0;
    for (const AdapterMaterialRead& read : kAdapterMaterialReads)
    {
        if (read.SeedsSurfaceOutput)
            continue;
        const auto readConditions = ConditionsOfEachRead(adapter, std::string(read.Name));
        ASSERT_FALSE(readConditions.empty()) << read.Name << ": the adapter has no Props." << read.Name;
        const std::vector<MaterialKeyword> holding = KeywordsHoldingEveryRead(readConditions);
        if (read.ReadUnder == MaterialKeyword::None)
            EXPECT_TRUE(holding.empty()) << read.Name << ": a keyword holds every read; name it in ReadUnder";
        else
            EXPECT_NE(std::find(holding.begin(), holding.end(), read.ReadUnder), holding.end())
                << read.Name << ": a read sits outside the #if blocks of ReadUnder's define";
        ++checked;
    }
    EXPECT_GT(checked, 0u) << "no read without a seed; this test checks nothing";
}

TEST(ComposeDeclaredProperties, ASeededSurfaceCompilesThroughShaderc)
{
    TempMaterialDir dir("ge_props_seed_compile");
    const fs::path materialDir = dir.Root / "Materials";
    WriteFile(materialDir / "seeded_surface.glsl",
              "// @property color transmissionColor default=1,1,1\n"
              "// @property float transmissionWeight default=0 range=0,1\n"
              "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n");

    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "Seeded";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "seeded_surface.glsl";
    doc.properties["enableTransmission"] = true;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = Tests::GetAdapterShaderDir();
    ctx.CacheRoot = dir.Root / "Cache";
    const auto result = BuildMaterialToShaderPackage(doc, materialDir / "Seeded.material", "Seeded", ctx,
                                                     ShaderSourceKind::SpirV,
                                                     MaterialKeyword::Instanced | MaterialKeyword::Transmission);
    for (const auto& e : result.errors)
        if (e.find("shaderc is not available") != std::string::npos)
            GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : result.errors)
        ADD_FAILURE() << "Build error: " << e;
    EXPECT_TRUE(result.success);
}

TEST(ComposeDeclaredProperties, SurfaceRedeclaringAnAdapterReadSharesTheFirstLane)
{
    TempMaterialDir dir("ge_props_share");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "// @property float alphaCutoff default=0.3\n"
                                       "// @property color tint\n"
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                                       "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                                       "    o.baseColor = Props.tint; o.opacity = Props.alphaCutoff; return o; }\n",
                                       errors);
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    EXPECT_NE(result.fragmentSource.find("ge_Props.alphaCutoff = ge_MatData.uParams[0].x;"), std::string::npos);
    EXPECT_NE(result.fragmentSource.find("ge_Props.tint = ge_MatData.uParams[1].xyz;"), std::string::npos);
}

TEST(ComposeDeclaredProperties, UndeclaredSurfaceBindsAdapterReadsToTheirLegacyLanes)
{
    // A surface without declarations is still wired through the registry's
    // hand-typed table: alphaCutoff at uParams3.y, specularIor at uParams14.x,
    // transmission at uParams15 — lanes 4, 15 and 16 of the array.
    TempMaterialDir dir("ge_props_legacy");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                                       "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                                       "    o.baseColor = Mat.uBaseColor.rgb; o.metallic = Mat.uParams0.x; return o; }\n",
                                       errors);
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    const std::string& fs = result.fragmentSource;
    EXPECT_NE(fs.find("ge_Props.alphaCutoff = ge_MatData.uParams[4].y;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.specularIor = ge_MatData.uParams[15].x;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.transmissionColor = ge_MatData.uParams[16].xyz;"), std::string::npos);
    EXPECT_NE(fs.find("ge_Props.transmissionWeight = ge_MatData.uParams[16].w;"), std::string::npos);
    ASSERT_NE(result.declaredProperties, nullptr);
    EXPECT_FALSE(result.declaredProperties->HasSurfaceDeclarations);
}

TEST(ComposeDeclaredProperties, VertexModifierDeclarationsReachBothStages)
{
    TempMaterialDir dir("ge_props_vm");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "// @property float a\n"
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                                       "    SurfaceOutput o = DefaultSurfaceOutput(); o.metallic = Props.a; return o; }\n",
                                       errors,
                                       "// @property vec4 wind default=0,0,0,0\n"
                                       "vec3 ModifyVertex(vec3 p) { return p + Props.wind.xyz; }\n");
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    EXPECT_NE(result.fragmentSource.find("ge_Props.wind = ge_MatData.uParams[1];"), std::string::npos);
    EXPECT_NE(result.vertexSource.find("ge_Props.wind = ge_MatData.uParams[1];"), std::string::npos);
    EXPECT_NE(result.vertexSource.find("ge_Props.a = ge_MatData.uParams[0].x;"), std::string::npos);
}

TEST(ComposeDeclaredProperties, UndeclaredSurfaceWithDeclaringModifierKeepsLegacyAdapterReads)
{
    TempMaterialDir dir("ge_props_legacy_vm");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(
        dir,
        "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
        "    SurfaceOutput o = DefaultSurfaceOutput();\n"
        "    o.baseColor = Mat.uBaseColor.rgb; o.opacity = Mat.uBaseColor.a; return o; }\n",
        errors,
        "// @property bool enabled default=false\n"
        "// @property float amount default=0\n"
        "// @property vec3 direction default=1,0,0\n"
        "vec3 ModifyVertex(vec3 pos) { return Props.enabled ? pos + Props.direction * Props.amount : pos; }\n");
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    ASSERT_NE(result.declaredProperties, nullptr);
    EXPECT_FALSE(result.declaredProperties->HasSurfaceDeclarations);

    const std::string& fragmentSource = result.fragmentSource;
    EXPECT_NE(fragmentSource.find("ge_Props.alphaCutoff = ge_MatData.uParams[4].y;"), std::string::npos);
    EXPECT_NE(fragmentSource.find("ge_Props.specularIor = ge_MatData.uParams[15].x;"), std::string::npos);
    EXPECT_NE(fragmentSource.find("ge_Props.transmissionColor = ge_MatData.uParams[16].xyz;"), std::string::npos);
    EXPECT_NE(fragmentSource.find("ge_Props.transmissionWeight = ge_MatData.uParams[16].w;"), std::string::npos);

    EXPECT_NE(fragmentSource.find("ge_Props.enabled = (ge_MatData.uParams[26].x != 0.0);"), std::string::npos);
    EXPECT_NE(fragmentSource.find("ge_Props.amount = ge_MatData.uParams[26].y;"), std::string::npos);
    EXPECT_NE(fragmentSource.find("ge_Props.direction = ge_MatData.uParams[27].xyz;"), std::string::npos);
    EXPECT_NE(result.vertexSource.find("ge_Props.enabled = (ge_MatData.uParams[26].x != 0.0);"), std::string::npos);
    EXPECT_NE(result.vertexSource.find("ge_Props.amount = ge_MatData.uParams[26].y;"), std::string::npos);
    EXPECT_NE(result.vertexSource.find("ge_Props.direction = ge_MatData.uParams[27].xyz;"), std::string::npos);
    EXPECT_EQ(fragmentSource.find("GE_SEED_DECLARED_SURFACE_OUTPUT"), std::string::npos);
}

TEST(ComposeDeclaredProperties, UndeclaredSurfaceModifierRedeclaringAdapterSeedDoesNotEmitSurfaceSeed)
{
    TempMaterialDir dir("ge_props_legacy_vm_seed");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(
        dir,
        "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n",
        errors,
        "// @property float specularIor default=1.5\n"
        "vec3 ModifyVertex(vec3 pos) { return pos * Props.specularIor; }\n");
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());
    EXPECT_NE(result.vertexSource.find("ge_Props.specularIor = ge_MatData.uParams[15].x;"), std::string::npos);
    EXPECT_EQ(result.fragmentSource.find("GE_SEED_DECLARED_SURFACE_OUTPUT"), std::string::npos);
}

// The unread-property warning reads the whole program: a surface that
// redeclares an adapter read (alphaCutoff, to expose the slider) never spells
// Props.alphaCutoff itself, and must not be told it is unread.
TEST(ComposeDeclaredProperties, ANameTheAdapterReadsIsNotWarnedAsUnread)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    struct Captured
    {
        std::mutex Mutex;
        std::vector<std::string> Lines;
    };
    auto captured = std::make_shared<Captured>();
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [captured](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("is never read") != std::string::npos)
            {
                std::lock_guard lock(captured->Mutex);
                captured->Lines.emplace_back(msg.Message.c_str());
            }
        });
    Logger::Log::AddSink(std::move(sink));

    TempMaterialDir dir("ge_props_unread");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "// @property float alphaCutoff default=0.5 range=0,1\n"
                                       "// @property float leftover default=1\n"
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n",
                                       errors);
    // Delivery to sinks is asynchronous; Flush is the barrier.
    Logger::Log::Flush();
    sinkPtr->UnregisterCallback(callbackId);
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());

    std::lock_guard lock(captured->Mutex);
    const auto mentions = [&](const char* name)
    {
        return std::any_of(captured->Lines.begin(), captured->Lines.end(),
                           [&](const std::string& l) { return l.find(std::string("'") + name + "'") != std::string::npos; });
    };
    EXPECT_TRUE(mentions("leftover")) << "the instrument: a name nothing reads is warned";
    EXPECT_FALSE(mentions("alphaCutoff")) << "the adapter reads it";
}

namespace
{

bool HasCapturedUnreadProperty(const std::vector<std::string>& lines, const char* name)
{
    const std::string needle = std::string("'") + name + "'";
    return std::any_of(lines.begin(), lines.end(),
                       [&needle](const std::string& line) { return line.find(needle) != std::string::npos; });
}

} // namespace

TEST(ComposeDeclaredProperties, UnreadModifierPropertyWarnsOnUndeclaredSurface)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    struct Captured
    {
        std::mutex Mutex;
        std::vector<std::string> Lines;
    };
    auto captured = std::make_shared<Captured>();
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [captured](const Logger::LogMessage& message)
        {
            if (message.Message.find("is never read") != std::string::npos)
            {
                std::lock_guard lock(captured->Mutex);
                captured->Lines.emplace_back(message.Message.c_str());
            }
        });
    Logger::Log::AddSink(std::move(sink));

    TempMaterialDir dir("ge_props_unread_vm");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(
        dir,
        "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n",
        errors,
        "// @property float unusedSway default=1\n"
        "// @property float usedSway default=0\n"
        "vec3 ModifyVertex(vec3 pos) { return pos + vec3(Props.usedSway, 0.0, 0.0); }\n");
    Logger::Log::Flush();
    sinkPtr->UnregisterCallback(callbackId);
    ASSERT_TRUE(result.IsValid()) << (errors.empty() ? "" : errors.front());

    std::lock_guard lock(captured->Mutex);
    EXPECT_TRUE(HasCapturedUnreadProperty(captured->Lines, "unusedSway"));
    EXPECT_FALSE(HasCapturedUnreadProperty(captured->Lines, "usedSway"));
}

TEST(ComposeDeclaredProperties, GrammarErrorFailsComposeWithFileAndLine)
{
    TempMaterialDir dir("ge_props_err");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "// header\n"
                                       "// @property flaot roughness default=0.5\n"
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n",
                                       errors);
    EXPECT_FALSE(result.IsValid());
    ASSERT_FALSE(errors.empty());
    const std::string expected = (dir.Root / "props_surface.glsl").generic_string() + ":2: error: ";
    EXPECT_NE(errors.front().find(expected), std::string::npos) << errors.front();
    EXPECT_NE(errors.front().find("flaot"), std::string::npos);
}

TEST(ComposeDeclaredProperties, ConflictingTypeAcrossProducersFailsCompose)
{
    TempMaterialDir dir("ge_props_conflict");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "// @property vec3 alphaCutoff\n"
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n",
                                       errors);
    EXPECT_FALSE(result.IsValid());
    ASSERT_FALSE(errors.empty());
    EXPECT_NE(errors.front().find("alphaCutoff"), std::string::npos);
    EXPECT_NE(errors.front().find("adapter_forward.glsl"), std::string::npos);
}

TEST(ComposeDeclaredProperties, BudgetOverflowFailsCompose)
{
    std::string src;
    for (int i = 0; i < 31; ++i)
        src += "// @property vec4 v" + std::to_string(i) + "\n";
    src += "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n";
    TempMaterialDir dir("ge_props_budget");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir, src, errors);
    EXPECT_FALSE(result.IsValid());
    ASSERT_FALSE(errors.empty());
    EXPECT_NE(errors.front().find("120 floats"), std::string::npos) << errors.front();
}

TEST(ComposeDeclaredProperties, MatReadOfADeclaredNameFailsWithAFixIt)
{
    TempMaterialDir dir("ge_props_mat");
    std::vector<std::string> errors;
    const auto result = ComposeSurface(dir,
                                       "// @property color tint\n"
                                       "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                                       "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                                       "    o.baseColor = Mat.tint; // wrong accessor\n"
                                       "    return o; }\n",
                                       errors);
    EXPECT_FALSE(result.IsValid());
    ASSERT_FALSE(errors.empty());
    EXPECT_NE(errors.front().find("props_surface.glsl:4: error:"), std::string::npos) << errors.front();
    EXPECT_NE(errors.front().find("Props.tint"), std::string::npos);
}

TEST(ComposeDeclaredProperties, DeclaredTypesCompileThroughShaderc)
{
    TempMaterialDir dir("ge_props_compile");
    const fs::path materialDir = dir.Root / "Materials";
    WriteFile(materialDir / "typed_surface.glsl", kDeclaredSurface);

    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "TypedProps";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "typed_surface.glsl";
    doc.properties["count"] = static_cast<int32_t>(4);

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = Tests::GetAdapterShaderDir();
    ctx.CacheRoot = dir.Root / "Cache";
    const auto result = BuildMaterialToShaderPackage(doc, materialDir / "TypedProps.material", "TypedProps", ctx,
                                                     ShaderSourceKind::SpirV, MaterialKeyword::Instanced);
    for (const auto& e : result.errors)
        if (e.find("shaderc is not available") != std::string::npos)
            GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : result.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(result.success);
    ASSERT_NE(result.package, nullptr);
    ASSERT_EQ(result.package->meta.DeclaredProperties.size(), 10u) << "4 adapter reads + 6 surface declarations";
    const auto& props = result.package->meta.DeclaredProperties;
    const auto tint = std::find_if(props.begin(), props.end(), [](const ShaderProperty& p) { return p.Name == "tint"; });
    ASSERT_NE(tint, props.end());
    EXPECT_TRUE(tint->HasLane);
    EXPECT_EQ(tint->ByteOffset, 0u);
    EXPECT_TRUE(tint->Hdr);
}
